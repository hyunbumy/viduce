#include "engine/engine_session.h"

#include <memory>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/session_ingest.h"
#include "spdlog/spdlog.h"

namespace viduce::engine {

constexpr size_t kFrameQueueSize = 10;

EngineSession::EngineSession(std::unique_ptr<FrameQueue> frame_queue,
                             std::unique_ptr<SessionIngest> ingest)
    : frame_queue_(std::move(frame_queue)), ingest_(std::move(ingest)) {}

EngineSession::~EngineSession() {
  absl::Status status = frame_queue_->Close();
  if (!status.ok()) {
    spdlog::error("Failed to close frame queue: {}", status.message());
  }
}

absl::StatusOr<std::unique_ptr<EngineSession>> EngineSession::Create(
    std::string_view socket_path) {
  absl::StatusOr<std::unique_ptr<FrameQueue>> frame_queue =
      FrameQueue::Create(kFrameQueueSize);
  if (!frame_queue.ok()) {
    return frame_queue.status();
  }

  absl::StatusOr<std::unique_ptr<SessionIngest>> ingest =
      SessionIngest::Create(socket_path, frame_queue->get());
  if (!ingest.ok()) {
    return ingest.status();
  }

  // The constructor is private, so std::make_unique cannot be used.
  return std::unique_ptr<EngineSession>(
      new EngineSession(std::move(*frame_queue), std::move(*ingest)));
}

}  // namespace viduce::engine
