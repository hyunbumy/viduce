#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "absl/status/statusor.h"
#include "engine/frame.h"
#include "engine/interpolate/interpolator.h"
#include "engine/media_info.h"
#include "grpcpp/grpcpp.h"
#include "ldfvfi/v1/service.grpc.pb.h"

extern "C" {
#include <libavutil/pixfmt.h>
}  // extern "C"

namespace viduce::engine::interpolate {

class ShmBuffer;
class ShmFramePacker;

// RPC timeout configuration for LdfVfiClient.
struct LdfVfiClientOptions {
  // Deadline for CreateSession and InterpolateChunk RPCs.
  std::chrono::milliseconds rpc_timeout = std::chrono::seconds(60);

  // Shorter deadline for DestroySession teardown RPCs (invoked on destruction
  // and Create() error cleanup) so an unresponsive daemon does not stall
  // shutdown.
  std::chrono::milliseconds close_timeout = std::chrono::seconds(5);
};

// gRPC + POSIX shared-memory client for an active LDF-VFI Python daemon
// session. Not thread-safe.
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

  absl::StatusOr<std::vector<std::unique_ptr<Frame>>> InterpolateChunk(
      const std::vector<Frame*>& input_frames, bool is_last_chunk) override;

 private:
  LdfVfiClient(std::unique_ptr<viduce::ldfvfi::LdfVfiService::Stub> stub,
               LdfVfiClientOptions options, std::string session_id,
               StreamIndex stream_index, AVPixelFormat output_pix_fmt,
               std::unique_ptr<ShmBuffer> input_shm,
               std::unique_ptr<ShmBuffer> output_shm,
               std::unique_ptr<ShmFramePacker> packer);

  std::unique_ptr<viduce::ldfvfi::LdfVfiService::Stub> stub_;
  const LdfVfiClientOptions options_;
  const std::string session_id_;
  uint64_t chunk_index_ = 0;
  const StreamIndex stream_index_;
  const AVPixelFormat output_pix_fmt_;
  std::unique_ptr<ShmBuffer> input_shm_;
  std::unique_ptr<ShmBuffer> output_shm_;
  std::unique_ptr<ShmFramePacker> packer_;
};

}  // namespace viduce::engine::interpolate
