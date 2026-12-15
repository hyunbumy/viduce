#include "engine/interpolate/ldf_vfi_client.h"

#include <unistd.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "engine/frame.h"
#include "engine/interpolate/interpolator.h"
#include "engine/interpolate/shm_buffer.h"
#include "engine/media_info.h"
#include "gmock/gmock.h"
#include "grpcpp/grpcpp.h"
#include "gtest/gtest.h"
#include "ldfvfi/v1/service.grpc.pb.h"
#include "ldfvfi/v1/service.pb.h"
#include "scoped_test_shm.h"

extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}  // extern "C"

namespace viduce::engine::interpolate {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::HasSubstr;
using ::viduce::engine::interpolate::testing::ScopedTestShm;

constexpr int kRgbChannels = 3;

class FakeLdfVfiService final : public viduce::ldfvfi::LdfVfiService::Service {
 public:
  grpc::Status CreateSession(
      grpc::ServerContext* context,
      const viduce::ldfvfi::CreateSessionRequest* request,
      viduce::ldfvfi::CreateSessionResponse* response) override {
    ++create_count_;
    if (fail_create_) {
      return grpc::Status(grpc::StatusCode::INTERNAL, "Mock create failure");
    }
    last_create_req_ = *request;
    if (override_session_id_.has_value()) {
      response->set_session_id(*override_session_id_);
      return grpc::Status::OK;
    }

    session_id_ = absl::StrFormat("test_%d_%d", ::getpid(), ++session_counter_);

    const size_t frame_bytes =
        static_cast<size_t>(request->media_metadata().width()) *
        static_cast<size_t>(request->media_metadata().height()) * kRgbChannels;
    const size_t temporal_sf =
        request->params().temporal_scale_factor() > 0
            ? static_cast<size_t>(request->params().temporal_scale_factor())
            : 4;

    in_shm_.reset();
    out_shm_.reset();
    in_shm_segment_.reset();
    out_shm_segment_.reset();

    if (!skip_input_shm_) {
      const std::string in_name = absl::StrCat("/viduce_", session_id_, "_in");
      const size_t in_bytes =
          undersize_input_shm_ ? (frame_bytes - 1) : (frame_bytes * 10);
      in_shm_segment_ = std::make_unique<ScopedTestShm>(in_name, in_bytes);
      auto in_shm =
          ShmBuffer::Open(in_name, in_bytes, ShmBuffer::AccessMode::kReadWrite);
      if (!in_shm.ok()) {
        return grpc::Status(grpc::StatusCode::INTERNAL,
                            std::string(in_shm.status().message()));
      }
      in_shm_ = std::move(*in_shm);
    }

    if (!skip_output_shm_) {
      const std::string out_name =
          absl::StrCat("/viduce_", session_id_, "_out");
      const size_t out_bytes = undersize_output_shm_
                                   ? (frame_bytes - 1)
                                   : (frame_bytes * 10 * temporal_sf);
      out_shm_segment_ = std::make_unique<ScopedTestShm>(out_name, out_bytes);
      auto out_shm = ShmBuffer::Open(out_name, out_bytes,
                                     ShmBuffer::AccessMode::kReadWrite);
      if (!out_shm.ok()) {
        return grpc::Status(grpc::StatusCode::INTERNAL,
                            std::string(out_shm.status().message()));
      }
      out_shm_ = std::move(*out_shm);
    }

    frame_bytes_ = frame_bytes;
    temporal_sf_ = temporal_sf;
    response->set_session_id(session_id_);
    return grpc::Status::OK;
  }

  grpc::Status InterpolateChunk(
      grpc::ServerContext* context,
      const viduce::ldfvfi::InterpolateChunkRequest* request,
      viduce::ldfvfi::InterpolateChunkResponse* response) override {
    ++interpolate_count_;
    if (request->session_id() != session_id_) {
      return grpc::Status(grpc::StatusCode::NOT_FOUND, "Unknown session_id");
    }
    if (fail_interpolate_) {
      return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED, "Mock OOM");
    }

    last_chunk_req_ = *request;
    const size_t num_in = static_cast<size_t>(request->num_input_frames());
    const size_t num_out = num_in * temporal_sf_;

    // Repeat each input frame `temporal_sf_` times into the output SHM.
    std::vector<uint8_t> frame_buf(frame_bytes_);
    for (size_t i = 0; i < num_in; ++i) {
      absl::Status read_status =
          in_shm_->ReadFrame(i, frame_buf.data(), frame_bytes_);
      if (!read_status.ok()) {
        return grpc::Status(grpc::StatusCode::INTERNAL,
                            std::string(read_status.message()));
      }
      for (size_t r = 0; r < temporal_sf_; ++r) {
        absl::Status write_status = out_shm_->WriteFrame(
            i * temporal_sf_ + r, frame_buf.data(), frame_bytes_);
        if (!write_status.ok()) {
          return grpc::Status(grpc::StatusCode::INTERNAL,
                              std::string(write_status.message()));
        }
      }
    }

    response->set_chunk_index(
        override_chunk_index_.value_or(request->chunk_index()));
    response->set_num_output_frames(
        override_num_output_frames_.value_or(static_cast<int32_t>(num_out)));
    response->set_inference_time_ms(12.5);
    return grpc::Status::OK;
  }

  grpc::Status DestroySession(
      grpc::ServerContext* context,
      const viduce::ldfvfi::DestroySessionRequest* request,
      viduce::ldfvfi::DestroySessionResponse* response) override {
    if (request->session_id() != session_id_) {
      return grpc::Status(grpc::StatusCode::NOT_FOUND, "Unknown session_id");
    }
    ++destroy_count_;
    in_shm_.reset();
    out_shm_.reset();
    in_shm_segment_.reset();
    out_shm_segment_.reset();
    session_id_.clear();
    if (fail_destroy_) {
      return grpc::Status(grpc::StatusCode::INTERNAL, "Mock destroy failure");
    }
    return grpc::Status::OK;
  }

  bool fail_create_ = false;
  bool fail_interpolate_ = false;
  bool fail_destroy_ = false;
  bool skip_input_shm_ = false;
  bool undersize_input_shm_ = false;
  bool skip_output_shm_ = false;
  bool undersize_output_shm_ = false;
  std::optional<std::string> override_session_id_;
  std::optional<uint64_t> override_chunk_index_;
  std::optional<int32_t> override_num_output_frames_;
  int create_count_ = 0;
  int interpolate_count_ = 0;
  int destroy_count_ = 0;
  viduce::ldfvfi::CreateSessionRequest last_create_req_;
  viduce::ldfvfi::InterpolateChunkRequest last_chunk_req_;

 private:
  int session_counter_ = 0;
  std::string session_id_;
  size_t frame_bytes_ = 0;
  size_t temporal_sf_ = 4;
  std::unique_ptr<ScopedTestShm> in_shm_segment_;
  std::unique_ptr<ScopedTestShm> out_shm_segment_;
  std::unique_ptr<ShmBuffer> in_shm_;
  std::unique_ptr<ShmBuffer> out_shm_;
};

absl::StatusOr<std::unique_ptr<Frame>> MakeSolidRgbFrame(int width, int height,
                                                         uint8_t value) {
  absl::StatusOr<std::unique_ptr<Frame>> frame =
      Frame::Create(StreamIndex{0}, AVMEDIA_TYPE_VIDEO);
  if (!frame.ok()) {
    return frame.status();
  }
  AVFrame* av_frame = (*frame)->frame();
  av_frame->width = width;
  av_frame->height = height;
  av_frame->format = AV_PIX_FMT_RGB24;
  if (av_frame_get_buffer(av_frame, /*align=*/0) < 0) {
    return absl::InternalError("Failed to allocate AVFrame buffer");
  }
  for (int y = 0; y < height; ++y) {
    std::memset(av_frame->data[0] + y * av_frame->linesize[0], value,
                width * kRgbChannels);
  }
  return frame;
}

class LdfVfiClientTest : public ::testing::Test {
 protected:
  void SetUp() override {
    grpc::ServerBuilder builder;
    builder.RegisterService(&service_);
    server_ = builder.BuildAndStart();
    ASSERT_NE(server_, nullptr);
    channel_ = server_->InProcessChannel(grpc::ChannelArguments());
  }

  void TearDown() override {
    if (server_ != nullptr) {
      server_->Shutdown();
      server_->Wait();
    }
  }

  FakeLdfVfiService service_;
  std::unique_ptr<grpc::Server> server_;
  std::shared_ptr<grpc::Channel> channel_;
};

TEST_F(LdfVfiClientTest, CreateRejectsInvalidArgumentsWithoutRpc) {
  const InterpolationConfig valid_config{.width = 8, .height = 6};
  EXPECT_THAT(LdfVfiClient::Create(nullptr, valid_config),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(LdfVfiClient::Create(channel_, valid_config,
                                   {.rpc_timeout = std::chrono::seconds(0)}),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(
      LdfVfiClient::Create(channel_, valid_config,
                           {.close_timeout = std::chrono::milliseconds(-1)}),
      StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(LdfVfiClient::Create(channel_, valid_config, {.chunk_size = 0}),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(LdfVfiClient::Create(channel_, {.width = 0, .height = 8}),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(
      LdfVfiClient::Create(
          channel_, {.width = 8, .height = 6, .temporal_scale_factor = 0}),
      StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(LdfVfiClient::Create(
                  channel_, {.width = 8, .height = 6, .sampling_steps = 0}),
              StatusIs(absl::StatusCode::kInvalidArgument));
  for (AVPixelFormat fmt : {AV_PIX_FMT_NONE, AV_PIX_FMT_NB, AV_PIX_FMT_CUDA}) {
    EXPECT_THAT(LdfVfiClient::Create(
                    channel_, {.width = 8, .height = 6, .output_pix_fmt = fmt}),
                StatusIs(absl::StatusCode::kInvalidArgument));
  }
  EXPECT_EQ(service_.create_count_, 0);
}

TEST_F(LdfVfiClientTest, AutoDerivesChunkSizeFromModelWindowAndShmCapacity) {
  // FakeLdfVfiService allocates 10 input SHM slots.
  // temporal_scale_factor=4 -> min(60 / 4, 10) = 10.
  auto clamped = LdfVfiClient::Create(
      channel_, {.width = 8, .height = 6, .temporal_scale_factor = 4});
  ABSL_ASSERT_OK(clamped);
  EXPECT_EQ((*clamped)->chunk_size(), 10);
  clamped->reset();

  // temporal_scale_factor=12 -> min(60 / 12, 10) = 5.
  auto from_window = LdfVfiClient::Create(
      channel_, {.width = 8, .height = 6, .temporal_scale_factor = 12});
  ABSL_ASSERT_OK(from_window);
  EXPECT_EQ((*from_window)->chunk_size(), 5);
}

TEST_F(LdfVfiClientTest, FullLifecycleMultiChunkPushFlushAndDestroy) {
  InterpolationConfig config{
      .width = 8,
      .height = 6,
      .temporal_scale_factor = 2,
      .sampling_steps = 10,
      .stream_index = StreamIndex{1},
      .output_pix_fmt = AV_PIX_FMT_RGB24,
  };
  auto client = LdfVfiClient::Create(channel_, config, {.chunk_size = 2});
  ABSL_ASSERT_OK(client);
  EXPECT_EQ((*client)->chunk_size(), 2);
  EXPECT_EQ(service_.last_create_req_.media_metadata().width(), 8);
  EXPECT_EQ(service_.last_create_req_.media_metadata().height(), 6);
  EXPECT_EQ(service_.last_create_req_.media_metadata().channels(), 3);
  EXPECT_EQ(service_.last_create_req_.media_metadata().pixel_format(),
            viduce::ldfvfi::PIXEL_FORMAT_RGB24);
  EXPECT_EQ(service_.last_create_req_.params().temporal_scale_factor(), 2);
  EXPECT_EQ(service_.last_create_req_.params().sampling_steps(), 10);

  auto f0 = MakeSolidRgbFrame(8, 6, 50);
  auto f1 = MakeSolidRgbFrame(8, 6, 150);
  auto f2 = MakeSolidRgbFrame(8, 6, 200);
  ABSL_ASSERT_OK(f0);
  ABSL_ASSERT_OK(f1);
  ABSL_ASSERT_OK(f2);

  // First two frames buffer (1-frame lookahead prevents eager non-last RPC).
  auto push0 = (*client)->PushFrame(std::move(*f0));
  ABSL_ASSERT_OK(push0);
  EXPECT_TRUE(push0->empty());
  auto push1 = (*client)->PushFrame(std::move(*f1));
  ABSL_ASSERT_OK(push1);
  EXPECT_TRUE(push1->empty());
  EXPECT_EQ(service_.interpolate_count_, 0);

  // Third frame triggers Chunk 0 (frames 0..1, non-last).
  auto chunk0 = (*client)->PushFrame(std::move(*f2));
  ABSL_ASSERT_OK(chunk0);
  ASSERT_EQ(chunk0->size(), 4);
  EXPECT_EQ(service_.last_chunk_req_.chunk_index(), 0);
  EXPECT_EQ(service_.last_chunk_req_.num_input_frames(), 2);
  EXPECT_FALSE(service_.last_chunk_req_.is_last_chunk());
  for (const auto& frame : *chunk0) {
    EXPECT_EQ(frame->stream_index(), StreamIndex{1});
    EXPECT_EQ(frame->frame()->format, AV_PIX_FMT_RGB24);
    EXPECT_EQ(frame->frame()->pts, AV_NOPTS_VALUE);
  }
  EXPECT_EQ((*chunk0)[0]->frame()->data[0][0], 50);
  EXPECT_EQ((*chunk0)[1]->frame()->data[0][0], 50);
  EXPECT_EQ((*chunk0)[2]->frame()->data[0][0], 150);
  EXPECT_EQ((*chunk0)[3]->frame()->data[0][0], 150);

  // Flush triggers Chunk 1 (frame 2, last) with monotonically increasing index.
  auto chunk1 = (*client)->Flush();
  ABSL_ASSERT_OK(chunk1);
  ASSERT_EQ(chunk1->size(), 2);
  EXPECT_EQ(service_.last_chunk_req_.chunk_index(), 1);
  EXPECT_EQ(service_.last_chunk_req_.num_input_frames(), 1);
  EXPECT_TRUE(service_.last_chunk_req_.is_last_chunk());
  EXPECT_EQ((*chunk1)[0]->frame()->data[0][0], 200);
  EXPECT_EQ((*chunk1)[1]->frame()->data[0][0], 200);

  // Flush is idempotent, and PushFrame after Flush is rejected.
  auto second_flush = (*client)->Flush();
  ABSL_ASSERT_OK(second_flush);
  EXPECT_TRUE(second_flush->empty());
  EXPECT_EQ(service_.interpolate_count_, 2);

  auto extra = MakeSolidRgbFrame(8, 6, 10);
  ABSL_ASSERT_OK(extra);
  EXPECT_THAT((*client)->PushFrame(std::move(*extra)),
              StatusIs(absl::StatusCode::kFailedPrecondition));

  EXPECT_EQ(service_.destroy_count_, 0);
  client->reset();
  EXPECT_EQ(service_.destroy_count_, 1);
}

TEST_F(LdfVfiClientTest, ExactMultipleEmitsNonLastThenLastWithoutEmptyTail) {
  auto client = LdfVfiClient::Create(
      channel_, {.width = 8, .height = 6, .temporal_scale_factor = 2},
      {.chunk_size = 2});
  ABSL_ASSERT_OK(client);

  // 4 frames with chunk_size=2 -> chunk 0 (2 frames, non-last), then Flush
  // sends chunk 1 (2 frames, last).
  for (int i = 0; i < 4; ++i) {
    auto f = MakeSolidRgbFrame(8, 6, static_cast<uint8_t>(20 * (i + 1)));
    ABSL_ASSERT_OK(f);
    auto out = (*client)->PushFrame(std::move(*f));
    ABSL_ASSERT_OK(out);
    if (i == 2) {
      ASSERT_EQ(out->size(), 4);
      EXPECT_EQ(service_.last_chunk_req_.chunk_index(), 0);
      EXPECT_EQ(service_.last_chunk_req_.num_input_frames(), 2);
      EXPECT_FALSE(service_.last_chunk_req_.is_last_chunk());
    } else {
      EXPECT_TRUE(out->empty());
    }
  }

  auto last = (*client)->Flush();
  ABSL_ASSERT_OK(last);
  ASSERT_EQ(last->size(), 4);
  EXPECT_EQ(service_.last_chunk_req_.chunk_index(), 1);
  EXPECT_EQ(service_.last_chunk_req_.num_input_frames(), 2);
  EXPECT_TRUE(service_.last_chunk_req_.is_last_chunk());
  EXPECT_EQ((*last)[0]->frame()->data[0][0], 60);
  EXPECT_EQ((*last)[2]->frame()->data[0][0], 80);
  EXPECT_EQ(service_.interpolate_count_, 2);
}

TEST_F(LdfVfiClientTest, EmptyStreamFlushSendsNoRpcAndMarksFlushed) {
  auto client = LdfVfiClient::Create(channel_, {.width = 8, .height = 6});
  ABSL_ASSERT_OK(client);

  auto out = (*client)->Flush();
  ABSL_ASSERT_OK(out);
  EXPECT_TRUE(out->empty());
  EXPECT_EQ(service_.interpolate_count_, 0);

  auto f0 = MakeSolidRgbFrame(8, 6, 10);
  ABSL_ASSERT_OK(f0);
  EXPECT_THAT((*client)->PushFrame(std::move(*f0)),
              StatusIs(absl::StatusCode::kFailedPrecondition));
}

TEST_F(LdfVfiClientTest, UnpacksNonRgbOutputPixelFormat) {
  auto client =
      LdfVfiClient::Create(channel_, {.width = 8,
                                      .height = 6,
                                      .temporal_scale_factor = 2,
                                      .output_pix_fmt = AV_PIX_FMT_YUV420P});
  ABSL_ASSERT_OK(client);

  auto f0 = MakeSolidRgbFrame(8, 6, 128);
  ABSL_ASSERT_OK(f0);
  auto push_out = (*client)->PushFrame(std::move(*f0));
  ABSL_ASSERT_OK(push_out);
  EXPECT_TRUE(push_out->empty());

  auto out = (*client)->Flush();
  ABSL_ASSERT_OK(out);
  ASSERT_EQ(out->size(), 2);
  EXPECT_EQ((*out)[0]->frame()->format, AV_PIX_FMT_YUV420P);
  EXPECT_EQ((*out)[1]->frame()->format, AV_PIX_FMT_YUV420P);
}

TEST_F(LdfVfiClientTest, DestructorClosesActiveSessionEvenWhenDestroyFails) {
  {
    auto client = LdfVfiClient::Create(channel_, {.width = 8, .height = 6});
    ABSL_ASSERT_OK(client);
    EXPECT_EQ(service_.destroy_count_, 0);
  }
  EXPECT_EQ(service_.destroy_count_, 1);

  service_.fail_destroy_ = true;
  {
    auto client = LdfVfiClient::Create(channel_, {.width = 8, .height = 6});
    ABSL_ASSERT_OK(client);
  }
  EXPECT_EQ(service_.destroy_count_, 2);
}

TEST_F(LdfVfiClientTest, SequentialSessionsOnSameChannelStartAtChunkZero) {
  {
    auto first = LdfVfiClient::Create(channel_, {.width = 8, .height = 6});
    ABSL_ASSERT_OK(first);
    auto f0 = MakeSolidRgbFrame(8, 6, 40);
    ABSL_ASSERT_OK(f0);
    ASSERT_THAT((*first)->PushFrame(std::move(*f0)), IsOk());
    ASSERT_THAT((*first)->Flush(), IsOk());
    EXPECT_EQ(service_.last_chunk_req_.chunk_index(), 0);
  }
  EXPECT_EQ(service_.destroy_count_, 1);

  {
    auto second = LdfVfiClient::Create(channel_, {.width = 8, .height = 6});
    ABSL_ASSERT_OK(second);
    auto f1 = MakeSolidRgbFrame(8, 6, 40);
    ABSL_ASSERT_OK(f1);
    ASSERT_THAT((*second)->PushFrame(std::move(*f1)), IsOk());
    ASSERT_THAT((*second)->Flush(), IsOk());
    EXPECT_EQ(service_.last_chunk_req_.chunk_index(), 0);
  }
  EXPECT_EQ(service_.destroy_count_, 2);
}

TEST_F(LdfVfiClientTest,
       CreateDestroysRemoteSessionWhenShmOpenOrChunkSizeFails) {
  // Missing input SHM segment.
  service_.skip_input_shm_ = true;
  EXPECT_THAT(LdfVfiClient::Create(channel_, {.width = 8, .height = 6}),
              StatusIs(absl::StatusCode::kNotFound));
  EXPECT_EQ(service_.destroy_count_, 1);
  service_.skip_input_shm_ = false;

  // Undersized input SHM segment.
  service_.undersize_input_shm_ = true;
  EXPECT_THAT(LdfVfiClient::Create(channel_, {.width = 8, .height = 6}),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_EQ(service_.destroy_count_, 2);
  service_.undersize_input_shm_ = false;

  // Missing output SHM segment (and preserves original error even if
  // DestroySession fails during cleanup).
  service_.skip_output_shm_ = true;
  service_.fail_destroy_ = true;
  EXPECT_THAT(LdfVfiClient::Create(channel_, {.width = 8, .height = 6}),
              StatusIs(absl::StatusCode::kNotFound));
  EXPECT_EQ(service_.destroy_count_, 3);
  service_.skip_output_shm_ = false;
  service_.fail_destroy_ = false;

  // Undersized output SHM segment.
  service_.undersize_output_shm_ = true;
  EXPECT_THAT(LdfVfiClient::Create(channel_, {.width = 8, .height = 6}),
              StatusIs(absl::StatusCode::kFailedPrecondition));
  EXPECT_EQ(service_.destroy_count_, 4);
  service_.undersize_output_shm_ = false;

  // Explicit chunk_size exceeding daemon input SHM capacity (10 frames).
  EXPECT_THAT(LdfVfiClient::Create(channel_, {.width = 8, .height = 6},
                                   {.chunk_size = 11}),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("exceeds input SHM capacity")));
  EXPECT_EQ(service_.destroy_count_, 5);
}

TEST_F(LdfVfiClientTest, PropagatesGrpcErrorsAndValidatesInputsAndResponses) {
  // Server failure during CreateSession.
  service_.fail_create_ = true;
  EXPECT_THAT(
      LdfVfiClient::Create(channel_, {.width = 8, .height = 6}),
      StatusIs(absl::StatusCode::kInternal, HasSubstr("Mock create failure")));
  service_.fail_create_ = false;

  // Malformed session_ids from daemon are rejected.
  for (const std::string& bad_id :
       {std::string(""), std::string(129, 'a'), std::string("../bad_id")}) {
    service_.override_session_id_ = bad_id;
    EXPECT_THAT(LdfVfiClient::Create(channel_, {.width = 8, .height = 6}),
                StatusIs(absl::StatusCode::kInternal));
  }
  service_.override_session_id_.reset();

  // Successful Create.
  auto client = LdfVfiClient::Create(channel_, {.width = 8, .height = 6});
  ABSL_ASSERT_OK(client);

  // Local frame validation errors do not buffer or send an RPC.
  EXPECT_THAT((*client)->PushFrame(nullptr),
              StatusIs(absl::StatusCode::kInvalidArgument));
  auto audio = Frame::Create(StreamIndex{1}, AVMEDIA_TYPE_AUDIO);
  ABSL_ASSERT_OK(audio);
  EXPECT_THAT((*client)->PushFrame(std::move(*audio)),
              StatusIs(absl::StatusCode::kInvalidArgument));
  auto wrong_dim = MakeSolidRgbFrame(4, 4, 10);
  ABSL_ASSERT_OK(wrong_dim);
  EXPECT_THAT((*client)->PushFrame(std::move(*wrong_dim)),
              StatusIs(absl::StatusCode::kInvalidArgument));
  auto unallocated = Frame::Create(StreamIndex{0}, AVMEDIA_TYPE_VIDEO);
  ABSL_ASSERT_OK(unallocated);
  (*unallocated)->frame()->width = 8;
  (*unallocated)->frame()->height = 6;
  EXPECT_THAT((*client)->PushFrame(std::move(*unallocated)),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_EQ(service_.interpolate_count_, 0);

  // Buffer one valid frame for RPC error tests on Flush().
  auto f0 = MakeSolidRgbFrame(8, 6, 10);
  ABSL_ASSERT_OK(f0);
  ASSERT_THAT((*client)->PushFrame(std::move(*f0)), IsOk());

  // OOM during Flush does not advance chunk_index or mark flushed.
  service_.fail_interpolate_ = true;
  EXPECT_THAT((*client)->Flush(), StatusIs(absl::StatusCode::kResourceExhausted,
                                           HasSubstr("Mock OOM")));
  service_.fail_interpolate_ = false;

  // Daemon returning mismatched chunk_index is rejected.
  service_.override_chunk_index_ = 99;
  EXPECT_THAT((*client)->Flush(),
              StatusIs(absl::StatusCode::kInternal,
                       HasSubstr("mismatched chunk_index")));
  service_.override_chunk_index_.reset();

  // Daemon returning non-positive or oversized num_output_frames is rejected.
  for (int32_t bad_count : {0, -1}) {
    service_.override_num_output_frames_ = bad_count;
    EXPECT_THAT((*client)->Flush(),
                StatusIs(absl::StatusCode::kInternal,
                         HasSubstr("non-positive num_output_frames")));
  }
  service_.override_num_output_frames_ = 1000;
  EXPECT_THAT((*client)->Flush(),
              StatusIs(absl::StatusCode::kInternal,
                       HasSubstr("exceeding output SHM capacity")));
  service_.override_num_output_frames_.reset();

  // Retry succeeds with chunk_index still at 0.
  ASSERT_THAT((*client)->Flush(), IsOk());
  EXPECT_EQ(service_.last_chunk_req_.chunk_index(), 0);
  EXPECT_TRUE(service_.last_chunk_req_.is_last_chunk());

  client->reset();
  EXPECT_EQ(service_.destroy_count_, 1);
}

TEST_F(LdfVfiClientTest, AllowsZeroOutputFramesOnNonLastBufferingChunk) {
  auto client = LdfVfiClient::Create(
      channel_, {.width = 8, .height = 6, .temporal_scale_factor = 2},
      LdfVfiClientOptions{.chunk_size = 2});
  ABSL_ASSERT_OK(client);

  // Daemon buffers the first non-last chunk and emits 0 frames.
  service_.override_num_output_frames_ = 0;

  auto f0 = MakeSolidRgbFrame(8, 6, 10);
  auto f1 = MakeSolidRgbFrame(8, 6, 20);
  auto f2 = MakeSolidRgbFrame(8, 6, 30);
  ABSL_ASSERT_OK(f0);
  ABSL_ASSERT_OK(f1);
  ABSL_ASSERT_OK(f2);

  ASSERT_THAT((*client)->PushFrame(std::move(*f0)), IsOk());
  ASSERT_THAT((*client)->PushFrame(std::move(*f1)), IsOk());

  // Third frame triggers RPC 0 (2 frames, is_last_chunk=false).
  auto out0 = (*client)->PushFrame(std::move(*f2));
  ABSL_ASSERT_OK(out0);
  EXPECT_TRUE(out0->empty());
  EXPECT_EQ(service_.interpolate_count_, 1);
  EXPECT_EQ(service_.last_chunk_req_.chunk_index(), 0);
  EXPECT_FALSE(service_.last_chunk_req_.is_last_chunk());

  // Final chunk emits normally with chunk_index = 1.
  service_.override_num_output_frames_.reset();
  auto out1 = (*client)->Flush();
  ABSL_ASSERT_OK(out1);
  EXPECT_EQ(out1->size(), 2);
  EXPECT_EQ(service_.interpolate_count_, 2);
  EXPECT_EQ(service_.last_chunk_req_.chunk_index(), 1);
  EXPECT_TRUE(service_.last_chunk_req_.is_last_chunk());
}

}  // namespace
}  // namespace viduce::engine::interpolate
