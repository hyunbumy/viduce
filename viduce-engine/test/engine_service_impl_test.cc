#include "engine/engine_service_impl.h"

#include <filesystem>
#include <string>

#include "boost/asio.hpp"
#include "engine/v1/engine_service.pb.h"
#include "gmock/gmock.h"
#include "grpcpp/grpcpp.h"
#include "gtest/gtest.h"

namespace {

using ::testing::HasSubstr;
using ::testing::StartsWith;
using ::viduce::engine::CreateSessionRequest;
using ::viduce::engine::CreateSessionResponse;
using ::viduce::engine::EngineServiceImpl;

// Directory the service under test creates session sockets in.
std::string SocketDir() { return ::testing::TempDir(); }

// Connects to `socket_path` and disconnects, which ends the session's read
// loop so the session can be destroyed.
boost::system::error_code ConnectAndDisconnect(const std::string& socket_path) {
  boost::asio::io_context ctx;
  boost::asio::local::stream_protocol::socket client(ctx);
  boost::system::error_code ec;
  client.connect(boost::asio::local::stream_protocol::endpoint(socket_path),
                 ec);
  return ec;
}

// Calls the CreateSession handler directly, without a gRPC server.
grpc::Status CreateSession(EngineServiceImpl& service,
                           CreateSessionResponse& response) {
  grpc::ServerContext context;
  CreateSessionRequest request;
  return service.CreateSession(&context, &request, &response);
}

TEST(EngineServiceImplTest, CreateSessionReturnsSocketPathToConnectTo) {
  EngineServiceImpl service(SocketDir());
  CreateSessionResponse response;

  grpc::Status status = CreateSession(service, response);

  ASSERT_TRUE(status.ok()) << status.error_message();
  std::string prefix =
      (std::filesystem::path(SocketDir()) / "viduce-engine-").string();
  EXPECT_THAT(response.socket_path(), StartsWith(prefix));
  EXPECT_FALSE(ConnectAndDisconnect(response.socket_path()));
}

TEST(EngineServiceImplTest, CreateSessionReturnsNewSocketPathPerSession) {
  EngineServiceImpl service(SocketDir());
  CreateSessionResponse first;
  ASSERT_TRUE(CreateSession(service, first).ok());

  CreateSessionResponse second;
  grpc::Status status = CreateSession(service, second);

  ASSERT_TRUE(status.ok()) << status.error_message();
  EXPECT_NE(second.socket_path(), first.socket_path());
}

TEST(EngineServiceImplTest, CreateSessionReplacesExistingSession) {
  EngineServiceImpl service(SocketDir());
  CreateSessionResponse first;
  ASSERT_TRUE(CreateSession(service, first).ok());
  ASSERT_FALSE(ConnectAndDisconnect(first.socket_path()));

  CreateSessionResponse second;
  grpc::Status status = CreateSession(service, second);

  ASSERT_TRUE(status.ok()) << status.error_message();
  EXPECT_FALSE(std::filesystem::exists(first.socket_path()));
  EXPECT_FALSE(ConnectAndDisconnect(second.socket_path()));
}

TEST(EngineServiceImplTest, CreateSessionReplacesSessionWithoutClient) {
  EngineServiceImpl service(SocketDir());
  CreateSessionResponse first;
  ASSERT_TRUE(CreateSession(service, first).ok());

  CreateSessionResponse second;
  grpc::Status status = CreateSession(service, second);

  ASSERT_TRUE(status.ok()) << status.error_message();
  EXPECT_FALSE(std::filesystem::exists(first.socket_path()));
  EXPECT_FALSE(ConnectAndDisconnect(second.socket_path()));
}

TEST(EngineServiceImplTest, DestroysSessionWithoutClient) {
  CreateSessionResponse response;
  {
    EngineServiceImpl service(SocketDir());
    ASSERT_TRUE(CreateSession(service, response).ok());
  }

  EXPECT_FALSE(std::filesystem::exists(response.socket_path()));
}

TEST(EngineServiceImplTest, CreateSessionReturnsStartError) {
  std::string socket_dir = SocketDir() + "missing_dir";
  EngineServiceImpl service(socket_dir);
  CreateSessionResponse response;

  grpc::Status status = CreateSession(service, response);

  EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
  EXPECT_THAT(status.error_message(), HasSubstr(socket_dir));
  EXPECT_FALSE(response.has_socket_path());
}

}  // namespace
