#include "engine/session_ingest.h"

#include <sys/un.h>
#include <unistd.h>

#include <memory>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "boost/asio.hpp"
#include "engine/frame_fragment.h"
#include "engine/frame_queue.h"
#include "spdlog/spdlog.h"

namespace viduce::engine {

SessionIngest::SessionIngest(std::string_view socket_path,
                             FrameQueue* frame_queue)
    : socket_path_(std::string(socket_path)), frame_queue_(frame_queue) {}

absl::StatusOr<std::unique_ptr<SessionIngest>> SessionIngest::Create(
    std::string_view socket_path, FrameQueue* frame_queue) {
  // The constructor is private, so std::make_unique cannot be used.
  std::unique_ptr<SessionIngest> ingest(
      new SessionIngest(socket_path, frame_queue));
  if (absl::Status status = ingest->Listen(); !status.ok()) {
    return status;
  }

  // Queue the first step before starting the thread, so run() has work and
  // does not return immediately.
  ingest->DoAccept();
  SessionIngest* raw = ingest.get();
  ingest->io_thread_ = std::thread([raw]() { raw->ctx_.run(); });

  return ingest;
}

SessionIngest::~SessionIngest() {
  // The IO thread does not exist if Create() failed to listen.
  if (!io_thread_.joinable()) {
    return;
  }

  // Close on the IO thread so it never races with a running handler. Pending
  // operations then complete with operation_aborted, ending the chain. If the
  // chain already ended, the IO thread has exited and this is never run.
  boost::asio::post(ctx_, [this]() {
    boost::system::error_code ignored;
    acceptor_.close(ignored);
    socket_.close(ignored);
  });
  io_thread_.join();
  // Remove the socket file Listen() created.
  ::unlink(socket_path_.c_str());
}

absl::Status SessionIngest::Listen() {
  if (socket_path_.empty()) {
    return absl::Status(absl::StatusCode::kInvalidArgument,
                        "Socket path must not be empty");
  }
  // sun_path must also hold the terminating null byte.
  constexpr size_t kMaxSocketPathLen = sizeof(sockaddr_un::sun_path) - 1;
  if (socket_path_.size() > kMaxSocketPathLen) {
    return absl::Status(
        absl::StatusCode::kInvalidArgument,
        absl::StrFormat("Socket path %s exceeds the maximum length of %d bytes",
                        socket_path_, kMaxSocketPathLen));
  }

  // Bind before Create() spawns the thread so clients can connect once it
  // returns.
  ::unlink(socket_path_.c_str());  // Remove previous binding.
  boost::asio::local::stream_protocol::endpoint ep(socket_path_);
  boost::system::error_code ec;
  acceptor_.open(ep.protocol(), ec);
  if (!ec) {
    acceptor_.bind(ep, ec);
  }
  if (!ec) {
    acceptor_.listen(boost::asio::socket_base::max_listen_connections, ec);
  }
  if (ec) {
    return absl::ErrnoToStatus(
        ec.value(),
        absl::StrFormat("Failed to listen on socket %s", socket_path_));
  }
  return absl::OkStatus();
}

void SessionIngest::DoAccept() {
  acceptor_.async_accept(socket_, [this](boost::system::error_code ec) {
    if (ec) {
      Finish(ec);
      return;
    }
    DoReadHeader();
  });
}

void SessionIngest::DoReadHeader() {
  boost::asio::async_read(
      socket_, boost::asio::buffer(&header_, sizeof(header_)),
      [this](boost::system::error_code ec, size_t /* bytes_read */) {
        if (ec) {
          Finish(ec);
          return;
        }
        DoReadPayload();
      });
}

void SessionIngest::DoReadPayload() {
  auto fragment = std::make_unique<FrameFragment>();
  fragment->data.resize(header_.payload_len);
  fragment->timestamp = header_.timestamp;
  fragment->is_keyframe = (header_.flags & VIDUCE_FRAME_FLAG_KEYFRAME);
  auto buf = boost::asio::buffer(fragment->data);

  boost::asio::async_read(
      socket_, buf,
      [this, fragment = std::move(fragment)](boost::system::error_code ec,
                                             size_t bytes_read) mutable {
        if (ec) {
          Finish(ec);
          return;
        }
        spdlog::info("Received payload of size {}, bytes read {}",
                     fragment->data.size(), bytes_read);
        absl::Status status = frame_queue_->Push(std::move(fragment));
        if (!status.ok()) {
          spdlog::error("Failed to push frame fragment to queue: {}",
                        status.message());
        }
        DoReadHeader();
      });
}

void SessionIngest::Finish(const boost::system::error_code& ec) {
  // Handle eof, abort by the destructor, or error.
  spdlog::info("Socket read loop ended with error code {}", ec.message());
  boost::system::error_code ignored;
  socket_.close(ignored);
}

}  // namespace viduce::engine
