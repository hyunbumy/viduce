#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/interpolate/interpolator.h"
#include "engine/upscale/model.h"

namespace viduce::engine {

// Configuration for EnhancementPipeline::Run().
struct EnhancementPipelineConfig {
  std::string input_path;
  std::string output_path;

  // Frame interpolation settings. Set temporal_scale_factor > 1 (with a
  // non-null InterpolatorFactory) to enable temporal interpolation.
  int temporal_scale_factor = 1;
  int sampling_steps = 16;
  size_t chunk_size = 15;
};

// Factory that constructs an initialized Interpolator session once input video
// stream metadata has been inspected.
using InterpolatorFactory =
    std::function<absl::StatusOr<std::unique_ptr<interpolate::Interpolator>>(
        const interpolate::InterpolationConfig&)>;

// Coordinates the streaming video enhancement pipeline:
//   FrameReader -> [ChunkBuffer -> Interpolator] -> [Upscaler] -> FrameWriter
//
// Both interpolation (temporal_scale_factor > 1 + interpolator_factory) and
// spatial upscaling (upscaler_model != nullptr) are optional.
class EnhancementPipeline {
 public:
  // Runs the enhancement pipeline from `config.input_path` to
  // `config.output_path`. `interpolator_factory` is required when
  // `config.temporal_scale_factor > 1`. `upscaler_model` may be null to skip
  // spatial upscaling; if non-null, it must outlive this call.
  static absl::Status Run(const EnhancementPipelineConfig& config,
                          InterpolatorFactory interpolator_factory = nullptr,
                          upscale::Model* upscaler_model = nullptr);
};

}  // namespace viduce::engine
