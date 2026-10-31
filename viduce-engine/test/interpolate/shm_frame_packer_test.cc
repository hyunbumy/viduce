#include "engine/interpolate/shm_frame_packer.h"

#include <algorithm>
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
#include "engine/frame.h"
#include "engine/interpolate/shm_buffer.h"
#include "engine/media_info.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "scoped_test_shm.h"

extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}  // extern "C"

namespace viduce::engine::interpolate {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::HasSubstr;
using ::viduce::engine::interpolate::testing::ScopedTestShm;

constexpr int kRgbChannels = 3;

std::string MakeUniqueShmName(std::string_view suffix) {
  return absl::StrFormat("/viduce_packer_test_%d_%s", ::getpid(), suffix);
}

absl::StatusOr<std::unique_ptr<Frame>> CreateSyntheticRgbFrame(
    int width, int height, uint8_t base_val,
    StreamIndex stream_index = StreamIndex{0}) {
  absl::StatusOr<std::unique_ptr<Frame>> frame =
      Frame::Create(stream_index, AVMEDIA_TYPE_VIDEO);
  if (!frame.ok()) {
    return frame.status();
  }
  AVFrame* av_frame = (*frame)->frame();
  av_frame->width = width;
  av_frame->height = height;
  av_frame->format = AV_PIX_FMT_RGB24;
  if (av_frame_get_buffer(av_frame, /*align=*/32) < 0) {
    return absl::InternalError("Failed to allocate AVFrame buffer");
  }

  for (int y = 0; y < height; ++y) {
    uint8_t* row = av_frame->data[0] + y * av_frame->linesize[0];
    for (int x = 0; x < width; ++x) {
      row[x * 3 + 0] = static_cast<uint8_t>((base_val + x + y) & 0xFF);
      row[x * 3 + 1] = static_cast<uint8_t>((base_val + x * 2 + y) & 0xFF);
      row[x * 3 + 2] = static_cast<uint8_t>((base_val + x + y * 3) & 0xFF);
    }
  }
  return frame;
}

absl::StatusOr<std::unique_ptr<Frame>> CreateSolidYuv420pFrame(int width,
                                                               int height,
                                                               uint8_t y_val,
                                                               uint8_t u_val,
                                                               uint8_t v_val) {
  absl::StatusOr<std::unique_ptr<Frame>> yuv_frame =
      Frame::Create(StreamIndex{0}, AVMEDIA_TYPE_VIDEO);
  if (!yuv_frame.ok()) {
    return yuv_frame.status();
  }
  AVFrame* av_frame = (*yuv_frame)->frame();
  av_frame->width = width;
  av_frame->height = height;
  av_frame->format = AV_PIX_FMT_YUV420P;
  if (av_frame_get_buffer(av_frame, /*align=*/0) < 0) {
    return absl::InternalError("Failed to allocate YUV420P AVFrame buffer");
  }

  for (int y = 0; y < height; ++y) {
    std::fill_n(av_frame->data[0] + y * av_frame->linesize[0], width, y_val);
  }
  for (int y = 0; y < height / 2; ++y) {
    std::fill_n(av_frame->data[1] + y * av_frame->linesize[1], width / 2,
                u_val);
    std::fill_n(av_frame->data[2] + y * av_frame->linesize[2], width / 2,
                v_val);
  }
  return yuv_frame;
}

TEST(ShmFramePackerTest, CreateRejectsInvalidAndOverflowingDimensions) {
  EXPECT_THAT(ShmFramePacker::Create(0, 8),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ShmFramePacker::Create(8, 0),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ShmFramePacker::Create(-4, 8),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ShmFramePacker::Create(8, -4),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Width * 3 overflows signed int stride.
  EXPECT_THAT(ShmFramePacker::Create(std::numeric_limits<int>::max(), 1),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("overflows RGB24 row stride")));
}

TEST(ShmFramePackerTest, PackAndUnpackRoundTripPreservesPixelsAndWireLayout) {
  constexpr int kWidth = 17;  // Odd width to exercise AVFrame row alignment padding.
  constexpr int kHeight = 12;
  constexpr size_t kNumFrames = 5;
  constexpr size_t kBytesPerFrame = kWidth * kHeight * kRgbChannels;
  const std::string shm_name = MakeUniqueShmName("roundtrip");

  std::vector<std::unique_ptr<Frame>> input_frames;
  for (size_t i = 0; i < kNumFrames; ++i) {
    absl::StatusOr<std::unique_ptr<Frame>> f = CreateSyntheticRgbFrame(
        kWidth, kHeight, static_cast<uint8_t>(i * 30), StreamIndex{2});
    ABSL_ASSERT_OK(f);
    input_frames.push_back(*std::move(f));
  }

  ScopedTestShm segment(shm_name, kNumFrames * kBytesPerFrame);
  absl::StatusOr<std::unique_ptr<ShmBuffer>> shm =
      ShmBuffer::Open(shm_name, kNumFrames * kBytesPerFrame);
  ABSL_ASSERT_OK(shm);
  absl::StatusOr<std::unique_ptr<ShmBuffer>> ro_shm = ShmBuffer::Open(
      shm_name, kNumFrames * kBytesPerFrame, ShmBuffer::AccessMode::kReadOnly);
  ABSL_ASSERT_OK(ro_shm);

  absl::StatusOr<std::unique_ptr<ShmFramePacker>> packer =
      ShmFramePacker::Create(kWidth, kHeight);
  ABSL_ASSERT_OK(packer);

  for (size_t i = 0; i < kNumFrames; ++i) {
    EXPECT_THAT((*packer)->PackFrame(i, input_frames[i].get(), shm->get()),
                IsOk());
  }

  // Verify raw tightly-packed RGB24 wire layout directly in SHM (no row padding)
  // and verify unpacking from a read-only ShmBuffer (production output path).
  std::vector<uint8_t> raw_rgb(kBytesPerFrame);
  for (size_t i = 0; i < kNumFrames; ++i) {
    AVFrame* orig_av = input_frames[i]->frame();

    EXPECT_THAT((*ro_shm)->ReadFrame(i, raw_rgb.data(), kBytesPerFrame),
                IsOk());
    for (int y = 0; y < kHeight; ++y) {
      const uint8_t* orig_row = orig_av->data[0] + y * orig_av->linesize[0];
      const uint8_t* shm_row = raw_rgb.data() + y * kWidth * kRgbChannels;
      for (int b = 0; b < kWidth * kRgbChannels; ++b) {
        ASSERT_EQ(shm_row[b], orig_row[b])
            << "SHM wire mismatch at frame " << i << " row " << y << " byte "
            << b;
      }
    }

    absl::StatusOr<std::unique_ptr<Frame>> unpacked = (*packer)->UnpackFrame(
        i, **ro_shm, StreamIndex{2}, AV_PIX_FMT_RGB24);
    ABSL_ASSERT_OK(unpacked);

    Frame* out = unpacked->get();
    EXPECT_EQ(static_cast<int>(out->stream_index()), 2);
    EXPECT_EQ(out->media_type(), AVMEDIA_TYPE_VIDEO);

    AVFrame* out_av = out->frame();
    ASSERT_EQ(out_av->width, kWidth);
    ASSERT_EQ(out_av->height, kHeight);
    ASSERT_EQ(out_av->format, AV_PIX_FMT_RGB24);
    EXPECT_EQ(out_av->pts, AV_NOPTS_VALUE);

    for (int y = 0; y < kHeight; ++y) {
      const uint8_t* orig_row = orig_av->data[0] + y * orig_av->linesize[0];
      const uint8_t* out_row = out_av->data[0] + y * out_av->linesize[0];
      for (int b = 0; b < kWidth * kRgbChannels; ++b) {
        ASSERT_EQ(out_row[b], orig_row[b])
            << "Unpack mismatch at frame " << i << " row " << y << " byte "
            << b;
      }
    }
  }
}

TEST(ShmFramePackerTest, PackYuv420pAndUnpackRoundTrip) {
  constexpr int kWidth = 16;
  constexpr int kHeight = 16;
  constexpr size_t kBytesPerFrame = kWidth * kHeight * kRgbChannels;
  // In-gamut non-gray Y, U, V values (distinct U and V catch swapped planes).
  constexpr uint8_t kY = 130;
  constexpr uint8_t kU = 170;
  constexpr uint8_t kV = 90;
  const std::string shm_name = MakeUniqueShmName("yuv");

  absl::StatusOr<std::unique_ptr<Frame>> yuv_frame =
      CreateSolidYuv420pFrame(kWidth, kHeight, kY, kU, kV);
  ABSL_ASSERT_OK(yuv_frame);

  ScopedTestShm segment(shm_name, kBytesPerFrame);
  absl::StatusOr<std::unique_ptr<ShmBuffer>> shm =
      ShmBuffer::Open(shm_name, kBytesPerFrame);
  ABSL_ASSERT_OK(shm);

  absl::StatusOr<std::unique_ptr<ShmFramePacker>> packer =
      ShmFramePacker::Create(kWidth, kHeight);
  ABSL_ASSERT_OK(packer);
  EXPECT_THAT((*packer)->PackFrame(0, yuv_frame->get(), shm->get()), IsOk());

  absl::StatusOr<std::unique_ptr<Frame>> unpacked =
      (*packer)->UnpackFrame(0, **shm, StreamIndex{0}, AV_PIX_FMT_YUV420P);
  ABSL_ASSERT_OK(unpacked);

  AVFrame* out_av = (*unpacked)->frame();
  EXPECT_EQ(out_av->format, AV_PIX_FMT_YUV420P);
  EXPECT_EQ(out_av->pts, AV_NOPTS_VALUE);
  for (int y = 0; y < kHeight; ++y) {
    const uint8_t* y_row = out_av->data[0] + y * out_av->linesize[0];
    for (int x = 0; x < kWidth; ++x) {
      ASSERT_NEAR(y_row[x], kY, 3);
    }
  }
  for (int y = 0; y < kHeight / 2; ++y) {
    const uint8_t* u_row = out_av->data[1] + y * out_av->linesize[1];
    const uint8_t* v_row = out_av->data[2] + y * out_av->linesize[2];
    for (int x = 0; x < kWidth / 2; ++x) {
      ASSERT_NEAR(u_row[x], kU, 3);
      ASSERT_NEAR(v_row[x], kV, 3);
    }
  }
}

TEST(ShmFramePackerTest, HandlesFormatChangesAcrossPackAndUnpackCalls) {
  constexpr int kWidth = 16;
  constexpr int kHeight = 16;
  constexpr size_t kBytesPerFrame = kWidth * kHeight * kRgbChannels;
  const std::string shm_name = MakeUniqueShmName("mixed_fmt");

  absl::StatusOr<std::unique_ptr<Frame>> rgb_frame =
      CreateSyntheticRgbFrame(kWidth, kHeight, 64);
  ABSL_ASSERT_OK(rgb_frame);
  absl::StatusOr<std::unique_ptr<Frame>> yuv_frame =
      CreateSolidYuv420pFrame(kWidth, kHeight, 130, 170, 90);
  ABSL_ASSERT_OK(yuv_frame);

  ScopedTestShm segment(shm_name, 2 * kBytesPerFrame);
  absl::StatusOr<std::unique_ptr<ShmBuffer>> shm =
      ShmBuffer::Open(shm_name, 2 * kBytesPerFrame);
  ABSL_ASSERT_OK(shm);

  absl::StatusOr<std::unique_ptr<ShmFramePacker>> packer =
      ShmFramePacker::Create(kWidth, kHeight);
  ABSL_ASSERT_OK(packer);

  // Mixed input formats across PackFrame calls exercise cached SwsContext
  // re-initialization.
  EXPECT_THAT((*packer)->PackFrame(0, rgb_frame->get(), shm->get()), IsOk());
  EXPECT_THAT((*packer)->PackFrame(1, yuv_frame->get(), shm->get()), IsOk());

  // Consecutive UnpackFrame calls with different output pixel formats.
  absl::StatusOr<std::unique_ptr<Frame>> as_rgb =
      (*packer)->UnpackFrame(0, **shm, StreamIndex{0}, AV_PIX_FMT_RGB24);
  ABSL_ASSERT_OK(as_rgb);
  EXPECT_EQ((*as_rgb)->frame()->format, AV_PIX_FMT_RGB24);
  for (int y = 0; y < kHeight; ++y) {
    const uint8_t* orig_row =
        (*rgb_frame)->frame()->data[0] + y * (*rgb_frame)->frame()->linesize[0];
    const uint8_t* out_row =
        (*as_rgb)->frame()->data[0] + y * (*as_rgb)->frame()->linesize[0];
    for (int b = 0; b < kWidth * kRgbChannels; ++b) {
      ASSERT_EQ(out_row[b], orig_row[b]);
    }
  }

  absl::StatusOr<std::unique_ptr<Frame>> as_yuv =
      (*packer)->UnpackFrame(1, **shm, StreamIndex{0}, AV_PIX_FMT_YUV420P);
  ABSL_ASSERT_OK(as_yuv);
  EXPECT_EQ((*as_yuv)->frame()->format, AV_PIX_FMT_YUV420P);
  EXPECT_NEAR((*as_yuv)->frame()->data[0][0], 130, 3);
  EXPECT_NEAR((*as_yuv)->frame()->data[1][0], 170, 3);
  EXPECT_NEAR((*as_yuv)->frame()->data[2][0], 90, 3);
}

TEST(ShmFramePackerTest, RejectsInvalidInputs) {
  constexpr int kWidth = 8;
  constexpr int kHeight = 8;
  constexpr size_t kBytesPerFrame = kWidth * kHeight * kRgbChannels;
  const std::string shm_name = MakeUniqueShmName("invalid");

  ScopedTestShm segment(shm_name, kBytesPerFrame);
  absl::StatusOr<std::unique_ptr<ShmBuffer>> shm =
      ShmBuffer::Open(shm_name, kBytesPerFrame);
  ABSL_ASSERT_OK(shm);

  absl::StatusOr<std::unique_ptr<ShmBuffer>> ro_shm =
      ShmBuffer::Open(shm_name, kBytesPerFrame, ShmBuffer::AccessMode::kReadOnly);
  ABSL_ASSERT_OK(ro_shm);

  absl::StatusOr<std::unique_ptr<ShmFramePacker>> packer =
      ShmFramePacker::Create(kWidth, kHeight);
  ABSL_ASSERT_OK(packer);

  absl::StatusOr<std::unique_ptr<Frame>> valid_frame =
      CreateSyntheticRgbFrame(kWidth, kHeight, 0);
  ABSL_ASSERT_OK(valid_frame);

  // Null buffer.
  EXPECT_THAT((*packer)->PackFrame(0, valid_frame->get(), nullptr),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Read-only buffer.
  EXPECT_THAT((*packer)->PackFrame(0, valid_frame->get(), ro_shm->get()),
              StatusIs(absl::StatusCode::kPermissionDenied));
  // Null frame pointer.
  EXPECT_THAT((*packer)->PackFrame(0, nullptr, shm->get()),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Non-video frame.
  absl::StatusOr<std::unique_ptr<Frame>> audio_frame =
      Frame::Create(StreamIndex{0}, AVMEDIA_TYPE_AUDIO);
  ABSL_ASSERT_OK(audio_frame);
  EXPECT_THAT((*packer)->PackFrame(0, audio_frame->get(), shm->get()),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("not a video frame")));

  // Mismatched dimensions.
  absl::StatusOr<std::unique_ptr<Frame>> wrong_dim =
      CreateSyntheticRgbFrame(4, 4, 0);
  ABSL_ASSERT_OK(wrong_dim);
  EXPECT_THAT((*packer)->PackFrame(0, wrong_dim->get(), shm->get()),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("do not match packer")));

  // Unallocated pixel data.
  absl::StatusOr<std::unique_ptr<Frame>> unallocated =
      Frame::Create(StreamIndex{0}, AVMEDIA_TYPE_VIDEO);
  ABSL_ASSERT_OK(unallocated);
  (*unallocated)->frame()->width = kWidth;
  (*unallocated)->frame()->height = kHeight;
  (*unallocated)->frame()->format = AV_PIX_FMT_RGB24;
  EXPECT_THAT((*packer)->PackFrame(0, unallocated->get(), shm->get()),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("unallocated pixel data")));

  // Invalid / out-of-range / unsupported hardware pixel formats on input frame.
  absl::StatusOr<std::unique_ptr<Frame>> bad_fmt =
      CreateSyntheticRgbFrame(kWidth, kHeight, 0);
  ABSL_ASSERT_OK(bad_fmt);
  for (int fmt : {static_cast<int>(AV_PIX_FMT_NONE),
                  static_cast<int>(AV_PIX_FMT_NB),
                  static_cast<int>(AV_PIX_FMT_CUDA)}) {
    (*bad_fmt)->frame()->format = fmt;
    EXPECT_THAT((*packer)->PackFrame(0, bad_fmt->get(), shm->get()),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         HasSubstr("unsupported pixel format")));
  }

  // Out-of-range and overflowing frame_index on 1-frame SHM.
  EXPECT_THAT((*packer)->PackFrame(1, valid_frame->get(), shm->get()),
              StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT((*packer)->PackFrame(std::numeric_limits<size_t>::max(),
                                   valid_frame->get(), shm->get()),
              StatusIs(absl::StatusCode::kOutOfRange));

  // Unpack bounds and format checks.
  for (AVPixelFormat fmt :
       {AV_PIX_FMT_NONE, AV_PIX_FMT_NB, AV_PIX_FMT_CUDA}) {
    EXPECT_THAT((*packer)->UnpackFrame(0, **shm, StreamIndex{0}, fmt),
                StatusIs(absl::StatusCode::kInvalidArgument,
                         HasSubstr("Unsupported output pixel format")));
  }
  EXPECT_THAT((*packer)->UnpackFrame(1, **shm),
              StatusIs(absl::StatusCode::kOutOfRange));
  EXPECT_THAT((*packer)->UnpackFrame(std::numeric_limits<size_t>::max(), **shm),
              StatusIs(absl::StatusCode::kOutOfRange));

  // Valid pack/unpack still succeeds after rejected calls (cached SwsContext
  // remains intact).
  EXPECT_THAT((*packer)->PackFrame(0, valid_frame->get(), shm->get()), IsOk());
  EXPECT_THAT((*packer)->UnpackFrame(0, **ro_shm, StreamIndex{0},
                                     AV_PIX_FMT_RGB24),
              IsOk());
}

}  // namespace
}  // namespace viduce::engine::interpolate
