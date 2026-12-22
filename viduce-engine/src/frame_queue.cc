#include "engine/frame_queue.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <queue>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/frame_fragment.h"

namespace viduce::engine {

absl::StatusOr<std::unique_ptr<FrameQueue>> FrameQueue::Create(size_t size) {
  if (size == 0) {
    return absl::InvalidArgumentError("Queue size must be greater than 0");
  }
  return std::unique_ptr<FrameQueue>(new FrameQueue(size));
}

absl::Status FrameQueue::Push(std::unique_ptr<FrameFragment> fragment) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (is_closed_) {
    return absl::CancelledError("Queue is closed");
  }

  if (!fragment) {
    return absl::InvalidArgumentError("Fragment cannot be null");
  }

  if (fragments_.size() >= max_size_) {
    return absl::ResourceExhaustedError("Queue is full");
  }

  fragments_.push(std::move(fragment));

  lock.unlock();
  cv_.notify_all();

  return absl::OkStatus();
}

absl::StatusOr<std::unique_ptr<FrameFragment>> FrameQueue::Pop() {
  std::unique_lock<std::mutex> lock(mutex_);
  cv_.wait(lock, [this] { return !fragments_.empty() || is_closed_; });
  if (is_closed_ && fragments_.empty()) {
    return nullptr;
  }

  std::unique_ptr<FrameFragment> fragment = std::move(fragments_.front());
  fragments_.pop();

  return std::move(fragment);
}

absl::Status FrameQueue::Close() {
  std::unique_lock<std::mutex> lock(mutex_);

  is_closed_ = true;

  lock.unlock();
  cv_.notify_all();

  return absl::OkStatus();
}

}  // namespace viduce::engine
