#pragma once

#include <memory>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/frame.h"
#include "engine/media_info.h"

extern "C" {
#include <libavutil/pixfmt.h>
}  // extern "C"

namespace viduce::engine::interpolate {

// Parameters configuring a video frame interpolation session.
struct InterpolationConfig {
  int width = 0;
  int height = 0;
  int temporal_scale_factor = 4;
  int sampling_steps = 16;
  StreamIndex stream_index = StreamIndex{0};
  AVPixelFormat output_pix_fmt = AV_PIX_FMT_RGB24;
};

// Abstract interface for chunk-based video frame interpolation backends.
// Not thread-safe.
class Interpolator {
 public:
  virtual ~Interpolator() = default;

  // Initializes (or replaces) an active interpolation session for video frames
  // matching `config`. Must succeed before calling InterpolateChunk().
  virtual absl::Status Init(const InterpolationConfig& config) = 0;

  // Interpolates a contiguous batch of video frames. Set `is_last_chunk` to
  // true on the final chunk of the stream so stateful backends can flush/clear
  // boundary state. Returned frames have `config.stream_index` and
  // `config.output_pix_fmt` set, with `pts` left unset (AV_NOPTS_VALUE) for
  // the caller to assign.
  virtual absl::StatusOr<std::vector<std::unique_ptr<Frame>>> InterpolateChunk(
      const std::vector<Frame*>& input_frames, bool is_last_chunk) = 0;

  // Tears down the active interpolation session and releases resources.
  // Succeeds idempotently if no session is active.
  virtual absl::Status Close() = 0;
};

}  // namespace viduce::engine::interpolate
