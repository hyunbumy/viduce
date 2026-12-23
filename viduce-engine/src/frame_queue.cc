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
  switch (state_) {
    case State::kOpen:
      break;
    case State::kDone:
      return absl::CancelledError("Queue is done");
    case State::kClosed:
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
  cv_.wait(lock,
           [this] { return !fragments_.empty() || state_ != State::kOpen; });

  if (state_ == State::kClosed) {
    return absl::CancelledError("Queue is closed");
  }

  if (state_ == State::kDone && fragments_.empty()) {
    return nullptr;
  }

  std::unique_ptr<FrameFragment> fragment = std::move(fragments_.front());
  fragments_.pop();

  return std::move(fragment);
}

absl::Status FrameQueue::MarkDone() {
  AdvanceTo(State::kDone);
  return absl::OkStatus();
}

absl::Status FrameQueue::Close() {
  AdvanceTo(State::kClosed);
  return absl::OkStatus();
}

void FrameQueue::AdvanceTo(State next) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (next <= state_) {
      return;
    }
    state_ = next;
  }
  cv_.notify_all();
}

}  // namespace viduce::engine
