#pragma once

#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <vector>

#include "absl/status/statusor.h"
#include "engine/frame.h"

namespace viduce::engine::interpolate {

// A contiguous batch of video frames ready for Interpolator::InterpolateChunk.
struct FrameChunk {
  std::vector<std::unique_ptr<Frame>> frames;
  bool is_last_chunk = false;
};

// Accumulates decoded video frames into bounded chunks with 1-frame lookahead.
//
// Holding 1 frame of lookahead ensures that every emitted chunk contains
// 1..chunk_size frames and that the final chunk returned by Flush() is always
// tagged with is_last_chunk == true, even when the total frame count is an
// exact multiple of chunk_size. Not thread-safe.
class ChunkBuffer {
 public:
  // Creates a buffer emitting chunks of up to `chunk_size` frames. Fails with
  // kInvalidArgument if `chunk_size` is 0.
  static absl::StatusOr<std::unique_ptr<ChunkBuffer>> Create(size_t chunk_size);

  ChunkBuffer(const ChunkBuffer&) = delete;
  ChunkBuffer& operator=(const ChunkBuffer&) = delete;
  ChunkBuffer(ChunkBuffer&&) = delete;
  ChunkBuffer& operator=(ChunkBuffer&&) = delete;

  // Appends a video frame. Returns a full non-last chunk once more than
  // `chunk_size` frames have been buffered, or std::nullopt otherwise.
  // Fails with kInvalidArgument if `frame` is null or not a video frame, or
  // kFailedPrecondition if Flush() has already been called.
  absl::StatusOr<std::optional<FrameChunk>> Push(std::unique_ptr<Frame> frame);

  // Marks end-of-stream and returns any remaining buffered frames as the final
  // chunk (`is_last_chunk = true`), or std::nullopt if no frames are buffered.
  // Idempotent if called multiple times.
  std::optional<FrameChunk> Flush();

  size_t chunk_size() const { return chunk_size_; }
  size_t buffered_frames() const { return buffer_.size(); }

 private:
  explicit ChunkBuffer(size_t chunk_size) : chunk_size_(chunk_size) {}

  const size_t chunk_size_;
  std::deque<std::unique_ptr<Frame>> buffer_;
  bool flushed_ = false;
};

}  // namespace viduce::engine::interpolate
