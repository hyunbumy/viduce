#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/frame.h"
#include "engine/interpolate/shm_buffer.h"
#include "engine/media_info.h"

extern "C" {
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}  // extern "C"

namespace viduce::engine::interpolate {

// Converts video `Frame` objects to and from tightly-packed RGB24 slots in a
// `ShmBuffer`. Caches `SwsContext` instances and a single-frame staging buffer
// across calls to avoid repeated initialization and allocation overhead.
// Not thread-safe.
class ShmFramePacker {
 public:
  // Returns true if `output_pix_fmt` is a valid format supported as an
  // `UnpackFrame()` destination.
  static bool IsSupportedOutputFormat(AVPixelFormat output_pix_fmt);

  // Creates a packer for video frames with the given `width` and `height` in
  // pixels. Both dimensions must be positive and the RGB24 row stride
  // (`width * 3`) and frame size (`width * height * 3`) must not overflow.
  static absl::StatusOr<std::unique_ptr<ShmFramePacker>> Create(int width,
                                                                int height);

  ~ShmFramePacker();

  ShmFramePacker(const ShmFramePacker&) = delete;
  ShmFramePacker& operator=(const ShmFramePacker&) = delete;
  ShmFramePacker(ShmFramePacker&&) = delete;
  ShmFramePacker& operator=(ShmFramePacker&&) = delete;

  // Tightly-packed RGB24 byte size of a single frame (`width * height * 3`).
  size_t bytes_per_frame() const { return bytes_per_frame_; }

  // Converts `frame` to tightly-packed RGB24 and writes it into `buffer` at
  // slot `frame_index` (byte offset `frame_index * width * height * 3`).
  // `frame` must be a video frame matching the packer's dimensions, and
  // `buffer` must be writable and large enough to hold slot `frame_index`.
  absl::Status PackFrame(size_t frame_index, Frame* frame, ShmBuffer* buffer);

  // Reads a tightly-packed RGB24 frame from `buffer` at slot `frame_index` and
  // converts it into a new video `Frame` with pixel format `output_pix_fmt` and
  // stream index `stream_index`. Leaves presentation timestamps (`pts`) unset
  // (`AV_NOPTS_VALUE`) for the caller to assign according to stream timebase
  // and chunk offset.
  absl::StatusOr<std::unique_ptr<Frame>> UnpackFrame(
      size_t frame_index, const ShmBuffer& buffer,
      StreamIndex stream_index = StreamIndex{0},
      AVPixelFormat output_pix_fmt = AV_PIX_FMT_RGB24);

 private:
  ShmFramePacker(int width, int height, size_t bytes_per_frame);

  const int width_;
  const int height_;
  const size_t bytes_per_frame_;
  SwsContext* pack_sws_ctx_ = nullptr;
  SwsContext* unpack_sws_ctx_ = nullptr;
  std::vector<uint8_t> staging_buffer_;
};

}  // namespace viduce::engine::interpolate
