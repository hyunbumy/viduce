#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/statusor.h"
#include "engine/frame.h"
#include "engine/interpolate/interpolator.h"
#include "grpcpp/grpcpp.h"
#include "ldfvfi/v1/service.grpc.pb.h"

namespace viduce::engine::interpolate {

class ShmBuffer;
class ShmFramePacker;

// Client configuration for LdfVfiClient.
struct LdfVfiClientOptions {
  // Deadline for CreateSession and InterpolateChunk RPCs.
  std::chrono::milliseconds rpc_timeout = std::chrono::seconds(60);

  // Shorter deadline for DestroySession teardown RPCs (invoked on destruction
  // and Create() error cleanup) so an unresponsive daemon does not stall
  // shutdown.
  std::chrono::milliseconds close_timeout = std::chrono::seconds(5);

  // Optional override for the number of input frames buffered per
  // InterpolateChunk RPC. When unset, derived from the LDF-VFI 60-frame model
  // window (`max(1, 60 / temporal_scale_factor)`) and clamped to the daemon's
  // input SHM capacity.
  std::optional<size_t> chunk_size;
};

// gRPC + POSIX shared-memory client for an active LDF-VFI Python daemon
// session. Buffers incoming frames with 1-frame lookahead so every RPC uses
// the session's chunk size and the final non-empty chunk sent by Flush() is
// always tagged `is_last_chunk = true`. Not thread-safe.
class LdfVfiClient : public Interpolator {
 public:
  // Creates an initialized interpolation session bound to `channel` for frames
  // matching `config`. Validates arguments and builds the local frame packer
  // before making any RPC, then calls CreateSession and attaches to the
  // daemon's input/output shared memory segments. If attaching fails, destroys
  // the remote session before returning the error.
  static absl::StatusOr<std::unique_ptr<LdfVfiClient>> Create(
      std::shared_ptr<grpc::ChannelInterface> channel,
      const InterpolationConfig& config, LdfVfiClientOptions options = {});

  ~LdfVfiClient() override;

  LdfVfiClient(const LdfVfiClient&) = delete;
  LdfVfiClient& operator=(const LdfVfiClient&) = delete;
  LdfVfiClient(LdfVfiClient&&) = delete;
  LdfVfiClient& operator=(LdfVfiClient&&) = delete;

  absl::StatusOr<std::vector<std::unique_ptr<Frame>>> PushFrame(
      std::unique_ptr<Frame> frame) override;

  absl::StatusOr<std::vector<std::unique_ptr<Frame>>> Flush() override;

  size_t chunk_size() const { return chunk_size_; }

 private:
  LdfVfiClient(std::unique_ptr<viduce::ldfvfi::LdfVfiService::Stub> stub,
               InterpolationConfig config, LdfVfiClientOptions options,
               std::string session_id, size_t chunk_size,
               std::unique_ptr<ShmBuffer> input_shm,
               std::unique_ptr<ShmBuffer> output_shm,
               std::unique_ptr<ShmFramePacker> packer);

  absl::StatusOr<std::vector<std::unique_ptr<Frame>>> SendPendingChunk(
      size_t num_frames, bool is_last_chunk);

  std::unique_ptr<viduce::ldfvfi::LdfVfiService::Stub> stub_;
  const InterpolationConfig config_;
  const LdfVfiClientOptions options_;
  const std::string session_id_;
  const size_t chunk_size_;
  uint64_t chunk_index_ = 0;
  std::unique_ptr<ShmBuffer> input_shm_;
  std::unique_ptr<ShmBuffer> output_shm_;
  std::unique_ptr<ShmFramePacker> packer_;
  std::deque<std::unique_ptr<Frame>> pending_frames_;
  bool flushed_ = false;
};

}  // namespace viduce::engine::interpolate
