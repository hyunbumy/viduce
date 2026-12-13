#include "engine/engine_session.h"

#include <filesystem>
#include <memory>
#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "boost/asio.hpp"
#include "gtest/gtest.h"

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
