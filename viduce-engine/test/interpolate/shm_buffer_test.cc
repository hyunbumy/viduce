#include "engine/interpolate/shm_buffer.h"

#include <climits>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "scoped_test_shm.h"

namespace viduce::engine::interpolate {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::ElementsAreArray;
using ::testing::HasSubstr;
using ::viduce::engine::interpolate::testing::ScopedTestShm;

std::string MakeUniqueShmName(std::string_view suffix) {
  return absl::StrFormat("/viduce_test_%d_%s", ::getpid(), suffix);
}

TEST(ShmBufferTest, WriteAndReadRoundTrip) {
  const std::string shm_name = MakeUniqueShmName("roundtrip");
  constexpr size_t kFrameBytes = 16;
  constexpr size_t kNumFrames = 3;
  constexpr size_t kTotalSize = kFrameBytes * kNumFrames;

  ScopedTestShm segment(shm_name, kTotalSize);

  absl::StatusOr<std::unique_ptr<ShmBuffer>> writer =
      ShmBuffer::Open(shm_name, kTotalSize, ShmBuffer::AccessMode::kReadWrite);
  ABSL_ASSERT_OK(writer);
  EXPECT_EQ((*writer)->size(), kTotalSize);
  EXPECT_EQ((*writer)->name(), shm_name);
  EXPECT_EQ((*writer)->access_mode(), ShmBuffer::AccessMode::kReadWrite);

  absl::StatusOr<std::unique_ptr<ShmBuffer>> reader =
      ShmBuffer::Open(shm_name, kTotalSize, ShmBuffer::AccessMode::kReadOnly);
  ABSL_ASSERT_OK(reader);
  EXPECT_EQ((*reader)->size(), kTotalSize);
  EXPECT_EQ((*reader)->access_mode(), ShmBuffer::AccessMode::kReadOnly);

  for (size_t i = 0; i < kNumFrames; ++i) {
    std::vector<uint8_t> src(kFrameBytes, static_cast<uint8_t>(10 * (i + 1)));
    EXPECT_THAT((*writer)->WriteFrame(i, src.data(), kFrameBytes), IsOk());
  }

  for (size_t i = 0; i < kNumFrames; ++i) {
    std::vector<uint8_t> dst(kFrameBytes, 0);
    std::vector<uint8_t> expected(kFrameBytes,
                                  static_cast<uint8_t>(10 * (i + 1)));
    EXPECT_THAT((*reader)->ReadFrame(i, dst.data(), kFrameBytes), IsOk());
    EXPECT_THAT(dst, ElementsAreArray(expected));
  }
}

TEST(ShmBufferTest, OpenMapsFullSegmentWhenLargerThanMinSize) {
  const std::string shm_name = MakeUniqueShmName("full_map");
  constexpr size_t kFrameBytes = 16;
  constexpr size_t kNumFrames = 4;
  constexpr size_t kTotalSize = kFrameBytes * kNumFrames;

  ScopedTestShm segment(shm_name, kTotalSize);

  absl::StatusOr<std::unique_ptr<ShmBuffer>> writer =
      ShmBuffer::Open(shm_name, kTotalSize);
  ABSL_ASSERT_OK(writer);

  std::vector<uint8_t> last_frame(kFrameBytes, 0xAB);
  EXPECT_THAT((*writer)->WriteFrame(kNumFrames - 1, last_frame.data(),
                                    kFrameBytes),
              IsOk());

  // Passing a smaller min_size validates the lower bound while mapping the
  // entire actual_size segment.
  absl::StatusOr<std::unique_ptr<ShmBuffer>> reader = ShmBuffer::Open(
      shm_name, /*min_size=*/kFrameBytes, ShmBuffer::AccessMode::kReadOnly);
  ABSL_ASSERT_OK(reader);
  EXPECT_EQ((*reader)->size(), kTotalSize);

  std::vector<uint8_t> dst(kFrameBytes, 0);
  EXPECT_THAT((*reader)->ReadFrame(kNumFrames - 1, dst.data(), kFrameBytes),
              IsOk());
  EXPECT_THAT(dst, ElementsAreArray(last_frame));

  // Passing min_size=0 also maps the full segment.
  absl::StatusOr<std::unique_ptr<ShmBuffer>> reader_zero_min = ShmBuffer::Open(
      shm_name, /*min_size=*/0, ShmBuffer::AccessMode::kReadOnly);
  ABSL_ASSERT_OK(reader_zero_min);
  EXPECT_EQ((*reader_zero_min)->size(), kTotalSize);
}

TEST(ShmBufferTest, DestructorDoesNotUnlinkSegment) {
  const std::string shm_name = MakeUniqueShmName("keep_segment");
  ScopedTestShm segment(shm_name, 64);

  {
    absl::StatusOr<std::unique_ptr<ShmBuffer>> opened =
        ShmBuffer::Open(shm_name, 64);
    ABSL_ASSERT_OK(opened);
  }

  // Segment must still exist after ShmBuffer is destroyed (server owns unlink).
  absl::StatusOr<std::unique_ptr<ShmBuffer>> reopened =
      ShmBuffer::Open(shm_name, 64);
  ABSL_ASSERT_OK(reopened);
}

TEST(ShmBufferTest, InvalidNameFails) {
  const std::string overlong_name = "/" + std::string(NAME_MAX, 'a');
  const std::string_view embedded_nul("/viduce\0bad", 11);
  const std::string_view embedded_nul_noslash("foo\0bar", 7);
  for (std::string_view invalid_name :
       {std::string_view(""), std::string_view("/"),
        std::string_view("viduce_test_noslash"),
        std::string_view("/viduce/nested"), std::string_view("/."),
        std::string_view("/.."), embedded_nul, embedded_nul_noslash,
        std::string_view(overlong_name)}) {
    EXPECT_THAT(ShmBuffer::Open(invalid_name, 32),
                StatusIs(absl::StatusCode::kInvalidArgument));
  }
}

TEST(ShmBufferTest, OpenNonExistentSegmentFails) {
  const std::string shm_name = MakeUniqueShmName("missing");
  EXPECT_THAT(ShmBuffer::Open(shm_name, 64),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST(ShmBufferTest, OpenEmptySegmentFails) {
  const std::string shm_name = MakeUniqueShmName("empty");
  ScopedTestShm segment(shm_name, 0);

  EXPECT_THAT(ShmBuffer::Open(shm_name, 0),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("non-positive size")));
}

TEST(ShmBufferTest, OpenTooSmallSegmentFails) {
  const std::string shm_name = MakeUniqueShmName("small");
  ScopedTestShm segment(shm_name, 32);

  EXPECT_THAT(ShmBuffer::Open(shm_name, 64),
              StatusIs(absl::StatusCode::kFailedPrecondition,
                       HasSubstr("smaller than requested min_size")));
}

TEST(ShmBufferTest, WriteToReadOnlyBufferFails) {
  const std::string shm_name = MakeUniqueShmName("readonly");
  ScopedTestShm segment(shm_name, 32);

  absl::StatusOr<std::unique_ptr<ShmBuffer>> ro =
      ShmBuffer::Open(shm_name, 32, ShmBuffer::AccessMode::kReadOnly);
  ABSL_ASSERT_OK(ro);

  std::vector<uint8_t> data(16, 1);
  EXPECT_THAT((*ro)->WriteFrame(0, data.data(), data.size()),
              StatusIs(absl::StatusCode::kPermissionDenied));
}

TEST(ShmBufferTest, WriteAndReadBoundsChecks) {
  const std::string shm_name = MakeUniqueShmName("bounds");
  ScopedTestShm segment(shm_name, 32);

  absl::StatusOr<std::unique_ptr<ShmBuffer>> buf =
      ShmBuffer::Open(shm_name, 32);
  ABSL_ASSERT_OK(buf);

  std::vector<uint8_t> frame(16, 42);
  // Null pointer checks.
  EXPECT_THAT((*buf)->WriteFrame(0, nullptr, 16),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT((*buf)->ReadFrame(0, nullptr, 16),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Zero frame_bytes checks.
  EXPECT_THAT((*buf)->WriteFrame(0, frame.data(), 0),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT((*buf)->ReadFrame(0, frame.data(), 0),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Single frame larger than entire buffer (33 > 32).
  std::vector<uint8_t> oversized(33, 7);
  EXPECT_THAT((*buf)->WriteFrame(0, oversized.data(), oversized.size()),
              StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT((*buf)->ReadFrame(0, oversized.data(), oversized.size()),
              StatusIs(absl::StatusCode::kOutOfRange));

  // Partial-frame overflow on non-divisible buffer size (1 * 20 + 20 = 40 > 32).
  std::vector<uint8_t> partial(20, 9);
  EXPECT_THAT((*buf)->WriteFrame(1, partial.data(), partial.size()),
              StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT((*buf)->ReadFrame(1, partial.data(), partial.size()),
              StatusIs(absl::StatusCode::kOutOfRange));

  // Out-of-bounds frame_index (index 2 * 16 = 32, 32 + 16 > 32).
  EXPECT_THAT((*buf)->WriteFrame(2, frame.data(), 16),
              StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT((*buf)->ReadFrame(2, frame.data(), 16),
              StatusIs(absl::StatusCode::kOutOfRange));

  // Integer overflow in frame_index * frame_bytes (wraps to 0 on 64-bit).
  constexpr size_t kOverflowIndex =
      (std::numeric_limits<size_t>::max() / 16) + 1;
  EXPECT_THAT((*buf)->WriteFrame(kOverflowIndex, frame.data(), 16),
              StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT((*buf)->ReadFrame(kOverflowIndex, frame.data(), 16),
              StatusIs(absl::StatusCode::kOutOfRange));
}

}  // namespace
}  // namespace viduce::engine::interpolate
