#include "engine/enhancement_pipeline.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "engine/frame.h"
#include "engine/frame_reader.h"
#include "engine/interpolate/interpolator.h"
#include "engine/media_info.h"
#include "engine/upscale/model.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/frame.h>
}  // extern "C"

// libx265 retains internal allocations past avcodec_free_context; suppress so
// ASan/LSan exits cleanly (matches frame_writer_test.cc).
extern "C" const char* __lsan_default_suppressions() {
  return "leak:libx265\nleak:x265_malloc\n";
}

namespace viduce::engine {
namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::HasSubstr;
using ::viduce::engine::interpolate::InterpolationConfig;
using ::viduce::engine::interpolate::Interpolator;
using ::viduce::engine::upscale::Model;

constexpr std::string_view kThreeFrameInput = "data/3frames_240x240.mp4";

std::string TempOutputUrl(std::string_view filename) {
  return std::filesystem::path(::testing::TempDir()) / filename;
}

struct ChunkCallRecord {
  size_t num_input_frames = 0;
  bool is_last_chunk = false;
};

// Fake Interpolator that clones each input frame `temporal_scale_factor` times
// with AV_NOPTS_VALUE (matching real LdfVfiClient output semantics).
class FakeInterpolator final : public Interpolator {
 public:
  FakeInterpolator(const InterpolationConfig& config,
                   std::vector<ChunkCallRecord>* records,
                   absl::Status fail_status = absl::OkStatus())
      : config_(config),
        records_(records),
        fail_status_(std::move(fail_status)) {}

  absl::StatusOr<std::vector<std::unique_ptr<Frame>>> InterpolateChunk(
      const std::vector<Frame*>& input_frames, bool is_last_chunk) override {
    records_->push_back({input_frames.size(), is_last_chunk});
    if (!fail_status_.ok()) {
      return fail_status_;
    }
    std::vector<std::unique_ptr<Frame>> out;
    out.reserve(input_frames.size() * config_.temporal_scale_factor);
    for (Frame* src : input_frames) {
      for (int r = 0; r < config_.temporal_scale_factor; ++r) {
        auto frame = Frame::Create(config_.stream_index, AVMEDIA_TYPE_VIDEO);
        if (!frame.ok()) {
          return frame.status();
        }
        if (av_frame_ref((*frame)->frame(), src->frame()) < 0) {
          return absl::InternalError("av_frame_ref failed");
        }
        (*frame)->frame()->pts = AV_NOPTS_VALUE;
        out.push_back(std::move(*frame));
      }
    }
    return out;
  }

 private:
  InterpolationConfig config_;
  std::vector<ChunkCallRecord>* records_;
  absl::Status fail_status_;
};

// Simple 2x nearest-neighbor mock upscaler model (no .tflite dependency).
class MockScaleModel final : public Model {
 public:
  explicit MockScaleModel(int scale,
                          absl::Status fail_status = absl::OkStatus())
      : scale_(scale), fail_status_(std::move(fail_status)) {}

  Info getInfo() override { return Info{.scale = scale_}; }

  absl::StatusOr<ModelIo> RunModel(const ModelIo& input) override {
    if (!fail_status_.ok()) {
      return fail_status_;
    }
    // Expand each input pixel into scale_*scale_ identical values.
    ModelIo out;
    out.data.resize(input.data.size() * scale_ * scale_, 0.5f);
    return out;
  }

 private:
  int scale_;
  absl::Status fail_status_;
};

struct OutputVideoSummary {
  int num_frames = 0;
  int width = 0;
  int height = 0;
  std::vector<int64_t> pts_values;
};

absl::StatusOr<OutputVideoSummary> InspectOutputVideo(std::string_view url) {
  auto reader = FrameReader::Create(url);
  if (!reader.ok()) {
    return reader.status();
  }
  OutputVideoSummary summary;
  while (true) {
    auto frame = (*reader)->ReadNextFrame();
    if (!frame.ok()) {
      return frame.status();
    }
    if (*frame == nullptr) {
      break;
    }
    if (summary.num_frames == 0) {
      summary.width = (*frame)->frame()->width;
      summary.height = (*frame)->frame()->height;
    }
    summary.pts_values.push_back((*frame)->frame()->pts);
    ++summary.num_frames;
  }
  return summary;
}

TEST(EnhancementPipelineTest, RejectsInvalidConfiguration) {
  const std::string out = TempOutputUrl("invalid_cfg.mp4");
  EXPECT_THAT(EnhancementPipeline::Run({.input_path = "", .output_path = out}),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(
      EnhancementPipeline::Run(
          {.input_path = std::string(kThreeFrameInput), .output_path = ""}),
      StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(
      EnhancementPipeline::Run({.input_path = std::string(kThreeFrameInput),
                                .output_path = out,
                                .temporal_scale_factor = 0}),
      StatusIs(absl::StatusCode::kInvalidArgument));
  // Missing interpolator factory when temporal_scale_factor > 1.
  EXPECT_THAT(
      EnhancementPipeline::Run({.input_path = std::string(kThreeFrameInput),
                                .output_path = out,
                                .temporal_scale_factor = 2}),
      StatusIs(absl::StatusCode::kInvalidArgument));

  auto dummy_factory = [](const InterpolationConfig&)
      -> absl::StatusOr<std::unique_ptr<Interpolator>> {
    return absl::UnimplementedError("unused");
  };
  EXPECT_THAT(
      EnhancementPipeline::Run({.input_path = std::string(kThreeFrameInput),
                                .output_path = out,
                                .temporal_scale_factor = 2,
                                .sampling_steps = 0},
                               dummy_factory),
      StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(
      EnhancementPipeline::Run({.input_path = std::string(kThreeFrameInput),
                                .output_path = out,
                                .temporal_scale_factor = 2,
                                .chunk_size = 0},
                               dummy_factory),
      StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(EnhancementPipelineTest, InterpolateOnlyWritesExpectedChunksAndPts) {
  const std::string out = TempOutputUrl("vfi_only.mp4");
  std::vector<ChunkCallRecord> records;
  InterpolationConfig captured_config;
  auto factory = [&](const InterpolationConfig& cfg)
      -> absl::StatusOr<std::unique_ptr<Interpolator>> {
    captured_config = cfg;
    return std::make_unique<FakeInterpolator>(cfg, &records);
  };

  EnhancementPipelineConfig config{
      .input_path = std::string(kThreeFrameInput),
      .output_path = out,
      .temporal_scale_factor = 2,
      .sampling_steps = 12,
      .chunk_size = 2,
  };
  ASSERT_THAT(EnhancementPipeline::Run(config, factory), IsOk());

  EXPECT_EQ(captured_config.width, 240);
  EXPECT_EQ(captured_config.height, 240);
  EXPECT_EQ(captured_config.temporal_scale_factor, 2);
  EXPECT_EQ(captured_config.sampling_steps, 12);

  // 3 input frames with chunk_size=2 -> [2 frames (non-last), 1 frame (last)].
  ASSERT_EQ(records.size(), 2);
  EXPECT_EQ(records[0].num_input_frames, 2);
  EXPECT_FALSE(records[0].is_last_chunk);
  EXPECT_EQ(records[1].num_input_frames, 1);
  EXPECT_TRUE(records[1].is_last_chunk);

  auto summary = InspectOutputVideo(out);
  ABSL_ASSERT_OK(summary);
  EXPECT_EQ(summary->num_frames, 6);
  EXPECT_EQ(summary->width, 240);
  EXPECT_EQ(summary->height, 240);
  ASSERT_EQ(summary->pts_values.size(), 6);
  for (size_t i = 1; i < summary->pts_values.size(); ++i) {
    EXPECT_GT(summary->pts_values[i], summary->pts_values[i - 1]);
  }
}

TEST(EnhancementPipelineTest, InterpolateAndUpscaleProducesScaledOutput) {
  const std::string out = TempOutputUrl("vfi_and_upscale.mp4");
  std::vector<ChunkCallRecord> records;
  auto factory = [&](const InterpolationConfig& cfg)
      -> absl::StatusOr<std::unique_ptr<Interpolator>> {
    return std::make_unique<FakeInterpolator>(cfg, &records);
  };
  MockScaleModel model(/*scale=*/2);

  EnhancementPipelineConfig config{
      .input_path = std::string(kThreeFrameInput),
      .output_path = out,
      .temporal_scale_factor = 2,
      .chunk_size = 15,
  };
  ASSERT_THAT(EnhancementPipeline::Run(config, factory, &model), IsOk());

  ASSERT_EQ(records.size(), 1);
  EXPECT_EQ(records[0].num_input_frames, 3);
  EXPECT_TRUE(records[0].is_last_chunk);

  auto summary = InspectOutputVideo(out);
  ABSL_ASSERT_OK(summary);
  EXPECT_EQ(summary->num_frames, 6);
  EXPECT_EQ(summary->width, 480);
  EXPECT_EQ(summary->height, 480);
}

TEST(EnhancementPipelineTest, UpscaleOnlyWithoutInterpolation) {
  const std::string out = TempOutputUrl("upscale_only.mp4");
  MockScaleModel model(/*scale=*/2);

  EnhancementPipelineConfig config{
      .input_path = std::string(kThreeFrameInput),
      .output_path = out,
      .temporal_scale_factor = 1,
  };
  ASSERT_THAT(EnhancementPipeline::Run(config, /*interpolator_factory=*/nullptr,
                                       &model),
              IsOk());

  auto summary = InspectOutputVideo(out);
  ABSL_ASSERT_OK(summary);
  EXPECT_EQ(summary->num_frames, 3);
  EXPECT_EQ(summary->width, 480);
  EXPECT_EQ(summary->height, 480);
}

TEST(EnhancementPipelineTest, PropagatesStageErrors) {
  const std::string out = TempOutputUrl("stage_err.mp4");

  // Factory creation failure.
  auto failing_factory = [](const InterpolationConfig&)
      -> absl::StatusOr<std::unique_ptr<Interpolator>> {
    return absl::UnavailableError("daemon unreachable");
  };
  EXPECT_THAT(
      EnhancementPipeline::Run({.input_path = std::string(kThreeFrameInput),
                                .output_path = out,
                                .temporal_scale_factor = 2},
                               failing_factory),
      StatusIs(absl::StatusCode::kUnavailable,
               HasSubstr("daemon unreachable")));

  // InterpolateChunk failure.
  std::vector<ChunkCallRecord> records;
  auto failing_interp = [&](const InterpolationConfig& cfg)
      -> absl::StatusOr<std::unique_ptr<Interpolator>> {
    return std::make_unique<FakeInterpolator>(
        cfg, &records, absl::ResourceExhaustedError("mock OOM"));
  };
  EXPECT_THAT(
      EnhancementPipeline::Run({.input_path = std::string(kThreeFrameInput),
                                .output_path = out,
                                .temporal_scale_factor = 2},
                               failing_interp),
      StatusIs(absl::StatusCode::kResourceExhausted, HasSubstr("mock OOM")));

  // Upscaler model failure.
  MockScaleModel failing_model(/*scale=*/2, absl::InternalError("model error"));
  EXPECT_THAT(EnhancementPipeline::Run(
                  {.input_path = std::string(kThreeFrameInput),
                   .output_path = out,
                   .temporal_scale_factor = 1},
                  /*interpolator_factory=*/nullptr, &failing_model),
              StatusIs(absl::StatusCode::kInternal, HasSubstr("model error")));
}

}  // namespace
}  // namespace viduce::engine
