// End-to-end demo binary that decodes a video file, interpolates its primary
// video stream via LdfVfiClient against a running LDF-VFI daemon, and encodes
// the result to an output MP4.
//
// Build (from viduce-engine/):
//   cmake -B build && cmake --build build --target interpolate_demo -j
//
// Start the LDF-VFI daemon on the same host/container (must share /dev/shm):
//   # Mock model on CPU (no GPU or checkpoints required):
//   cd ldfvfi && uv run python -m ldfvfi.server.server --mock --port 50051
//
//   # Real model on GPU:
//   cd ldfvfi && uv run python -m ldfvfi.server.server \
//     --model-dir <path/to/weights> --port 50051
//
//   # Optional Unix domain socket listener:
//   cd ldfvfi && uv run python -m ldfvfi.server.server \
//     --mock --uds /tmp/ldfvfi.sock
//
// Examples (from viduce-engine/):
//   # Basic 4x interpolation with default endpoint (localhost:50051) and flags:
//   ./build/src/interpolate/interpolate_demo \
//     --input=test/data/test.mp4 \
//     --output=/tmp/interpolated.mp4
//
//   # Custom scale factor, denoising steps, chunk size, and RPC timeout:
//   ./build/src/interpolate/interpolate_demo \
//     --input=test/data/test.mp4 \
//     --output=/tmp/interpolated_2x.mp4 \
//     --temporal_scale_factor=2 \
//     --sampling_steps=8 \
//     --chunk_size=15 \
//     --rpc_timeout_sec=300
//
//   # Connect over a Unix domain socket:
//   ./build/src/interpolate/interpolate_demo \
//     --input=test/data/test.mp4 \
//     --output=/tmp/interpolated.mp4 \
//     --grpc_endpoint=unix:///tmp/ldfvfi.sock

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/frame.h"
#include "engine/frame_reader.h"
#include "engine/frame_writer.h"
#include "engine/interpolate/interpolator.h"
#include "engine/interpolate/ldf_vfi_client.h"
#include "engine/media_info.h"
#include "grpcpp/grpcpp.h"
#include "spdlog/spdlog.h"

extern "C" {
#include <libavutil/mathematics.h>
#include <libavutil/rational.h>
}  // extern "C"

ABSL_FLAG(std::string, input, "", "Path to input video file.");
ABSL_FLAG(std::string, output, "", "Path to output MP4 file.");
ABSL_FLAG(std::string, grpc_endpoint, "localhost:50051",
          "LDF-VFI daemon gRPC endpoint (e.g. localhost:50051 or "
          "unix:///tmp/ldfvfi.sock).");
ABSL_FLAG(int, temporal_scale_factor, 4,
          "Temporal frame-rate multiplication factor (e.g. 2, 4, 8).");
ABSL_FLAG(int, sampling_steps, 16, "Number of diffusion denoising steps.");
ABSL_FLAG(int, chunk_size, 0,
          "Optional override for input frames per RPC (0 = auto-derived by "
          "LdfVfiClient from the model window and SHM capacity).");
ABSL_FLAG(int, rpc_timeout_sec, 120,
          "Per-RPC deadline in seconds for CreateSession/InterpolateChunk.");

namespace {

using ::viduce::engine::Frame;
using ::viduce::engine::FrameReader;
using ::viduce::engine::FrameWriter;
using ::viduce::engine::MediaInfo;
using ::viduce::engine::StreamInfo;
using ::viduce::engine::VideoInfo;
using ::viduce::engine::interpolate::InterpolationConfig;
using ::viduce::engine::interpolate::LdfVfiClient;
using ::viduce::engine::interpolate::LdfVfiClientOptions;

const StreamInfo* FindPrimaryVideoStream(const MediaInfo& media_info) {
  for (const StreamInfo& stream : media_info.streams) {
    if (std::holds_alternative<VideoInfo>(stream.type_info)) {
      return &stream;
    }
  }
  return nullptr;
}

StreamInfo BuildOutputStreamInfo(const StreamInfo& in_stream,
                                 int temporal_scale_factor) {
  StreamInfo out_stream = in_stream;
  if (in_stream.time_base.num > 0 && in_stream.time_base.den > 0) {
    AVRational out_tb{};
    av_reduce(
        &out_tb.num, &out_tb.den, in_stream.time_base.num,
        static_cast<int64_t>(in_stream.time_base.den) * temporal_scale_factor,
        std::numeric_limits<int>::max());
    out_stream.time_base = out_tb;
    if (in_stream.duration > 0) {
      out_stream.duration =
          av_rescale_q(in_stream.duration, in_stream.time_base, out_tb);
    }
  }
  if (in_stream.num_frames > 0) {
    out_stream.num_frames = in_stream.num_frames * temporal_scale_factor;
  }
  return out_stream;
}

absl::Status RunDemo() {
  const std::string input_path = absl::GetFlag(FLAGS_input);
  const std::string output_path = absl::GetFlag(FLAGS_output);
  const std::string grpc_endpoint = absl::GetFlag(FLAGS_grpc_endpoint);
  const int temporal_sf = absl::GetFlag(FLAGS_temporal_scale_factor);
  const int sampling_steps = absl::GetFlag(FLAGS_sampling_steps);
  const int chunk_size = absl::GetFlag(FLAGS_chunk_size);
  const int rpc_timeout_sec = absl::GetFlag(FLAGS_rpc_timeout_sec);

  if (input_path.empty() || output_path.empty()) {
    return absl::InvalidArgumentError(
        "Both --input and --output flags are required");
  }
  if (grpc_endpoint.empty()) {
    return absl::InvalidArgumentError("--grpc_endpoint cannot be empty");
  }
  if (temporal_sf <= 0) {
    return absl::InvalidArgumentError(
        "--temporal_scale_factor must be positive");
  }
  if (sampling_steps <= 0) {
    return absl::InvalidArgumentError("--sampling_steps must be positive");
  }
  if (chunk_size < 0) {
    return absl::InvalidArgumentError("--chunk_size must be non-negative");
  }
  if (rpc_timeout_sec <= 0) {
    return absl::InvalidArgumentError("--rpc_timeout_sec must be positive");
  }

  absl::StatusOr<std::unique_ptr<FrameReader>> reader =
      FrameReader::Create(input_path);
  if (!reader.ok()) {
    return reader.status();
  }

  const StreamInfo* video_stream =
      FindPrimaryVideoStream((*reader)->media_info());
  if (video_stream == nullptr) {
    return absl::InvalidArgumentError("Input video contains no video stream");
  }
  const VideoInfo video_info = std::get<VideoInfo>(video_stream->type_info);

  const StreamInfo out_stream =
      BuildOutputStreamInfo(*video_stream, temporal_sf);
  absl::StatusOr<std::unique_ptr<FrameWriter>> writer =
      FrameWriter::Create({.streams = {out_stream}}, {.url = output_path});
  if (!writer.ok()) {
    return writer.status();
  }

  std::shared_ptr<grpc::Channel> channel =
      grpc::CreateChannel(grpc_endpoint, grpc::InsecureChannelCredentials());
  InterpolationConfig interp_config{
      .width = video_info.dim.width,
      .height = video_info.dim.height,
      .temporal_scale_factor = temporal_sf,
      .sampling_steps = sampling_steps,
      .stream_index = video_stream->stream_index,
      .output_pix_fmt = video_info.pix_fmt,
  };
  LdfVfiClientOptions client_options{
      .rpc_timeout = std::chrono::seconds(rpc_timeout_sec),
  };
  if (chunk_size > 0) {
    client_options.chunk_size = static_cast<size_t>(chunk_size);
  }
  absl::StatusOr<std::unique_ptr<LdfVfiClient>> client =
      LdfVfiClient::Create(channel, interp_config, client_options);
  if (!client.ok()) {
    return client.status();
  }

  spdlog::info(
      "Interpolating {} ({}x{}, scale={}x, steps={}, chunk_size={}) via {} -> "
      "{}",
      input_path, video_info.dim.width, video_info.dim.height, temporal_sf,
      sampling_steps, (*client)->chunk_size(), grpc_endpoint, output_path);

  int64_t input_frames = 0;
  int64_t output_frames = 0;
  std::optional<int64_t> last_pts;

  auto write_frames =
      [&](std::vector<std::unique_ptr<Frame>>& frames) -> absl::Status {
    for (std::unique_ptr<Frame>& out_frame : frames) {
      int64_t pts = (out_stream.duration > 0 && out_stream.num_frames > 0)
                        ? av_rescale(output_frames, out_stream.duration,
                                     out_stream.num_frames)
                        : output_frames;
      if (last_pts.has_value() && pts <= *last_pts) {
        pts = *last_pts + 1;
      }
      out_frame->frame()->pts = pts;
      last_pts = pts;
      if (absl::Status status = (*writer)->Write(std::move(out_frame));
          !status.ok()) {
        return status;
      }
      ++output_frames;
    }
    return absl::OkStatus();
  };

  while (true) {
    absl::StatusOr<std::unique_ptr<Frame>> frame = (*reader)->ReadNextFrame();
    if (!frame.ok()) {
      return frame.status();
    }
    if (*frame == nullptr) {
      break;
    }
    if ((*frame)->stream_index() != video_stream->stream_index) {
      continue;
    }
    ++input_frames;

    absl::StatusOr<std::vector<std::unique_ptr<Frame>>> emitted =
        (*client)->PushFrame(std::move(*frame));
    if (!emitted.ok()) {
      return emitted.status();
    }
    if (absl::Status status = write_frames(*emitted); !status.ok()) {
      return status;
    }
  }

  absl::StatusOr<std::vector<std::unique_ptr<Frame>>> remaining =
      (*client)->Flush();
  if (!remaining.ok()) {
    return remaining.status();
  }
  if (absl::Status status = write_frames(*remaining); !status.ok()) {
    return status;
  }

  if (absl::Status status = (*writer)->Flush(); !status.ok()) {
    return status;
  }

  spdlog::info("Done: read {} input frames, wrote {} output frames to {}",
               input_frames, output_frames, output_path);
  return absl::OkStatus();
}

}  // namespace

int main(int argc, char** argv) {
  absl::ParseCommandLine(argc, argv);
  if (absl::Status status = RunDemo(); !status.ok()) {
    spdlog::error("interpolate_demo failed: {}", status.ToString());
    return 1;
  }
  return 0;
}
