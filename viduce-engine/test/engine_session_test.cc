#include "engine/engine_session.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "boost/asio.hpp"
#include "gtest/gtest.h"
#include "wire/ingest/frame_header.h"

namespace {

using ::absl_testing::StatusIs;
using ::viduce::engine::EngineSession;

// Returns a socket path unique to the running test.
std::string TestSocketPath() {
  return ::testing::TempDir() + "engine_session_test_" +
         ::testing::UnitTest::GetInstance()->current_test_info()->name() +
         ".sock";
}

TEST(EngineSessionTest, CreateStartsIngestOnSocket) {
  std::string socket_path = TestSocketPath();

  absl::StatusOr<std::unique_ptr<EngineSession>> session =
      EngineSession::Create(socket_path);

  ASSERT_TRUE(session.ok()) << session.status();
  boost::asio::io_context ctx;
  boost::asio::local::stream_protocol::socket client(ctx);
  boost::system::error_code ec;
  client.connect(boost::asio::local::stream_protocol::endpoint(socket_path),
                 ec);
  EXPECT_FALSE(ec) << ec.message();
}

TEST(EngineSessionTest, CreateReturnsIngestError) {
  EXPECT_THAT(EngineSession::Create(""),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(EngineSessionTest, IngestsFramesFromClient) {
  std::string socket_path = TestSocketPath();
  absl::StatusOr<std::unique_ptr<EngineSession>> session =
      EngineSession::Create(socket_path);
  ASSERT_TRUE(session.ok()) << session.status();
  // More frames than the session's queue holds, so ingest pushes into a full
  // queue too. Nothing pops yet; the session must survive both cases.
  std::vector<uint8_t> bytes;
  for (uint64_t timestamp = 0; timestamp < 100; ++timestamp) {
    uint8_t payload = 0xab;
    viduce_frame_header header{VIDUCE_FRAME_MAGIC, sizeof(payload), 0, 0,
                               timestamp};
    const auto* header_bytes = reinterpret_cast<const uint8_t*>(&header);
    bytes.insert(bytes.end(), header_bytes, header_bytes + sizeof(header));
    bytes.push_back(payload);
  }
  boost::asio::io_context ctx;
  boost::asio::local::stream_protocol::socket client(ctx);
  client.connect(boost::asio::local::stream_protocol::endpoint(socket_path));

  boost::asio::write(client, boost::asio::buffer(bytes));
  client.shutdown(boost::asio::socket_base::shutdown_send);

  // Ingest closes its side only after reading every frame, so EOF here means
  // all of them were handled.
  uint8_t unused;
  boost::system::error_code ec;
  boost::asio::read(client, boost::asio::buffer(&unused, 1), ec);
  EXPECT_EQ(ec, boost::asio::error::eof);
}

TEST(EngineSessionTest, DestructionStopsIngest) {
  std::string socket_path = TestSocketPath();
  absl::StatusOr<std::unique_ptr<EngineSession>> session =
      EngineSession::Create(socket_path);
  ASSERT_TRUE(session.ok()) << session.status();
  ASSERT_TRUE(std::filesystem::exists(socket_path));

  session->reset();

  // Ingest removes its socket file when it is destroyed.
  EXPECT_FALSE(std::filesystem::exists(socket_path));
}

}  // namespace
