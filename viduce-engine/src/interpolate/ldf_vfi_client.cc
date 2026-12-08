#include "engine/interpolate/ldf_vfi_client.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "engine/frame.h"
#include "engine/interpolate/interpolator.h"
#include "engine/interpolate/shm_buffer.h"
#include "engine/interpolate/shm_frame_packer.h"
#include "grpcpp/grpcpp.h"
#include "ldfvfi/v1/service.grpc.pb.h"
#include "ldfvfi/v1/service.pb.h"
#include "spdlog/spdlog.h"

namespace viduce::engine::interpolate {

namespace {

constexpr int kRgbChannels = 3;
constexpr size_t kMaxSessionIdLength = 128;

absl::Status GrpcStatusToAbsl(const grpc::Status& status) {
  if (status.ok()) {
    return absl::OkStatus();
  }
  const int code = static_cast<int>(status.error_code());
  const absl::StatusCode absl_code =
      (code > 0 && code <= static_cast<int>(absl::StatusCode::kUnauthenticated))
          ? static_cast<absl::StatusCode>(code)
          : absl::StatusCode::kUnknown;
  return absl::Status(absl_code, status.error_message());
}

absl::Status ValidateSessionId(std::string_view session_id) {
  if (session_id.empty()) {
    return absl::InternalError(
        "CreateSession returned an empty session_id from daemon");
  }
  if (session_id.size() > kMaxSessionIdLength) {
    return absl::InternalError(
        absl::StrFormat("Daemon returned overly long session_id (%zu bytes)",
                        session_id.size()));
  }
  const bool valid_chars =
      std::all_of(session_id.begin(), session_id.end(), [](unsigned char c) {
        return absl::ascii_isalnum(c) || c == '_' || c == '-';
      });
  if (!valid_chars) {
    return absl::InternalError(
        "Daemon returned session_id containing invalid characters");
  }
  return absl::OkStatus();
}

absl::Status DestroyRemoteSession(viduce::ldfvfi::LdfVfiService::Stub* stub,
                                  std::string_view session_id,
                                  std::chrono::milliseconds close_timeout) {
  viduce::ldfvfi::DestroySessionRequest request;
  request.set_session_id(std::string(session_id));
  viduce::ldfvfi::DestroySessionResponse response;
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + close_timeout);
  grpc::Status rpc_status = stub->DestroySession(&context, request, &response);
  return GrpcStatusToAbsl(rpc_status);
}

}  // namespace

absl::StatusOr<std::unique_ptr<LdfVfiClient>> LdfVfiClient::Create(
    std::shared_ptr<grpc::ChannelInterface> channel,
    const InterpolationConfig& config, LdfVfiClientOptions options) {
  if (channel == nullptr) {
    return absl::InvalidArgumentError("gRPC channel must not be null");
  }
  if (options.rpc_timeout <= std::chrono::milliseconds::zero()) {
    return absl::InvalidArgumentError("rpc_timeout must be positive");
  }
  if (options.close_timeout <= std::chrono::milliseconds::zero()) {
    return absl::InvalidArgumentError("close_timeout must be positive");
  }
  if (config.temporal_scale_factor <= 0) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Invalid temporal_scale_factor: %d", config.temporal_scale_factor));
  }
  if (config.sampling_steps <= 0) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Invalid sampling_steps: %d", config.sampling_steps));
  }
  if (!ShmFramePacker::IsSupportedOutputFormat(config.output_pix_fmt)) {
    return absl::InvalidArgumentError(
        absl::StrFormat("Unsupported output_pix_fmt: %d",
                        static_cast<int>(config.output_pix_fmt)));
  }

  // Validate dimensions and construct the packer locally before making any RPC.
  absl::StatusOr<std::unique_ptr<ShmFramePacker>> packer =
      ShmFramePacker::Create(config.width, config.height);
  if (!packer.ok()) {
    return packer.status();
  }

  std::unique_ptr<viduce::ldfvfi::LdfVfiService::Stub> stub =
      viduce::ldfvfi::LdfVfiService::NewStub(std::move(channel));

  viduce::ldfvfi::CreateSessionRequest request;
  auto* metadata = request.mutable_media_metadata();
  metadata->set_width(config.width);
  metadata->set_height(config.height);
  metadata->set_channels(kRgbChannels);
  metadata->set_pixel_format(viduce::ldfvfi::PIXEL_FORMAT_RGB24);

  auto* params = request.mutable_params();
  params->set_temporal_scale_factor(config.temporal_scale_factor);
  params->set_sampling_steps(config.sampling_steps);

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + options.rpc_timeout);
  viduce::ldfvfi::CreateSessionResponse response;
  grpc::Status rpc_status = stub->CreateSession(&context, request, &response);
  if (!rpc_status.ok()) {
    return GrpcStatusToAbsl(rpc_status);
  }
  if (absl::Status id_status = ValidateSessionId(response.session_id());
      !id_status.ok()) {
    return id_status;
  }

  std::string session_id = response.session_id();
  // Ensure the server-side session and its /dev/shm segments are cleaned up if
  // attaching to either shared memory buffer fails.
  absl::Cleanup destroy_on_err = [&stub, &session_id,
                                  close_timeout = options.close_timeout] {
    if (absl::Status status =
            DestroyRemoteSession(stub.get(), session_id, close_timeout);
        !status.ok()) {
      spdlog::warn("DestroySession({}) failed during Create cleanup: {}",
                   session_id, status.ToString());
    }
  };

  const size_t min_frame_bytes = (*packer)->bytes_per_frame();
  const std::string in_shm_name = absl::StrCat("/viduce_", session_id, "_in");
  const std::string out_shm_name = absl::StrCat("/viduce_", session_id, "_out");

  absl::StatusOr<std::unique_ptr<ShmBuffer>> input_shm =
      ShmBuffer::Open(in_shm_name, /*min_size=*/min_frame_bytes,
                      ShmBuffer::AccessMode::kReadWrite);
  if (!input_shm.ok()) {
    return input_shm.status();
  }

  absl::StatusOr<std::unique_ptr<ShmBuffer>> output_shm =
      ShmBuffer::Open(out_shm_name, /*min_size=*/min_frame_bytes,
                      ShmBuffer::AccessMode::kReadOnly);
  if (!output_shm.ok()) {
    return output_shm.status();
  }

  std::move(destroy_on_err).Cancel();
  return std::unique_ptr<LdfVfiClient>(new LdfVfiClient(
      std::move(stub), options, std::move(session_id), config.stream_index,
      config.output_pix_fmt, std::move(*input_shm), std::move(*output_shm),
      std::move(*packer)));
}

LdfVfiClient::LdfVfiClient(
    std::unique_ptr<viduce::ldfvfi::LdfVfiService::Stub> stub,
    LdfVfiClientOptions options, std::string session_id,
    StreamIndex stream_index, AVPixelFormat output_pix_fmt,
    std::unique_ptr<ShmBuffer> input_shm, std::unique_ptr<ShmBuffer> output_shm,
    std::unique_ptr<ShmFramePacker> packer)
    : stub_(std::move(stub)),
      options_(options),
      session_id_(std::move(session_id)),
      stream_index_(stream_index),
      output_pix_fmt_(output_pix_fmt),
      input_shm_(std::move(input_shm)),
      output_shm_(std::move(output_shm)),
      packer_(std::move(packer)) {}

LdfVfiClient::~LdfVfiClient() {
  input_shm_.reset();
  output_shm_.reset();
  packer_.reset();

  if (absl::Status status = DestroyRemoteSession(stub_.get(), session_id_,
                                                 options_.close_timeout);
      !status.ok()) {
    spdlog::warn("DestroySession({}) failed: {}", session_id_,
                 status.ToString());
  }
}

absl::StatusOr<std::vector<std::unique_ptr<Frame>>>
LdfVfiClient::InterpolateChunk(const std::vector<Frame*>& input_frames,
                               bool is_last_chunk) {
  if (input_frames.empty()) {
    return absl::InvalidArgumentError("input_frames cannot be empty");
  }
  if (input_frames.size() >
      static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "input_frames size (%zu) exceeds int32_t max", input_frames.size()));
  }
  const size_t bytes_per_frame = packer_->bytes_per_frame();
  const size_t max_input_frames = input_shm_->size() / bytes_per_frame;
  if (input_frames.size() > max_input_frames) {
    return absl::OutOfRangeError(absl::StrFormat(
        "input_frames size (%zu) exceeds input SHM capacity (%zu frames)",
        input_frames.size(), max_input_frames));
  }

  for (size_t i = 0; i < input_frames.size(); ++i) {
    absl::Status pack_status =
        packer_->PackFrame(i, input_frames[i], input_shm_.get());
    if (!pack_status.ok()) {
      return pack_status;
    }
  }

  viduce::ldfvfi::InterpolateChunkRequest request;
  request.set_session_id(session_id_);
  request.set_chunk_index(chunk_index_);
  request.set_num_input_frames(static_cast<int32_t>(input_frames.size()));
  request.set_is_last_chunk(is_last_chunk);

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + options_.rpc_timeout);
  viduce::ldfvfi::InterpolateChunkResponse response;
  grpc::Status rpc_status =
      stub_->InterpolateChunk(&context, request, &response);
  if (!rpc_status.ok()) {
    return GrpcStatusToAbsl(rpc_status);
  }
  if (response.chunk_index() != chunk_index_) {
    return absl::InternalError(absl::StrFormat(
        "Daemon returned mismatched chunk_index: expected %u, got %u",
        chunk_index_, response.chunk_index()));
  }
  if (response.num_output_frames() <= 0) {
    return absl::InternalError(
        absl::StrFormat("Daemon returned non-positive num_output_frames: %d",
                        response.num_output_frames()));
  }

  const size_t num_output_frames =
      static_cast<size_t>(response.num_output_frames());
  const size_t max_output_frames = output_shm_->size() / bytes_per_frame;
  if (num_output_frames > max_output_frames) {
    return absl::InternalError(absl::StrFormat(
        "Daemon returned num_output_frames (%zu) exceeding output SHM capacity "
        "(%zu frames)",
        num_output_frames, max_output_frames));
  }

  spdlog::debug("InterpolateChunk({}) produced {} frames in {:.1f} ms",
                chunk_index_, num_output_frames, response.inference_time_ms());
  ++chunk_index_;

  std::vector<std::unique_ptr<Frame>> output_frames;
  output_frames.reserve(num_output_frames);
  for (size_t i = 0; i < num_output_frames; ++i) {
    absl::StatusOr<std::unique_ptr<Frame>> frame =
        packer_->UnpackFrame(i, *output_shm_, stream_index_, output_pix_fmt_);
    if (!frame.ok()) {
      return frame.status();
    }
    output_frames.push_back(*std::move(frame));
  }
  return output_frames;
}

}  // namespace viduce::engine::interpolate
