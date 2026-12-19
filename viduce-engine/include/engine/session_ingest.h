#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "boost/asio.hpp"
#include "engine/frame_queue.h"
#include "wire/ingest/frame_header.h"

namespace viduce::engine {

// SessionIngest owns a session's UDS and reads ingest frames from it.
//
// Ingest is running for as long as it exists: Create() binds the socket and
// starts accepting, and destruction stops it. Socket I/O runs asynchronously on
// a dedicated IO thread, so destruction returns promptly whether or not a
// client has connected, and whether or not the client is still sending.
class SessionIngest {
 public:
  // Binds the socket at `socket_path`, then accepts and reads from a client on
  // the IO thread, pushing each frame received into `frame_queue` as a
  // FrameFragment. Fragments that the queue rejects are dropped. Clients may
  // connect once this returns. `frame_queue` must not be null and must outlive
  // the returned SessionIngest.
  // Returns InvalidArgument if `socket_path` is empty or too long for a Unix
  // socket, or the errno-mapped error if the socket cannot be bound.
  static absl::StatusOr<std::unique_ptr<SessionIngest>> Create(
      std::string_view socket_path, FrameQueue* frame_queue);

  // Aborts any pending accept or read, joins the IO thread, then removes the
  // socket file. Unread frames are dropped.
  ~SessionIngest();

  SessionIngest(const SessionIngest&) = delete;
  SessionIngest& operator=(const SessionIngest&) = delete;

 private:
  explicit SessionIngest(std::string_view socket_path, FrameQueue* frame_queue);

  // Validates the socket path, then binds and listens on it.
  absl::Status Listen();

  void DoAccept();
  void DoReadHeader();
  void DoReadPayload();
  void Finish(const boost::system::error_code& ec);

  std::string socket_path_;

  // Must be declared before the acceptor and socket, which are bound to it and
  // must be destroyed before it.
  boost::asio::io_context ctx_;
  boost::asio::local::stream_protocol::acceptor acceptor_{ctx_};
  boost::asio::local::stream_protocol::socket socket_{ctx_};
  std::thread io_thread_;

  // Pre-allocated FrameHeader instance reused for reading from the socket
  viduce_frame_header header_;

  FrameQueue* frame_queue_;
};

}  // namespace viduce::engine
