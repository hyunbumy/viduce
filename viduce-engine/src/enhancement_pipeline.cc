#include "engine/enhancement_pipeline.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"
#include "engine/frame.h"
#include "engine/frame_reader.h"
#include "engine/frame_writer.h"
#include "engine/interpolate/chunk_buffer.h"
#include "engine/interpolate/interpolator.h"
#include "engine/media_info.h"
#include "engine/upscale/model.h"
#include "engine/upscale/upscaler.h"

extern "C" {
#include <libavutil/mathematics.h>
#include <libavutil/rational.h>
}  // extern "C"

namespace viduce::engine {
namespace {

using ::viduce::engine::interpolate::ChunkBuffer;
using ::viduce::engine::interpolate::FrameChunk;
using ::viduce::engine::interpolate::InterpolationConfig;
using ::viduce::engine::interpolate::Interpolator;
using ::viduce::engine::upscale::Model;
using ::viduce::engine::upscale::Upscaler;

absl::Status ValidateConfig(const EnhancementPipelineConfig& config,
                            const InterpolatorFactory& interpolator_factory,
                            Model* upscaler_model) {
  if (config.input_path.empty()) {
    return absl::InvalidArgumentError("input_path cannot be empty");
  }
  if (config.output_path.empty()) {
    return absl::InvalidArgumentError("output_path cannot be empty");
  }
  if (config.temporal_scale_factor <= 0) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Invalid temporal_scale_factor: %d", config.temporal_scale_factor));
  }
  if (config.temporal_scale_factor > 1) {
    if (!interpolator_factory) {
      return absl::InvalidArgumentError(
          "interpolator_factory is required when temporal_scale_factor > 1");
    }
    if (config.sampling_steps <= 0) {
      return absl::InvalidArgumentError(
          absl::StrFormat("Invalid sampling_steps: %d", config.sampling_steps));
    }
    if (config.chunk_size == 0) {
      return absl::InvalidArgumentError("chunk_size must be positive");
    }
  }
  if (upscaler_model != nullptr && upscaler_model->getInfo().scale <= 0) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Invalid upscaler scale: %d", upscaler_model->getInfo().scale));
  }
  return absl::OkStatus();
}

const StreamInfo* FindPrimaryVideoStream(const MediaInfo& media_info) {
  for (const StreamInfo& stream : media_info.streams) {
    if (std::holds_alternative<VideoInfo>(stream.type_info)) {
      return &stream;
    }
  }
  return nullptr;
}

StreamInfo BuildOutputStreamInfo(const StreamInfo& in_stream,
                                 int upscale_factor,
                                 int temporal_scale_factor) {
  StreamInfo out_stream = in_stream;
  VideoInfo out_video = std::get<VideoInfo>(in_stream.type_info);
  out_video.dim.width *= upscale_factor;
  out_video.dim.height *= upscale_factor;
  out_stream.type_info = out_video;

  if (temporal_scale_factor > 1) {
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
  }
  return out_stream;
}

}  // namespace

absl::Status EnhancementPipeline::Run(const EnhancementPipelineConfig& config,
                                      InterpolatorFactory interpolator_factory,
                                      Model* upscaler_model) {
  if (absl::Status status =
          ValidateConfig(config, interpolator_factory, upscaler_model);
      !status.ok()) {
    return status;
  }

  absl::StatusOr<std::unique_ptr<FrameReader>> frame_reader =
      FrameReader::Create(config.input_path);
  if (!frame_reader.ok()) {
    return frame_reader.status();
  }

  const StreamInfo* video_stream =
      FindPrimaryVideoStream((*frame_reader)->media_info());
  if (video_stream == nullptr) {
    return absl::InvalidArgumentError("Input media contains no video stream");
  }

  const VideoInfo in_video = std::get<VideoInfo>(video_stream->type_info);
  const bool enable_vfi = config.temporal_scale_factor > 1;
  const int upscale_factor =
      upscaler_model != nullptr ? upscaler_model->getInfo().scale : 1;

  const StreamInfo out_stream = BuildOutputStreamInfo(
      *video_stream, upscale_factor, config.temporal_scale_factor);
  absl::StatusOr<std::unique_ptr<FrameWriter>> frame_writer =
      FrameWriter::Create({.streams = {out_stream}},
                          {.url = config.output_path});
  if (!frame_writer.ok()) {
    return frame_writer.status();
  }

  std::unique_ptr<ChunkBuffer> chunk_buffer;
  std::unique_ptr<Interpolator> interpolator;
  if (enable_vfi) {
    absl::StatusOr<std::unique_ptr<ChunkBuffer>> buf =
        ChunkBuffer::Create(config.chunk_size);
    if (!buf.ok()) {
      return buf.status();
    }
    chunk_buffer = std::move(*buf);

    InterpolationConfig interp_config{
        .width = in_video.dim.width,
        .height = in_video.dim.height,
        .temporal_scale_factor = config.temporal_scale_factor,
        .sampling_steps = config.sampling_steps,
        .stream_index = video_stream->stream_index,
        .output_pix_fmt = in_video.pix_fmt,
    };
    absl::StatusOr<std::unique_ptr<Interpolator>> interp =
        interpolator_factory(interp_config);
    if (!interp.ok()) {
      return interp.status();
    }
    interpolator = std::move(*interp);
  }

  std::unique_ptr<Upscaler> upscaler;
  if (upscaler_model != nullptr) {
    upscaler = std::make_unique<Upscaler>(upscaler_model);
  }

  int64_t output_frame_index = 0;
  std::optional<int64_t> last_pts;
  auto emit_frame = [&](std::unique_ptr<Frame> frame) -> absl::Status {
    if (enable_vfi) {
      int64_t pts = (out_stream.duration > 0 && out_stream.num_frames > 0)
                        ? av_rescale(output_frame_index, out_stream.duration,
                                     out_stream.num_frames)
                        : output_frame_index;
      if (last_pts.has_value() && pts <= *last_pts) {
        pts = *last_pts + 1;
      }
      frame->frame()->pts = pts;
      last_pts = pts;
      ++output_frame_index;
    }

    if (upscaler != nullptr) {
      absl::StatusOr<std::unique_ptr<Frame>> upscaled =
          upscaler->Upscale(frame.get());
      if (!upscaled.ok()) {
        return upscaled.status();
      }
      frame = std::move(*upscaled);
    }

    return (*frame_writer)->Write(std::move(frame));
  };

  auto process_chunk = [&](const FrameChunk& chunk) -> absl::Status {
    std::vector<Frame*> raw_ptrs;
    raw_ptrs.reserve(chunk.frames.size());
    for (const std::unique_ptr<Frame>& f : chunk.frames) {
      raw_ptrs.push_back(f.get());
    }

    absl::StatusOr<std::vector<std::unique_ptr<Frame>>> interpolated =
        interpolator->InterpolateChunk(raw_ptrs, chunk.is_last_chunk);
    if (!interpolated.ok()) {
      return interpolated.status();
    }
    for (std::unique_ptr<Frame>& out_frame : *interpolated) {
      if (absl::Status status = emit_frame(std::move(out_frame));
          !status.ok()) {
        return status;
      }
    }
    return absl::OkStatus();
  };

  while (true) {
    absl::StatusOr<std::unique_ptr<Frame>> frame =
        (*frame_reader)->ReadNextFrame();
    if (!frame.ok()) {
      return frame.status();
    }
    if (*frame == nullptr) {
      break;
    }
    if ((*frame)->stream_index() != video_stream->stream_index) {
      continue;
    }

    if (enable_vfi) {
      absl::StatusOr<std::optional<FrameChunk>> chunk =
          chunk_buffer->Push(std::move(*frame));
      if (!chunk.ok()) {
        return chunk.status();
      }
      if (chunk->has_value()) {
        if (absl::Status status = process_chunk(**chunk); !status.ok()) {
          return status;
        }
      }
    } else {
      if (absl::Status status = emit_frame(std::move(*frame)); !status.ok()) {
        return status;
      }
    }
  }

  if (enable_vfi) {
    if (std::optional<FrameChunk> last_chunk = chunk_buffer->Flush();
        last_chunk.has_value()) {
      if (absl::Status status = process_chunk(*last_chunk); !status.ok()) {
        return status;
      }
    }
  }

  return (*frame_writer)->Flush();
}

}  // namespace viduce::engine
