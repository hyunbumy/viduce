#include "engine/interpolate/chunk_buffer.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/frame.h"

extern "C" {
#include <libavutil/avutil.h>
}  // extern "C"

namespace viduce::engine::interpolate {

absl::StatusOr<std::unique_ptr<ChunkBuffer>> ChunkBuffer::Create(
    size_t chunk_size) {
  if (chunk_size == 0) {
    return absl::InvalidArgumentError("chunk_size must be positive");
  }
  return std::unique_ptr<ChunkBuffer>(new ChunkBuffer(chunk_size));
}

absl::StatusOr<std::optional<FrameChunk>> ChunkBuffer::Push(
    std::unique_ptr<Frame> frame) {
  if (flushed_) {
    return absl::FailedPreconditionError(
        "Cannot push frame after ChunkBuffer::Flush()");
  }
  if (frame == nullptr || frame->frame() == nullptr) {
    return absl::InvalidArgumentError("Input frame is null");
  }
  if (frame->media_type() != AVMEDIA_TYPE_VIDEO) {
    return absl::InvalidArgumentError("Input frame is not a video frame");
  }

  buffer_.push_back(std::move(frame));
  if (buffer_.size() <= chunk_size_) {
    return std::nullopt;
  }

  FrameChunk chunk;
  chunk.frames.reserve(chunk_size_);
  for (size_t i = 0; i < chunk_size_; ++i) {
    chunk.frames.push_back(std::move(buffer_.front()));
    buffer_.pop_front();
  }
  chunk.is_last_chunk = false;
  return chunk;
}

std::optional<FrameChunk> ChunkBuffer::Flush() {
  flushed_ = true;
  if (buffer_.empty()) {
    return std::nullopt;
  }

  FrameChunk chunk;
  chunk.frames.reserve(buffer_.size());
  while (!buffer_.empty()) {
    chunk.frames.push_back(std::move(buffer_.front()));
    buffer_.pop_front();
  }
  chunk.is_last_chunk = true;
  return chunk;
}

}  // namespace viduce::engine::interpolate
