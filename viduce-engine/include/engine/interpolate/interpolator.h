#pragma once

#include <memory>
#include <vector>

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

// Abstract interface for an active chunk-based video frame interpolation
// session. Implementations are constructed in an initialized state (e.g. via a
// factory method accepting `InterpolationConfig`) and release resources via
// RAII on destruction. Not thread-safe.
class Interpolator {
 public:
  virtual ~Interpolator() = default;

  // Interpolates a contiguous batch of video frames. Set `is_last_chunk` to
  // true on the final chunk of the stream so stateful backends can flush/clear
  // boundary state. Returned frames have `config.stream_index` and
  // `config.output_pix_fmt` set, with `pts` left unset (AV_NOPTS_VALUE) for
  // the caller to assign.
  virtual absl::StatusOr<std::vector<std::unique_ptr<Frame>>> InterpolateChunk(
      const std::vector<Frame*>& input_frames, bool is_last_chunk) = 0;
};

}  // namespace viduce::engine::interpolate
