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
#include "engine/frame.h"
#include "engine/media_info.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::IsNull;
using ::viduce::engine::Frame;
using ::viduce::engine::FrameQueue;
using ::viduce::engine::StreamIndex;

// How long a call must stay blocked before it is considered blocked. A correct
// queue never fails this check; a call that wrongly returns early slips through
// only if its thread isn't scheduled within the timeout.
constexpr std::chrono::milliseconds kBlockedTimeout(50);

// Returns a frame tagged with `pts` so tests can tell frames apart.
std::unique_ptr<Frame> MakeFrame(int64_t pts) {
  absl::StatusOr<std::unique_ptr<Frame>> frame =
      Frame::Create(StreamIndex{0}, AVMEDIA_TYPE_VIDEO);
  EXPECT_THAT(frame, IsOk());
  (*frame)->frame()->pts = pts;
  return *std::move(frame);
}

std::unique_ptr<FrameQueue> MakeQueue(size_t size) {
  absl::StatusOr<std::unique_ptr<FrameQueue>> queue = FrameQueue::Create(size);
  EXPECT_THAT(queue, IsOk());
  return *std::move(queue);
}

// Pops a frame and returns its pts. Fails the test if Pop fails or returns
// nullptr.
int64_t PopPts(FrameQueue& queue) {
  absl::StatusOr<std::unique_ptr<Frame>> frame = queue.Pop();
  EXPECT_THAT(frame, IsOk());
  EXPECT_NE(*frame, nullptr);
  return (frame.ok() && *frame) ? (*frame)->frame()->pts : -1;
}

TEST(FrameQueueTest, CreateRejectsZeroSize) {
  EXPECT_THAT(FrameQueue::Create(0),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(FrameQueueTest, PopReturnsPushedFrame) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  std::unique_ptr<Frame> frame = MakeFrame(7);
  Frame* pushed = frame.get();

  ASSERT_THAT(queue->Push(std::move(frame)), IsOk());
  absl::StatusOr<std::unique_ptr<Frame>> popped = queue->Pop();

  ASSERT_THAT(popped, IsOk());
  EXPECT_EQ(popped->get(), pushed);
}

TEST(FrameQueueTest, PopsFramesInPushOrder) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(3);
  ASSERT_THAT(queue->Push(MakeFrame(1)), IsOk());
  ASSERT_THAT(queue->Push(MakeFrame(2)), IsOk());
  ASSERT_THAT(queue->Push(MakeFrame(3)), IsOk());

  std::vector<int64_t> popped = {PopPts(*queue), PopPts(*queue),
                                 PopPts(*queue)};

  EXPECT_THAT(popped, ElementsAre(1, 2, 3));
}

TEST(FrameQueueTest, PushRejectsNullFrame) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);

  EXPECT_THAT(queue->Push(nullptr),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(FrameQueueTest, PushToFullQueueReturnsResourceExhausted) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(2);
  ASSERT_THAT(queue->Push(MakeFrame(1)), IsOk());
  ASSERT_THAT(queue->Push(MakeFrame(2)), IsOk());

  EXPECT_THAT(queue->Push(MakeFrame(3)),
              StatusIs(absl::StatusCode::kResourceExhausted));
  // The rejected frame is not queued.
  EXPECT_EQ(PopPts(*queue), 1);
  EXPECT_EQ(PopPts(*queue), 2);
}

TEST(FrameQueueTest, PushSucceedsAgainAfterPopFreesSpace) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->Push(MakeFrame(1)), IsOk());
  ASSERT_THAT(queue->Push(MakeFrame(2)),
              StatusIs(absl::StatusCode::kResourceExhausted));

  EXPECT_EQ(PopPts(*queue), 1);
  EXPECT_THAT(queue->Push(MakeFrame(3)), IsOk());
  EXPECT_EQ(PopPts(*queue), 3);
}

TEST(FrameQueueTest, PopOnEmptyQueueBlocksUntilPush) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);

  std::future<int64_t> popped =
      std::async(std::launch::async, [&] { return PopPts(*queue); });
  ASSERT_EQ(popped.wait_for(kBlockedTimeout), std::future_status::timeout);

  ASSERT_THAT(queue->Push(MakeFrame(5)), IsOk());
  EXPECT_EQ(popped.get(), 5);
}

TEST(FrameQueueTest, CloseWakesBlockedPopWithNullptr) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);

  std::future<absl::StatusOr<std::unique_ptr<Frame>>> popped =
      std::async(std::launch::async, [&] { return queue->Pop(); });
  ASSERT_EQ(popped.wait_for(kBlockedTimeout), std::future_status::timeout);

  ASSERT_THAT(queue->Close(), IsOk());
  absl::StatusOr<std::unique_ptr<Frame>> frame = popped.get();
  ASSERT_THAT(frame, IsOk());
  EXPECT_THAT(*frame, IsNull());
}

TEST(FrameQueueTest, PopDrainsQueuedFramesAfterClose) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(2);
  ASSERT_THAT(queue->Push(MakeFrame(1)), IsOk());
  ASSERT_THAT(queue->Push(MakeFrame(2)), IsOk());

  ASSERT_THAT(queue->Close(), IsOk());

  EXPECT_EQ(PopPts(*queue), 1);
  EXPECT_EQ(PopPts(*queue), 2);
  absl::StatusOr<std::unique_ptr<Frame>> end = queue->Pop();
  ASSERT_THAT(end, IsOk());
  EXPECT_THAT(*end, IsNull());
}

TEST(FrameQueueTest, PushAfterCloseReturnsCancelled) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->Close(), IsOk());

  EXPECT_THAT(queue->Push(MakeFrame(1)),
              StatusIs(absl::StatusCode::kCancelled));
}

TEST(FrameQueueTest, CloseTwiceIsNoOp) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(1);
  ASSERT_THAT(queue->Close(), IsOk());

  EXPECT_THAT(queue->Close(), IsOk());
  absl::StatusOr<std::unique_ptr<Frame>> end = queue->Pop();
  ASSERT_THAT(end, IsOk());
  EXPECT_THAT(*end, IsNull());
}

// One producer and one consumer pass many frames through a small queue. The
// producer retries when the queue is full, so every frame must arrive exactly
// once and in order.
TEST(FrameQueueTest, ProducerAndConsumerOnSeparateThreadsDeliverEveryFrame) {
  constexpr int64_t kFrameCount = 10000;
  std::unique_ptr<FrameQueue> queue = MakeQueue(4);

  std::thread producer([&] {
    for (int64_t pts = 0; pts < kFrameCount; ++pts) {
      std::unique_ptr<Frame> frame = MakeFrame(pts);
      absl::Status status;
      while (true) {
        // Push takes ownership of the frame even when it fails, and drops it
        // on ResourceExhausted, so make a fresh one for each retry.
        status = queue->Push(std::move(frame));
        if (status.code() != absl::StatusCode::kResourceExhausted) break;
        std::this_thread::yield();
        frame = MakeFrame(pts);
      }
      EXPECT_THAT(status, IsOk());
    }
    EXPECT_THAT(queue->Close(), IsOk());
  });

  std::vector<int64_t> received;
  while (true) {
    absl::StatusOr<std::unique_ptr<Frame>> frame = queue->Pop();
    // EXPECT rather than ASSERT: returning early would skip the join below.
    EXPECT_THAT(frame, IsOk());
    if (!frame.ok() || *frame == nullptr) break;
    received.push_back((*frame)->frame()->pts);
  }
  producer.join();

  ASSERT_EQ(received.size(), static_cast<size_t>(kFrameCount));
  for (int64_t i = 0; i < kFrameCount; ++i) {
    ASSERT_EQ(received[i], i) << "at index " << i;
  }
}

}  // namespace
