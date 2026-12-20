#include "engine/session_ingest.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "boost/asio.hpp"
#include "engine/frame_fragment.h"
#include "engine/frame_queue.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "wire/ingest/frame_header.h"

namespace {

using ::absl_testing::IsOk;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::viduce::engine::FrameFragment;
using ::viduce::engine::FrameQueue;
using ::viduce::engine::SessionIngest;

// Room for every fragment a test sends, so none are dropped.
constexpr size_t kQueueSize = 16;

std::unique_ptr<FrameQueue> MakeQueue(size_t size) {
  absl::StatusOr<std::unique_ptr<FrameQueue>> queue = FrameQueue::Create(size);
  EXPECT_THAT(queue, IsOk());
  return *std::move(queue);
}

// Returns a socket path unique to the running test.
std::string TestSocketPath() {
  return ::testing::TempDir() + "session_ingest_test_" +
         ::testing::UnitTest::GetInstance()->current_test_info()->name() +
         ".sock";
}

// Appends a frame (header followed by payload) to `bytes`.
void AppendFrame(std::vector<uint8_t>& bytes, uint32_t flags,
                 uint64_t timestamp, const std::vector<uint8_t>& payload) {
  viduce_frame_header header{VIDUCE_FRAME_MAGIC,
                             static_cast<uint32_t>(payload.size()), flags, 0,
                             timestamp};
  const auto* header_bytes = reinterpret_cast<const uint8_t*>(&header);
  bytes.insert(bytes.end(), header_bytes, header_bytes + sizeof(header));
  bytes.insert(bytes.end(), payload.begin(), payload.end());
}

// Ends the client's side of the stream, then waits until the ingest closes its
// side. The ingest only does that once it has read everything up to the end
// of the stream, so all sent frames are processed when this returns.
void DisconnectAndWaitForIngest(
    boost::asio::local::stream_protocol::socket& client) {
  client.shutdown(boost::asio::socket_base::shutdown_send);
  uint8_t unused;
  boost::system::error_code ec;
  boost::asio::read(client, boost::asio::buffer(&unused, 1), ec);
  EXPECT_EQ(ec, boost::asio::error::eof);
  client.close();
}

// Starts ingest pushing into a queue of `queue_size`, writes `bytes` to it from
// a client, then disconnects. Returns the fragments ingest pushed, in order.
std::vector<std::unique_ptr<FrameFragment>> ExerciseIngest(
    const std::vector<uint8_t>& bytes, size_t queue_size = kQueueSize) {
  std::string socket_path = TestSocketPath();
  std::unique_ptr<FrameQueue> queue = MakeQueue(queue_size);
  {
    absl::StatusOr<std::unique_ptr<SessionIngest>> ingest =
        SessionIngest::Create(socket_path, queue.get());
    if (!ingest.ok()) {
      ADD_FAILURE() << "Create failed: " << ingest.status();
      return {};
    }

    boost::asio::io_context ctx;
    boost::asio::local::stream_protocol::socket client(ctx);
    client.connect(boost::asio::local::stream_protocol::endpoint(socket_path));
    boost::asio::write(client, boost::asio::buffer(bytes));
    DisconnectAndWaitForIngest(client);
  }

  // Ingest has stopped, so nothing else pushes. Mark the queue done so the pops
  // below return nullptr once it is drained instead of blocking.
  EXPECT_THAT(queue->MarkDone(), IsOk());
  std::vector<std::unique_ptr<FrameFragment>> fragments;
  while (true) {
    absl::StatusOr<std::unique_ptr<FrameFragment>> fragment = queue->Pop();
    if (!fragment.ok()) {
      ADD_FAILURE() << "Pop failed: " << fragment.status();
      break;
    }
    if (*fragment == nullptr) break;
    fragments.push_back(*std::move(fragment));
  }
  return fragments;
}

TEST(viduce_frame_headerTest, IsPackedTo24Bytes) {
  EXPECT_EQ(sizeof(viduce_frame_header), 24);
}

TEST(SessionIngestTest, PushesFragmentWithHeaderFieldsAndPayload) {
  std::vector<uint8_t> bytes;
  AppendFrame(bytes, VIDUCE_FRAME_FLAG_KEYFRAME, /*timestamp=*/42,
              {0xde, 0xad, 0xbe, 0xef});

  std::vector<std::unique_ptr<FrameFragment>> fragments = ExerciseIngest(bytes);

  ASSERT_EQ(fragments.size(), 1);
  EXPECT_EQ(fragments[0]->timestamp, 42);
  EXPECT_TRUE(fragments[0]->is_keyframe);
  EXPECT_THAT(fragments[0]->data, ElementsAre(0xde, 0xad, 0xbe, 0xef));
}

TEST(SessionIngestTest, PushesNonKeyframeFragment) {
  std::vector<uint8_t> bytes;
  AppendFrame(bytes, /*flags=*/0, /*timestamp=*/0, {1});

  std::vector<std::unique_ptr<FrameFragment>> fragments = ExerciseIngest(bytes);

  ASSERT_EQ(fragments.size(), 1);
  EXPECT_FALSE(fragments[0]->is_keyframe);
}

TEST(SessionIngestTest, PushesMultipleFragmentsInOrder) {
  std::vector<uint8_t> bytes;
  AppendFrame(bytes, /*flags=*/1, /*timestamp=*/0, {1});
  AppendFrame(bytes, /*flags=*/0, /*timestamp=*/33, {2, 2});
  AppendFrame(bytes, /*flags=*/0, /*timestamp=*/66, {3, 3, 3});

  std::vector<std::unique_ptr<FrameFragment>> fragments = ExerciseIngest(bytes);

  ASSERT_EQ(fragments.size(), 3);
  EXPECT_EQ(fragments[0]->timestamp, 0);
  EXPECT_THAT(fragments[0]->data, ElementsAre(1));
  EXPECT_EQ(fragments[1]->timestamp, 33);
  EXPECT_THAT(fragments[1]->data, ElementsAre(2, 2));
  EXPECT_EQ(fragments[2]->timestamp, 66);
  EXPECT_THAT(fragments[2]->data, ElementsAre(3, 3, 3));
}

TEST(SessionIngestTest, PushesFragmentWithEmptyPayload) {
  std::vector<uint8_t> bytes;
  AppendFrame(bytes, /*flags=*/0, /*timestamp=*/7, {});

  std::vector<std::unique_ptr<FrameFragment>> fragments = ExerciseIngest(bytes);

  ASSERT_EQ(fragments.size(), 1);
  EXPECT_EQ(fragments[0]->timestamp, 7);
  EXPECT_THAT(fragments[0]->data, IsEmpty());
}

TEST(SessionIngestTest, DropsFragmentsWhenQueueIsFullAndKeepsReading) {
  std::vector<uint8_t> bytes;
  AppendFrame(bytes, /*flags=*/0, /*timestamp=*/0, {1});
  AppendFrame(bytes, /*flags=*/0, /*timestamp=*/33, {2});
  AppendFrame(bytes, /*flags=*/0, /*timestamp=*/66, {3});

  // Nothing pops while ingest runs, so only the first fragment fits. Ingest
  // must still read to the end of the stream, or ExerciseIngest would hang.
  std::vector<std::unique_ptr<FrameFragment>> fragments =
      ExerciseIngest(bytes, /*queue_size=*/1);

  ASSERT_EQ(fragments.size(), 1);
  EXPECT_EQ(fragments[0]->timestamp, 0);
}

TEST(SessionIngestTest, DropsFrameWithTruncatedPayload) {
  std::vector<uint8_t> bytes;
  AppendFrame(bytes, /*flags=*/0, /*timestamp=*/0,
              {1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
  bytes.resize(bytes.size() - 7);  // Send only 3 of the 10 payload bytes.

  std::vector<std::unique_ptr<FrameFragment>> fragments = ExerciseIngest(bytes);

  EXPECT_THAT(fragments, IsEmpty());
}

TEST(SessionIngestTest, DropsTruncatedHeader) {
  std::vector<uint8_t> bytes(sizeof(viduce_frame_header) - 1, 0);

  std::vector<std::unique_ptr<FrameFragment>> fragments = ExerciseIngest(bytes);

  EXPECT_THAT(fragments, IsEmpty());
}

TEST(SessionIngestTest, EndsWhenClientDisconnectsWithoutSending) {
  std::vector<std::unique_ptr<FrameFragment>> fragments = ExerciseIngest({});

  EXPECT_THAT(fragments, IsEmpty());
}

TEST(SessionIngestTest, RemovesSocketFileWhenDestroyed) {
  // Connecting inside ExerciseIngest proves the socket file existed.
  ExerciseIngest({});

  EXPECT_FALSE(std::filesystem::exists(TestSocketPath()));
}

TEST(SessionIngestTest, DestructionReturnsWhenNoClientConnected) {
  std::string socket_path = TestSocketPath();
  std::unique_ptr<FrameQueue> queue = MakeQueue(kQueueSize);
  absl::StatusOr<std::unique_ptr<SessionIngest>> ingest =
      SessionIngest::Create(socket_path, queue.get());
  ASSERT_TRUE(ingest.ok()) << ingest.status();

  ingest->reset();

  EXPECT_FALSE(std::filesystem::exists(socket_path));
}

TEST(SessionIngestTest, DestructionReturnsWhenClientIsConnectedButIdle) {
  std::string socket_path = TestSocketPath();
  std::unique_ptr<FrameQueue> queue = MakeQueue(kQueueSize);
  absl::StatusOr<std::unique_ptr<SessionIngest>> ingest =
      SessionIngest::Create(socket_path, queue.get());
  ASSERT_TRUE(ingest.ok()) << ingest.status();
  boost::asio::io_context ctx;
  boost::asio::local::stream_protocol::socket client(ctx);
  client.connect(boost::asio::local::stream_protocol::endpoint(socket_path));

  ingest->reset();

  EXPECT_FALSE(std::filesystem::exists(socket_path));
}

TEST(SessionIngestTest, CreateRejectsEmptySocketPath) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(kQueueSize);

  EXPECT_THAT(SessionIngest::Create("", queue.get()),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(SessionIngestTest, CreateRejectsTooLongSocketPath) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(kQueueSize);

  EXPECT_THAT(SessionIngest::Create(
                  ::testing::TempDir() + std::string(200, 'a'), queue.get()),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(SessionIngestTest, CreateFailsWhenDirectoryDoesNotExist) {
  std::unique_ptr<FrameQueue> queue = MakeQueue(kQueueSize);

  EXPECT_THAT(
      SessionIngest::Create(::testing::TempDir() + "missing_dir/ingest.sock",
                            queue.get()),
      StatusIs(absl::StatusCode::kNotFound));
}

}  // namespace
