#include "engine/frame_queue.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <queue>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/frame.h"

namespace viduce::engine {

absl::StatusOr<std::unique_ptr<FrameQueue>> FrameQueue::Create(size_t size) {
  if (size == 0) {
    return absl::InvalidArgumentError("Queue size must be greater than 0");
  }
  return std::unique_ptr<FrameQueue>(new FrameQueue(size));
}

absl::Status FrameQueue::Push(std::unique_ptr<Frame> frame) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (is_closed_) {
    return absl::CancelledError("Queue is closed");
  }

  if (!frame) {
    return absl::InvalidArgumentError("Frame cannot be null");
  }

  if (frames_.size() >= max_size_) {
    return absl::ResourceExhaustedError("Queue is full");
  }

  frames_.push(std::move(frame));

  lock.unlock();
  cv_.notify_all();

  return absl::OkStatus();
}

absl::StatusOr<std::unique_ptr<Frame>> FrameQueue::Pop() {
  std::unique_lock<std::mutex> lock(mutex_);
  cv_.wait(lock, [this] { return frames_.size() > 0 || is_closed_; });
  if (is_closed_ && frames_.empty()) {
    return nullptr;
  }

  std::unique_ptr<Frame> frame = std::move(frames_.front());
  frames_.pop();

  return std::move(frame);
}

absl::Status FrameQueue::Close() {
  std::unique_lock<std::mutex> lock(mutex_);

  is_closed_ = true;

  lock.unlock();
  cv_.notify_all();

  return absl::OkStatus();
}

}  // namespace viduce::engine
