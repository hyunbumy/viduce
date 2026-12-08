#include "engine/interpolate/shm_frame_packer.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "engine/frame.h"
#include "engine/interpolate/shm_buffer.h"
#include "engine/media_info.h"
#include "engine/util.h"

extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}  // extern "C"

namespace viduce::engine::interpolate {

namespace {

constexpr int kRgbChannels = 3;
using ::viduce::engine::util::AvErrToStr;

absl::Status ValidateDimensions(int width, int height) {
  if (width <= 0 || height <= 0) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Invalid packer dimensions: %dx%d", width, height));
  }
  if (width > std::numeric_limits<int>::max() / kRgbChannels) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Packer width %d overflows RGB24 row stride", width));
  }
  const size_t stride =
      static_cast<size_t>(width) * static_cast<size_t>(kRgbChannels);
  if (static_cast<size_t>(height) >
      std::numeric_limits<size_t>::max() / stride) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Packer dimensions %dx%d overflow frame byte size", width, height));
  }
  return absl::OkStatus();
}

absl::Status ValidateFrameSlot(size_t frame_index, size_t buffer_size,
                               size_t bytes_per_frame) {
  if (bytes_per_frame > buffer_size ||
      frame_index > (buffer_size - bytes_per_frame) / bytes_per_frame) {
    return absl::OutOfRangeError(absl::StrFormat(
        "Frame slot %zu (%zu bytes per frame) exceeds ShmBuffer size (%zu "
        "bytes)",
        frame_index, bytes_per_frame, buffer_size));
  }
  return absl::OkStatus();
}

absl::Status ValidatePackInputs(size_t frame_index, Frame* frame,
                                const ShmBuffer* buffer, int width, int height,
                                size_t bytes_per_frame) {
  if (buffer == nullptr) {
    return absl::InvalidArgumentError("Destination ShmBuffer is null");
  }
  if (buffer->access_mode() == ShmBuffer::AccessMode::kReadOnly) {
    return absl::PermissionDeniedError(
        "Cannot pack frame into read-only ShmBuffer");
  }
  if (absl::Status status =
          ValidateFrameSlot(frame_index, buffer->size(), bytes_per_frame);
      !status.ok()) {
    return status;
  }
  if (frame == nullptr || frame->frame() == nullptr) {
    return absl::InvalidArgumentError("Input frame is null");
  }
  if (frame->media_type() != AVMEDIA_TYPE_VIDEO) {
    return absl::InvalidArgumentError("Input frame is not a video frame");
  }

  AVFrame* av_frame = frame->frame();
  if (av_frame->width != width || av_frame->height != height) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Input frame dimensions (%dx%d) do not match packer (%dx%d)",
        av_frame->width, av_frame->height, width, height));
  }
  // TODO: Only checks plane 0; if untrusted multi-plane AVFrames are passed in
  // the future, validate every plane pointer and linesize[p].
  if (av_frame->data[0] == nullptr) {
    return absl::InvalidArgumentError("Input frame has unallocated pixel data");
  }
  const AVPixelFormat src_fmt = static_cast<AVPixelFormat>(av_frame->format);
  if (av_pix_fmt_desc_get(src_fmt) == nullptr ||
      !sws_isSupportedInput(src_fmt)) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Input frame has unsupported pixel format: %d", av_frame->format));
  }
  return absl::OkStatus();
}

absl::Status ValidateUnpackInputs(size_t frame_index, const ShmBuffer& buffer,
                                  AVPixelFormat output_pix_fmt,
                                  size_t bytes_per_frame) {
  if (!ShmFramePacker::IsSupportedOutputFormat(output_pix_fmt)) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Unsupported output pixel format: %d",
        static_cast<int>(output_pix_fmt)));
  }
  return ValidateFrameSlot(frame_index, buffer.size(), bytes_per_frame);
}

}  // namespace

bool ShmFramePacker::IsSupportedOutputFormat(AVPixelFormat output_pix_fmt) {
  return av_pix_fmt_desc_get(output_pix_fmt) != nullptr &&
         sws_isSupportedOutput(output_pix_fmt) != 0;
}

absl::StatusOr<std::unique_ptr<ShmFramePacker>> ShmFramePacker::Create(
    int width, int height) {
  if (absl::Status status = ValidateDimensions(width, height); !status.ok()) {
    return status;
  }

  const size_t bytes_per_frame = static_cast<size_t>(width) *
                                 static_cast<size_t>(height) *
                                 static_cast<size_t>(kRgbChannels);
  return std::unique_ptr<ShmFramePacker>(
      new ShmFramePacker(width, height, bytes_per_frame));
}

ShmFramePacker::ShmFramePacker(int width, int height, size_t bytes_per_frame)
    : width_(width), height_(height), bytes_per_frame_(bytes_per_frame) {}

ShmFramePacker::~ShmFramePacker() {
  if (pack_sws_ctx_ != nullptr) {
    sws_freeContext(pack_sws_ctx_);
  }
  if (unpack_sws_ctx_ != nullptr) {
    sws_freeContext(unpack_sws_ctx_);
  }
}

absl::Status ShmFramePacker::PackFrame(size_t frame_index, Frame* frame,
                                       ShmBuffer* buffer) {
  if (absl::Status status = ValidatePackInputs(
          frame_index, frame, buffer, width_, height_, bytes_per_frame_);
      !status.ok()) {
    return status;
  }

  AVFrame* av_frame = frame->frame();
  const AVPixelFormat src_fmt = static_cast<AVPixelFormat>(av_frame->format);
  pack_sws_ctx_ = sws_getCachedContext(
      pack_sws_ctx_, width_, height_, src_fmt, width_, height_,
      AV_PIX_FMT_RGB24, SWS_BILINEAR, /*srcFilter=*/nullptr,
      /*dstFilter=*/nullptr, /*param=*/nullptr);
  if (pack_sws_ctx_ == nullptr) {
    return absl::InternalError(
        "Failed to initialize SwsContext for frame packing");
  }

  if (staging_buffer_.size() != bytes_per_frame_) {
    staging_buffer_.resize(bytes_per_frame_);
  }

  // sws_scale reads all 4 plane slots internally even for packed 1-plane RGB24.
  const int dst_stride[4] = {width_ * kRgbChannels, 0, 0, 0};
  uint8_t* dst_slice[4] = {staging_buffer_.data(), nullptr, nullptr, nullptr};
  int scaled_h = sws_scale(pack_sws_ctx_, av_frame->data, av_frame->linesize, 0,
                           height_, dst_slice, dst_stride);
  if (scaled_h != height_) {
    return absl::InternalError(absl::StrFormat(
        "sws_scale failed packing frame %zu: expected %d rows, got %d",
        frame_index, height_, scaled_h));
  }

  return buffer->WriteFrame(frame_index, staging_buffer_.data(),
                            bytes_per_frame_);
}

absl::StatusOr<std::unique_ptr<Frame>> ShmFramePacker::UnpackFrame(
    size_t frame_index, const ShmBuffer& buffer, StreamIndex stream_index,
    AVPixelFormat output_pix_fmt) {
  if (absl::Status status = ValidateUnpackInputs(
          frame_index, buffer, output_pix_fmt, bytes_per_frame_);
      !status.ok()) {
    return status;
  }

  if (staging_buffer_.size() != bytes_per_frame_) {
    staging_buffer_.resize(bytes_per_frame_);
  }
  if (absl::Status status = buffer.ReadFrame(
          frame_index, staging_buffer_.data(), bytes_per_frame_);
      !status.ok()) {
    return status;
  }

  unpack_sws_ctx_ = sws_getCachedContext(
      unpack_sws_ctx_, width_, height_, AV_PIX_FMT_RGB24, width_, height_,
      output_pix_fmt, SWS_BILINEAR, /*srcFilter=*/nullptr,
      /*dstFilter=*/nullptr, /*param=*/nullptr);
  if (unpack_sws_ctx_ == nullptr) {
    return absl::InternalError(
        "Failed to initialize SwsContext for frame unpacking");
  }

  absl::StatusOr<std::unique_ptr<Frame>> frame =
      Frame::Create(stream_index, AVMEDIA_TYPE_VIDEO);
  if (!frame.ok()) {
    return frame.status();
  }

  AVFrame* av_frame = (*frame)->frame();
  av_frame->width = width_;
  av_frame->height = height_;
  av_frame->format = output_pix_fmt;

  int buf_res = av_frame_get_buffer(av_frame, /*align=*/0);
  if (buf_res < 0) {
    return absl::InternalError(absl::StrFormat(
        "Failed to allocate AVFrame buffer for frame %zu: %s", frame_index,
        AvErrToStr(buf_res)));
  }

  // sws_scale reads all 4 plane slots internally even for packed 1-plane RGB24.
  const int src_stride[4] = {width_ * kRgbChannels, 0, 0, 0};
  const uint8_t* src_slice[4] = {staging_buffer_.data(), nullptr, nullptr,
                                 nullptr};
  int scaled_h = sws_scale(unpack_sws_ctx_, src_slice, src_stride, 0, height_,
                           av_frame->data, av_frame->linesize);
  if (scaled_h != height_) {
    return absl::InternalError(absl::StrFormat(
        "sws_scale failed unpacking frame %zu: expected %d rows, got %d",
        frame_index, height_, scaled_h));
  }

  return frame;
}

}  // namespace viduce::engine::interpolate
