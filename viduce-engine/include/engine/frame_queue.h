#pragma once

#include <condition_variable>
#include <memory>
#include <mutex>
#include <queue>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/frame_fragment.h"

namespace viduce::engine {

// Thread-safe SPSC queue of FrameFragments.
class FrameQueue {
 public:
  // Creates a queue holding at most `size` fragments. Returns InvalidArgument
  // if `size` is 0.
  static absl::StatusOr<std::unique_ptr<FrameQueue>> Create(size_t size);

  FrameQueue(const FrameQueue&) = delete;
  FrameQueue& operator=(const FrameQueue&) = delete;

  // Pushes a fragment into the queue without blocking. Returns:
  // - Cancelled if the queue is closed.
  // - InvalidArgument if `fragment` is null.
  // - ResourceExhausted if the queue is full.
  // TODO: Make the full-queue behavior configurable (e.g. block until space).
  absl::Status Push(std::unique_ptr<FrameFragment> fragment);

  // Pops the oldest fragment from the queue, blocking while the queue is empty
  // and open. Fragments pushed before Close() can still be popped after it.
  // Returns nullptr once the queue is closed and empty.
  absl::StatusOr<std::unique_ptr<FrameFragment>> Pop();

  // Closes the queue: later Push() calls return Cancelled, and a Pop() blocked
  // on an empty queue wakes and returns nullptr. Closing an already closed
  // queue is a no-op.
  absl::Status Close();

 private:
  explicit FrameQueue(size_t size) : max_size_(size) {}

  const size_t max_size_;
  std::queue<std::unique_ptr<FrameFragment>> fragments_;
  bool is_closed_ = false;

  std::mutex mutex_;
  std::condition_variable cv_;
};

}  // namespace viduce::engine
