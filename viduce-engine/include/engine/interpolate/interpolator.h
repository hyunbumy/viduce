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

// Abstract interface for an active streaming video frame interpolation
// session. Implementations manage internal chunking/buffering according to
// backend requirements, are constructed in an initialized state (e.g. via a
// factory method accepting `InterpolationConfig`), and release resources via
// RAII on destruction. Not thread-safe.
class Interpolator {
 public:
  virtual ~Interpolator() = default;

  // Feeds a single video frame into the interpolation session. Returns any
  // interpolated frames produced once an internal chunk is ready, or an empty
  // vector while buffering. Returned frames have `config.stream_index` and
  // `config.output_pix_fmt` set, with `pts` left unset (AV_NOPTS_VALUE) for
  // the caller to assign. Fails with kFailedPrecondition after Flush().
  virtual absl::StatusOr<std::vector<std::unique_ptr<Frame>>> PushFrame(
      std::unique_ptr<Frame> frame) = 0;

  // Signals end-of-stream and flushes any remaining buffered frames as the
  // final chunk. Returns an empty vector if no frames were buffered or if
  // already flushed.
  virtual absl::StatusOr<std::vector<std::unique_ptr<Frame>>> Flush() = 0;
};

}  // namespace viduce::engine::interpolate
