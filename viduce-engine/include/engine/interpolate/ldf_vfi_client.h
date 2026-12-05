#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "engine/frame.h"
#include "engine/interpolate/interpolator.h"
#include "engine/interpolate/shm_buffer.h"
#include "engine/interpolate/shm_frame_packer.h"
#include "engine/media_info.h"
#include "grpcpp/grpcpp.h"
#include "ldfvfi/v1/service.grpc.pb.h"

extern "C" {
#include <libavutil/pixfmt.h>
}  // extern "C"

namespace viduce::engine::interpolate {

// RPC timeout configuration for LdfVfiClient.
struct LdfVfiClientOptions {
  // Deadline for CreateSession and InterpolateChunk RPCs.
  std::chrono::milliseconds rpc_timeout = std::chrono::seconds(60);

  // Shorter deadline for DestroySession teardown RPCs (also invoked from the
  // destructor) so an unresponsive daemon does not stall shutdown.
  std::chrono::milliseconds close_timeout = std::chrono::seconds(5);
};

// gRPC + POSIX shared-memory client for the LDF-VFI Python daemon.
// Not thread-safe.
class LdfVfiClient : public Interpolator {
 public:
  // Creates a client bound to `channel`. Fails with kInvalidArgument if
  // `channel` is null or any configured timeout is non-positive.
  static absl::StatusOr<std::unique_ptr<LdfVfiClient>> Create(
      std::shared_ptr<grpc::ChannelInterface> channel,
      LdfVfiClientOptions options = {});

  ~LdfVfiClient() override;

  LdfVfiClient(const LdfVfiClient&) = delete;
  LdfVfiClient& operator=(const LdfVfiClient&) = delete;
  LdfVfiClient(LdfVfiClient&&) = delete;
  LdfVfiClient& operator=(LdfVfiClient&&) = delete;

  absl::Status Init(const InterpolationConfig& config) override;

  absl::StatusOr<std::vector<std::unique_ptr<Frame>>> InterpolateChunk(
      const std::vector<Frame*>& input_frames, bool is_last_chunk) override;

  absl::Status Close() override;

 private:
  LdfVfiClient(std::shared_ptr<grpc::ChannelInterface> channel,
               LdfVfiClientOptions options);

  absl::Status DestroyRemoteSession(std::string_view session_id);

  std::unique_ptr<viduce::ldfvfi::LdfVfiService::Stub> stub_;
  LdfVfiClientOptions options_;
  std::string session_id_;
  uint64_t chunk_index_ = 0;
  StreamIndex stream_index_ = StreamIndex{0};
  AVPixelFormat output_pix_fmt_ = AV_PIX_FMT_RGB24;
  std::unique_ptr<ShmBuffer> input_shm_;
  std::unique_ptr<ShmBuffer> output_shm_;
  std::unique_ptr<ShmFramePacker> packer_;
};

}  // namespace viduce::engine::interpolate
