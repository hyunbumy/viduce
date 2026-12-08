#include "engine/interpolate/chunk_buffer.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "engine/frame.h"
#include "engine/media_info.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

extern "C" {
#include <libavutil/avutil.h>
}  // extern "C"

namespace viduce::engine::interpolate {
namespace {

using ::absl_testing::StatusIs;

absl::StatusOr<std::unique_ptr<Frame>> MakeTaggedVideoFrame(int64_t pts) {
  auto frame = Frame::Create(StreamIndex{0}, AVMEDIA_TYPE_VIDEO);
  if (!frame.ok()) {
    return frame.status();
  }
  (*frame)->frame()->pts = pts;
  return frame;
}

std::vector<FrameChunk> CollectChunks(size_t chunk_size, int total_frames) {
  auto buffer = ChunkBuffer::Create(chunk_size);
  EXPECT_TRUE(buffer.ok());

  std::vector<FrameChunk> chunks;
  for (int i = 0; i < total_frames; ++i) {
    auto frame = MakeTaggedVideoFrame(i);
    EXPECT_TRUE(frame.ok());
    auto emitted = (*buffer)->Push(std::move(*frame));
    EXPECT_TRUE(emitted.ok());
    if (emitted.ok() && emitted->has_value()) {
      chunks.push_back(std::move(**emitted));
    }
  }
  if (std::optional<FrameChunk> last = (*buffer)->Flush(); last.has_value()) {
    chunks.push_back(std::move(*last));
  }
  return chunks;
}

TEST(ChunkBufferTest, CreateRejectsZeroChunkSize) {
  EXPECT_THAT(ChunkBuffer::Create(0),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(ChunkBufferTest, EmptyStreamFlushReturnsNullopt) {
  auto buffer = ChunkBuffer::Create(4);
  ABSL_ASSERT_OK(buffer);
  EXPECT_EQ((*buffer)->buffered_frames(), 0);
  EXPECT_FALSE((*buffer)->Flush().has_value());
  EXPECT_FALSE((*buffer)->Flush().has_value());
}

TEST(ChunkBufferTest, ShortStreamEmitsSingleLastChunk) {
  std::vector<FrameChunk> chunks =
      CollectChunks(/*chunk_size=*/5, /*total_frames=*/3);
  ASSERT_EQ(chunks.size(), 1);
  EXPECT_TRUE(chunks[0].is_last_chunk);
  ASSERT_EQ(chunks[0].frames.size(), 3);
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(chunks[0].frames[i]->frame()->pts, i);
  }
}

TEST(ChunkBufferTest, ExactSingleChunkEmitsSingleLastChunk) {
  std::vector<FrameChunk> chunks =
      CollectChunks(/*chunk_size=*/4, /*total_frames=*/4);
  ASSERT_EQ(chunks.size(), 1);
  EXPECT_TRUE(chunks[0].is_last_chunk);
  ASSERT_EQ(chunks[0].frames.size(), 4);
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(chunks[0].frames[i]->frame()->pts, i);
  }
}

TEST(ChunkBufferTest, ExactMultipleEmitsNonLastThenLastWithoutEmptyTail) {
  std::vector<FrameChunk> chunks =
      CollectChunks(/*chunk_size=*/3, /*total_frames=*/9);
  ASSERT_EQ(chunks.size(), 3);
  EXPECT_FALSE(chunks[0].is_last_chunk);
  EXPECT_FALSE(chunks[1].is_last_chunk);
  EXPECT_TRUE(chunks[2].is_last_chunk);

  int64_t expected_pts = 0;
  for (const FrameChunk& chunk : chunks) {
    ASSERT_EQ(chunk.frames.size(), 3);
    for (const auto& frame : chunk.frames) {
      EXPECT_EQ(frame->frame()->pts, expected_pts++);
    }
  }
}

TEST(ChunkBufferTest, NonMultipleSplitsRemainderIntoLastChunk) {
  std::vector<FrameChunk> chunks =
      CollectChunks(/*chunk_size=*/4, /*total_frames=*/10);
  ASSERT_EQ(chunks.size(), 3);
  EXPECT_EQ(chunks[0].frames.size(), 4);
  EXPECT_FALSE(chunks[0].is_last_chunk);
  EXPECT_EQ(chunks[1].frames.size(), 4);
  EXPECT_FALSE(chunks[1].is_last_chunk);
  EXPECT_EQ(chunks[2].frames.size(), 2);
  EXPECT_TRUE(chunks[2].is_last_chunk);

  int64_t expected_pts = 0;
  for (const FrameChunk& chunk : chunks) {
    for (const auto& frame : chunk.frames) {
      EXPECT_EQ(frame->frame()->pts, expected_pts++);
    }
  }
}

TEST(ChunkBufferTest, ChunkSizeOneWorksWithLookahead) {
  std::vector<FrameChunk> chunks =
      CollectChunks(/*chunk_size=*/1, /*total_frames=*/3);
  ASSERT_EQ(chunks.size(), 3);
  EXPECT_FALSE(chunks[0].is_last_chunk);
  EXPECT_FALSE(chunks[1].is_last_chunk);
  EXPECT_TRUE(chunks[2].is_last_chunk);
  for (int i = 0; i < 3; ++i) {
    ASSERT_EQ(chunks[i].frames.size(), 1);
    EXPECT_EQ(chunks[i].frames[0]->frame()->pts, i);
  }
}

TEST(ChunkBufferTest, RejectsNullNonVideoAndPushAfterFlush) {
  auto buffer = ChunkBuffer::Create(2);
  ABSL_ASSERT_OK(buffer);

  EXPECT_THAT((*buffer)->Push(nullptr),
              StatusIs(absl::StatusCode::kInvalidArgument));

  auto audio_frame = Frame::Create(StreamIndex{1}, AVMEDIA_TYPE_AUDIO);
  ABSL_ASSERT_OK(audio_frame);
  EXPECT_THAT((*buffer)->Push(std::move(*audio_frame)),
              StatusIs(absl::StatusCode::kInvalidArgument));

  auto f0 = MakeTaggedVideoFrame(0);
  ABSL_ASSERT_OK(f0);
  auto push_res = (*buffer)->Push(std::move(*f0));
  ABSL_ASSERT_OK(push_res);
  EXPECT_FALSE(push_res->has_value());
  EXPECT_EQ((*buffer)->buffered_frames(), 1);

  std::optional<FrameChunk> flushed = (*buffer)->Flush();
  ASSERT_TRUE(flushed.has_value());
  EXPECT_TRUE(flushed->is_last_chunk);
  EXPECT_EQ(flushed->frames.size(), 1);
  EXPECT_EQ((*buffer)->buffered_frames(), 0);
  // Idempotent flush.
  EXPECT_FALSE((*buffer)->Flush().has_value());

  auto f1 = MakeTaggedVideoFrame(1);
  ABSL_ASSERT_OK(f1);
  EXPECT_THAT((*buffer)->Push(std::move(*f1)),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

}  // namespace
}  // namespace viduce::engine::interpolate
