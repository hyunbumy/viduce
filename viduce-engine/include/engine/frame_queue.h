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
//
// The queue starts open and moves only forward through its states (see State):
//
//   kOpen --MarkDone()--> kDone --Close()--> kClosed
//     |                                         ^
//     +----------------Close()------------------+
//
// MarkDone() is the producer's normal end of stream: the consumer drains what
// is queued, then Pop() returns nullptr. Close() aborts: queued fragments are
// no longer delivered and Push() and Pop() fail with Cancelled.
class FrameQueue {
 public:
  // Creates a queue holding at most `size` fragments. Returns InvalidArgument
  // if `size` is 0.
  static absl::StatusOr<std::unique_ptr<FrameQueue>> Create(size_t size);

  FrameQueue(const FrameQueue&) = delete;
  FrameQueue& operator=(const FrameQueue&) = delete;

  // Pushes a fragment into the queue without blocking. Returns:
  // - Cancelled if the queue is done or closed.
  // - InvalidArgument if `fragment` is null.
  // - ResourceExhausted if the queue is full.
  // TODO: Make the full-queue behavior configurable (e.g. block until space).
  absl::Status Push(std::unique_ptr<FrameFragment> fragment);

  // Pops the oldest fragment from the queue, blocking while the queue is empty
  // and open. Returns:
  // - the oldest fragment, if one is queued and the queue is not closed.
  // - nullptr once the queue is done and drained.
  // - Cancelled once the queue is closed, even if fragments are still queued.
  absl::StatusOr<std::unique_ptr<FrameFragment>> Pop();

  // Marks the end of the stream: moves an open queue to kDone and wakes a
  // blocked Pop(). Has no effect if the queue is already done or closed.
  absl::Status MarkDone();

  // Aborts the queue: moves it to kClosed and wakes a blocked Pop(). Fragments
  // still queued are never delivered. Has no effect if already closed.
  absl::Status Close();

 private:
  // The queue's lifecycle, in order. The queue only ever moves to a later
  // state; see AdvanceTo().
  enum class State {
    // Push() and Pop() both work.
    kOpen,
    // MarkDone() was called: Push() fails, and Pop() drains the queue, then
    // returns nullptr.
    kDone,
    // Close() was called: Push() and Pop() both fail.
    kClosed,
  };
  // AdvanceTo() relies on this order to keep the state moving forward.
  static_assert(State::kOpen < State::kDone && State::kDone < State::kClosed);

  explicit FrameQueue(size_t size) : max_size_(size) {}

  // Moves the queue to `next` and wakes a blocked Pop(), if `next` is later
  // than the current state. Otherwise does nothing, so the state never moves
  // back.
  void AdvanceTo(State next);

  const size_t max_size_;
  std::queue<std::unique_ptr<FrameFragment>> fragments_;
  // Changed only by AdvanceTo().
  State state_ = State::kOpen;

  std::mutex mutex_;
  std::condition_variable cv_;
};

}  // namespace viduce::engine
