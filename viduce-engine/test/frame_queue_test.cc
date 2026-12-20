#include "engine/frame_queue.h"

#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <thread>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "engine/frame_fragment.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::IsNull;
using ::viduce::engine::FrameFragment;
using ::viduce::engine::FrameQueue;

// How long a call must stay blocked before it is considered blocked. A correct
// queue never fails this check; a call that wrongly returns early slips through
// only if its thread isn't scheduled within the timeout.
constexpr std::chrono::milliseconds kBlockedTimeout(50);

// Returns a fragment tagged with `timestamp` so tests can tell fragments apart.
std::unique_ptr<FrameFragment> MakeFragment(uint64_t timestamp) {
  auto fragment = std::make_unique<FrameFragment>();
  fragment->timestamp = timestamp;
  return fragment;
}

std::unique_ptr<FrameQueue> MakeQueue(size_t size) {
  absl::StatusOr<std::unique_ptr<FrameQueue>> queue = FrameQueue::Create(size);
  EXPECT_THAT(queue, IsOk());
  return *std::move(queue);
}

TEST(FrameQueueTest, CreateRejectsZeroSize) {
  EXPECT_THAT(FrameQueue::Create(0),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(FrameQueueTest, PopReturnsPushedFrame) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  auto fragment = std::make_unique<FrameFragment>();
  FrameFragment* pushed = fragment.get();

  ASSERT_THAT(queue->Push(std::move(fragment)), IsOk());
  absl::StatusOr<std::unique_ptr<FrameFragment>> popped = queue->Pop();

  ASSERT_THAT(popped, IsOk());
  EXPECT_EQ(popped->get(), pushed);
}

TEST(FrameQueueTest, PopsFramesInPushOrder) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(3);
  auto first = std::make_unique<FrameFragment>();
  auto second = std::make_unique<FrameFragment>();
  auto third = std::make_unique<FrameFragment>();
  FrameFragment* pushed[] = {first.get(), second.get(), third.get()};
  ASSERT_THAT(queue->Push(std::move(first)), IsOk());
  ASSERT_THAT(queue->Push(std::move(second)), IsOk());
  ASSERT_THAT(queue->Push(std::move(third)), IsOk());

  for (FrameFragment* expected : pushed) {
    absl::StatusOr<std::unique_ptr<FrameFragment>> popped = queue->Pop();
    ASSERT_THAT(popped, IsOk());
    EXPECT_EQ(popped->get(), expected);
  }
}

TEST(FrameQueueTest, PushRejectsNullFrame) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);

  EXPECT_THAT(queue->Push(nullptr),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(FrameQueueTest, PushToFullQueueReturnsResourceExhausted) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(2);
  auto first = std::make_unique<FrameFragment>();
  auto second = std::make_unique<FrameFragment>();
  FrameFragment* first_pushed = first.get();
  FrameFragment* second_pushed = second.get();
  ASSERT_THAT(queue->Push(std::move(first)), IsOk());
  ASSERT_THAT(queue->Push(std::move(second)), IsOk());

  EXPECT_THAT(queue->Push(std::make_unique<FrameFragment>()),
              StatusIs(absl::StatusCode::kResourceExhausted));
  // The rejected fragment is not queued.
  absl::StatusOr<std::unique_ptr<FrameFragment>> popped = queue->Pop();
  ASSERT_THAT(popped, IsOk());
  EXPECT_EQ(popped->get(), first_pushed);
  popped = queue->Pop();
  ASSERT_THAT(popped, IsOk());
  EXPECT_EQ(popped->get(), second_pushed);
}

TEST(FrameQueueTest, PushSucceedsAgainAfterPopFreesSpace) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->Push(std::make_unique<FrameFragment>()), IsOk());
  ASSERT_THAT(queue->Push(std::make_unique<FrameFragment>()),
              StatusIs(absl::StatusCode::kResourceExhausted));
  ASSERT_THAT(queue->Pop(), IsOk());

  auto fragment = std::make_unique<FrameFragment>();
  FrameFragment* pushed = fragment.get();
  EXPECT_THAT(queue->Push(std::move(fragment)), IsOk());
  absl::StatusOr<std::unique_ptr<FrameFragment>> popped = queue->Pop();
  ASSERT_THAT(popped, IsOk());
  EXPECT_EQ(popped->get(), pushed);
}

TEST(FrameQueueTest, PopOnEmptyQueueBlocksUntilPush) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);

  std::future<absl::StatusOr<std::unique_ptr<FrameFragment>>> popped =
      std::async(std::launch::async, [&] { return queue->Pop(); });
  ASSERT_EQ(popped.wait_for(kBlockedTimeout), std::future_status::timeout);

  auto fragment = std::make_unique<FrameFragment>();
  FrameFragment* pushed = fragment.get();
  ASSERT_THAT(queue->Push(std::move(fragment)), IsOk());
  absl::StatusOr<std::unique_ptr<FrameFragment>> result = popped.get();
  ASSERT_THAT(result, IsOk());
  EXPECT_EQ(result->get(), pushed);
}

TEST(FrameQueueTest, MarkDoneWakesBlockedPopWithNullptr) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);

  std::future<absl::StatusOr<std::unique_ptr<FrameFragment>>> popped =
      std::async(std::launch::async, [&] { return queue->Pop(); });
  ASSERT_EQ(popped.wait_for(kBlockedTimeout), std::future_status::timeout);

  ASSERT_THAT(queue->MarkDone(), IsOk());
  absl::StatusOr<std::unique_ptr<FrameFragment>> fragment = popped.get();
  ASSERT_THAT(fragment, IsOk());
  EXPECT_THAT(*fragment, IsNull());
}

TEST(FrameQueueTest, PopDrainsQueuedFramesAfterMarkDone) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(2);
  auto first = std::make_unique<FrameFragment>();
  auto second = std::make_unique<FrameFragment>();
  FrameFragment* first_pushed = first.get();
  FrameFragment* second_pushed = second.get();
  ASSERT_THAT(queue->Push(std::move(first)), IsOk());
  ASSERT_THAT(queue->Push(std::move(second)), IsOk());

  ASSERT_THAT(queue->MarkDone(), IsOk());

  absl::StatusOr<std::unique_ptr<FrameFragment>> popped = queue->Pop();
  ASSERT_THAT(popped, IsOk());
  EXPECT_EQ(popped->get(), first_pushed);
  popped = queue->Pop();
  ASSERT_THAT(popped, IsOk());
  EXPECT_EQ(popped->get(), second_pushed);
  popped = queue->Pop();
  ASSERT_THAT(popped, IsOk());
  EXPECT_THAT(*popped, IsNull());
}

TEST(FrameQueueTest, PushAfterMarkDoneReturnsCancelled) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->MarkDone(), IsOk());

  EXPECT_THAT(queue->Push(std::make_unique<FrameFragment>()),
              StatusIs(absl::StatusCode::kCancelled));
}

TEST(FrameQueueTest, MarkDoneTwiceIsNoOp) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->MarkDone(), IsOk());

  EXPECT_THAT(queue->MarkDone(), IsOk());
  absl::StatusOr<std::unique_ptr<FrameFragment>> end = queue->Pop();
  ASSERT_THAT(end, IsOk());
  EXPECT_THAT(*end, IsNull());
}

TEST(FrameQueueTest, CloseWakesBlockedPopWithCancelled) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);

  std::future<absl::StatusOr<std::unique_ptr<FrameFragment>>> popped =
      std::async(std::launch::async, [&] { return queue->Pop(); });
  ASSERT_EQ(popped.wait_for(kBlockedTimeout), std::future_status::timeout);

  ASSERT_THAT(queue->Close(), IsOk());
  EXPECT_THAT(popped.get(), StatusIs(absl::StatusCode::kCancelled));
}

TEST(FrameQueueTest, PopAfterCloseReturnsCancelledEvenWithQueuedFrames) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->Push(std::make_unique<FrameFragment>()), IsOk());

  ASSERT_THAT(queue->Close(), IsOk());

  EXPECT_THAT(queue->Pop(), StatusIs(absl::StatusCode::kCancelled));
}

TEST(FrameQueueTest, PushAfterCloseReturnsCancelled) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->Close(), IsOk());

  EXPECT_THAT(queue->Push(std::make_unique<FrameFragment>()),
              StatusIs(absl::StatusCode::kCancelled));
}

TEST(FrameQueueTest, CloseTwiceIsNoOp) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->Close(), IsOk());

  EXPECT_THAT(queue->Close(), IsOk());
  EXPECT_THAT(queue->Pop(), StatusIs(absl::StatusCode::kCancelled));
}

TEST(FrameQueueTest, CloseAfterMarkDoneStopsDraining) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->Push(std::make_unique<FrameFragment>()), IsOk());
  ASSERT_THAT(queue->MarkDone(), IsOk());

  ASSERT_THAT(queue->Close(), IsOk());

  EXPECT_THAT(queue->Pop(), StatusIs(absl::StatusCode::kCancelled));
}

TEST(FrameQueueTest, MarkDoneAfterCloseKeepsQueueClosed) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->Push(std::make_unique<FrameFragment>()), IsOk());
  ASSERT_THAT(queue->Close(), IsOk());

  ASSERT_THAT(queue->MarkDone(), IsOk());

  EXPECT_THAT(queue->Pop(), StatusIs(absl::StatusCode::kCancelled));
}

// One producer and one consumer pass many frames through a small queue. The
// producer retries when the queue is full, so every fragment must arrive
// exactly once and in order.
TEST(FrameQueueTest, ProducerAndConsumerOnSeparateThreadsDeliverEveryFrame) {
  constexpr uint64_t kFrameCount = 10000;
  std::unique_ptr<FrameQueue> queue = MakeQueue(4);

  std::thread producer([&] {
    for (uint64_t timestamp = 0; timestamp < kFrameCount; ++timestamp) {
      std::unique_ptr<FrameFragment> fragment = MakeFragment(timestamp);
      absl::Status status;
      while (true) {
        // Push takes ownership of the fragment even when it fails, and drops it
        // on ResourceExhausted, so make a fresh one for each retry.
        status = queue->Push(std::move(fragment));
        if (status.code() != absl::StatusCode::kResourceExhausted) break;
        std::this_thread::yield();
        fragment = MakeFragment(timestamp);
      }
      EXPECT_THAT(status, IsOk());
    }
    EXPECT_THAT(queue->MarkDone(), IsOk());
  });

  std::vector<uint64_t> received;
  while (true) {
    absl::StatusOr<std::unique_ptr<FrameFragment>> fragment = queue->Pop();
    // EXPECT rather than ASSERT: returning early would skip the join below.
    EXPECT_THAT(fragment, IsOk());
    if (!fragment.ok() || *fragment == nullptr) break;
    received.push_back((*fragment)->timestamp);
  }
  producer.join();

  ASSERT_EQ(received.size(), static_cast<size_t>(kFrameCount));
  for (uint64_t i = 0; i < kFrameCount; ++i) {
    ASSERT_EQ(received[i], i) << "at index " << i;
  }
}

}  // namespace
