#include "engine/engine_api.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/enhancement_pipeline.h"
#include "engine/interpolate/interpolator.h"
#include "engine/interpolate/ldf_vfi_client.h"
#include "engine/upscale/model.h"
#include "engine/upscale/model_impl.h"
#include "grpcpp/grpcpp.h"
#include "spdlog/spdlog.h"

namespace viduce::engine {
namespace {

using ::viduce::engine::interpolate::InterpolationConfig;
using ::viduce::engine::interpolate::Interpolator;
using ::viduce::engine::interpolate::LdfVfiClient;
using ::viduce::engine::upscale::ModelImpl;

absl::StatusOr<ModelImpl> LoadUpscalerModelFromEnv() {
  const char* model_path = std::getenv("VIDUCE_UPSCALER_PATH");
  if (model_path == nullptr || *model_path == '\0') {
    return absl::FailedPreconditionError(
        "VIDUCE_UPSCALER_PATH environment variable is not set");
  }
  return ModelImpl::Create(model_path);
}

absl::Status EnhanceVideoInternal(const char* input_path,
                                  const char* output_dir) {
  if (input_path == nullptr || output_dir == nullptr) {
    return absl::InvalidArgumentError(
        "input_path and output_dir must not be null");
  }
  absl::StatusOr<ModelImpl> model = LoadUpscalerModelFromEnv();
  if (!model.ok()) {
    return model.status();
  }

  EnhancementPipelineConfig config{
      .input_path = std::string(input_path),
      .output_path =
          (std::filesystem::path(output_dir) / "output.mp4").string(),
      .temporal_scale_factor = 1,
  };
  return EnhancementPipeline::Run(config, /*interpolator_factory=*/nullptr,
                                  &(*model));
}

absl::Status EnhanceVideoWithVfiInternal(const char* input_path,
                                         const char* output_path,
                                         int temporal_scale_factor,
                                         int sampling_steps, int enable_upscale,
                                         const char* grpc_endpoint) {
  if (input_path == nullptr || output_path == nullptr) {
    return absl::InvalidArgumentError(
        "input_path and output_path must not be null");
  }

  std::optional<ModelImpl> model;
  if (enable_upscale != 0) {
    absl::StatusOr<ModelImpl> loaded = LoadUpscalerModelFromEnv();
    if (!loaded.ok()) {
      return loaded.status();
    }
    model.emplace(std::move(*loaded));
  }

  InterpolatorFactory factory;
  if (temporal_scale_factor > 1) {
    if (grpc_endpoint == nullptr || *grpc_endpoint == '\0') {
      return absl::InvalidArgumentError(
          "grpc_endpoint must be non-empty when temporal_scale_factor > 1");
    }
    std::shared_ptr<grpc::Channel> channel = grpc::CreateChannel(
        std::string(grpc_endpoint), grpc::InsecureChannelCredentials());
    factory = [channel = std::move(channel)](const InterpolationConfig& cfg)
        -> absl::StatusOr<std::unique_ptr<Interpolator>> {
      return LdfVfiClient::Create(channel, cfg);
    };
  }

  EnhancementPipelineConfig config{
      .input_path = std::string(input_path),
      .output_path = std::string(output_path),
      .temporal_scale_factor = temporal_scale_factor,
      .sampling_steps = sampling_steps,
  };
  return EnhancementPipeline::Run(config, std::move(factory),
                                  model.has_value() ? &(*model) : nullptr);
}

int LogAndReturnCode(std::string_view api_name, const absl::Status& status) {
  if (!status.ok()) {
    spdlog::error("{} failed: {}", api_name, status.message());
  }
  return status.raw_code();
}

}  // namespace
}  // namespace viduce::engine

int DecodeVideo(const char* input_path) {
  (void)input_path;
  spdlog::error("deprecated");
  return absl::UnimplementedError("Deprecated").raw_code();
}

int EnhanceVideo(const char* input_path, const char* output_dir) {
  try {
    return viduce::engine::LogAndReturnCode(
        "EnhanceVideo",
        viduce::engine::EnhanceVideoInternal(input_path, output_dir));
  } catch (const std::exception& e) {
    return viduce::engine::LogAndReturnCode("EnhanceVideo",
                                            absl::InternalError(e.what()));
  } catch (...) {
    return viduce::engine::LogAndReturnCode(
        "EnhanceVideo", absl::InternalError("Unknown C++ exception"));
  }
}

int EnhanceVideoWithVfi(const char* input_path, const char* output_path,
                        int temporal_scale_factor, int sampling_steps,
                        int enable_upscale, const char* grpc_endpoint) {
  try {
    return viduce::engine::LogAndReturnCode(
        "EnhanceVideoWithVfi",
        viduce::engine::EnhanceVideoWithVfiInternal(
            input_path, output_path, temporal_scale_factor, sampling_steps,
            enable_upscale, grpc_endpoint));
  } catch (const std::exception& e) {
    return viduce::engine::LogAndReturnCode("EnhanceVideoWithVfi",
                                            absl::InternalError(e.what()));
  } catch (...) {
    return viduce::engine::LogAndReturnCode(
        "EnhanceVideoWithVfi", absl::InternalError("Unknown C++ exception"));
  }
}

int ReceiveFrame(const uint8_t* data, size_t size) {
  (void)data;
  (void)size;
  spdlog::error("unimplemented");
  return absl::UnimplementedError("unimplemented").raw_code();
}
