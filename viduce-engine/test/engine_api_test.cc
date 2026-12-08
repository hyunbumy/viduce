#include "engine/engine_api.h"

#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "engine/frame.h"
#include "engine/frame_reader.h"
#include "engine/interpolate/shm_buffer.h"
#include "grpcpp/grpcpp.h"
#include "gtest/gtest.h"
#include "interpolate/scoped_test_shm.h"
#include "ldfvfi/v1/service.grpc.pb.h"
#include "ldfvfi/v1/service.pb.h"

// libx265 retains internal allocations past avcodec_free_context; suppress so
// ASan/LSan exits cleanly.
extern "C" const char* __lsan_default_suppressions() {
  return "leak:libx265\nleak:x265_malloc\n";
}

namespace viduce::engine {
namespace {

using ::viduce::engine::interpolate::ShmBuffer;
using ::viduce::engine::interpolate::testing::ScopedTestShm;

constexpr int kRgbChannels = 3;

// Minimal in-process gRPC LdfVfiService echoing each input frame
// `temporal_sf_` times through POSIX shared memory.
class FakeVfiDaemon final : public viduce::ldfvfi::LdfVfiService::Service {
 public:
  grpc::Status CreateSession(
      grpc::ServerContext* context,
      const viduce::ldfvfi::CreateSessionRequest* request,
      viduce::ldfvfi::CreateSessionResponse* response) override {
    session_id_ = absl::StrFormat("e2e_%d_%d", ::getpid(), ++session_counter_);
    frame_bytes_ = static_cast<size_t>(request->media_metadata().width()) *
                   static_cast<size_t>(request->media_metadata().height()) *
                   kRgbChannels;
    temporal_sf_ =
        static_cast<size_t>(request->params().temporal_scale_factor());

    const std::string in_name = absl::StrCat("/viduce_", session_id_, "_in");
    const std::string out_name = absl::StrCat("/viduce_", session_id_, "_out");
    const size_t in_bytes = frame_bytes_ * 30;
    const size_t out_bytes = frame_bytes_ * 30 * temporal_sf_;

    in_seg_ = std::make_unique<ScopedTestShm>(in_name, in_bytes);
    out_seg_ = std::make_unique<ScopedTestShm>(out_name, out_bytes);
    auto in_shm =
        ShmBuffer::Open(in_name, in_bytes, ShmBuffer::AccessMode::kReadWrite);
    auto out_shm =
        ShmBuffer::Open(out_name, out_bytes, ShmBuffer::AccessMode::kReadWrite);
    if (!in_shm.ok() || !out_shm.ok()) {
      return grpc::Status(grpc::StatusCode::INTERNAL, "Failed to open SHM");
    }
    in_shm_ = std::move(*in_shm);
    out_shm_ = std::move(*out_shm);

    response->set_session_id(session_id_);
    return grpc::Status::OK;
  }

  grpc::Status InterpolateChunk(
      grpc::ServerContext* context,
      const viduce::ldfvfi::InterpolateChunkRequest* request,
      viduce::ldfvfi::InterpolateChunkResponse* response) override {
    const size_t num_in = static_cast<size_t>(request->num_input_frames());
    std::vector<uint8_t> buf(frame_bytes_);
    for (size_t i = 0; i < num_in; ++i) {
      if (!in_shm_->ReadFrame(i, buf.data(), frame_bytes_).ok()) {
        return grpc::Status(grpc::StatusCode::INTERNAL, "SHM read failed");
      }
      for (size_t r = 0; r < temporal_sf_; ++r) {
        if (!out_shm_
                 ->WriteFrame(i * temporal_sf_ + r, buf.data(), frame_bytes_)
                 .ok()) {
          return grpc::Status(grpc::StatusCode::INTERNAL, "SHM write failed");
        }
      }
    }
    response->set_chunk_index(request->chunk_index());
    response->set_num_output_frames(
        static_cast<int32_t>(num_in * temporal_sf_));
    response->set_inference_time_ms(1.0);
    return grpc::Status::OK;
  }

  grpc::Status DestroySession(
      grpc::ServerContext* context,
      const viduce::ldfvfi::DestroySessionRequest* request,
      viduce::ldfvfi::DestroySessionResponse* response) override {
    ++destroy_count_;
    in_shm_.reset();
    out_shm_.reset();
    in_seg_.reset();
    out_seg_.reset();
    return grpc::Status::OK;
  }

  int destroy_count_ = 0;

 private:
  int session_counter_ = 0;
  std::string session_id_;
  size_t frame_bytes_ = 0;
  size_t temporal_sf_ = 1;
  std::unique_ptr<ScopedTestShm> in_seg_;
  std::unique_ptr<ScopedTestShm> out_seg_;
  std::unique_ptr<ShmBuffer> in_shm_;
  std::unique_ptr<ShmBuffer> out_shm_;
};

TEST(EngineApiTest, EnhanceVideoWithVfiRejectsInvalidArguments) {
  EXPECT_EQ(EnhanceVideoWithVfi(nullptr, "/tmp/out.mp4", 2, 8, 0, "unix:///x"),
            static_cast<int>(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(
      EnhanceVideoWithVfi("data/3frames_240x240.mp4", nullptr, 2, 8, 0, "x"),
      static_cast<int>(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(EnhanceVideoWithVfi("data/3frames_240x240.mp4", "/tmp/out.mp4", 2,
                                8, 0, nullptr),
            static_cast<int>(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(EnhanceVideoWithVfi("data/3frames_240x240.mp4", "/tmp/out.mp4", 2,
                                8, 0, ""),
            static_cast<int>(absl::StatusCode::kInvalidArgument));
}

TEST(EngineApiTest, EnhanceVideoWithVfiEndToEndOverUds) {
  const std::filesystem::path temp_dir(::testing::TempDir());
  const std::filesystem::path sock_path =
      temp_dir / absl::StrFormat("vfi_e2e_%d.sock", ::getpid());
  std::filesystem::remove(sock_path);
  const std::string endpoint = absl::StrCat("unix://", sock_path.string());
  const std::string output_path = (temp_dir / "vfi_e2e_out.mp4").string();

  FakeVfiDaemon daemon;
  grpc::ServerBuilder builder;
  builder.AddListeningPort(endpoint, grpc::InsecureServerCredentials());
  builder.RegisterService(&daemon);
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);

  int rc = EnhanceVideoWithVfi("data/3frames_240x240.mp4", output_path.c_str(),
                               /*temporal_scale_factor=*/2,
                               /*sampling_steps=*/8,
                               /*enable_upscale=*/0, endpoint.c_str());

  server->Shutdown();
  server->Wait();
  std::filesystem::remove(sock_path);

  ASSERT_EQ(rc, 0);
  EXPECT_EQ(daemon.destroy_count_, 1);

  auto reader = FrameReader::Create(output_path);
  ABSL_ASSERT_OK(reader);
  int count = 0;
  int64_t prev_pts = -1;
  while (true) {
    auto frame = (*reader)->ReadNextFrame();
    ABSL_ASSERT_OK(frame);
    if (*frame == nullptr) {
      break;
    }
    EXPECT_EQ((*frame)->frame()->width, 240);
    EXPECT_EQ((*frame)->frame()->height, 240);
    if (count > 0) {
      EXPECT_GT((*frame)->frame()->pts, prev_pts);
    }
    prev_pts = (*frame)->frame()->pts;
    ++count;
  }
  EXPECT_EQ(count, 6);
}

}  // namespace
}  // namespace viduce::engine
