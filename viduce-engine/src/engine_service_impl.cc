#include "engine/engine_service_impl.h"

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "boost/uuid/random_generator.hpp"
#include "boost/uuid/uuid_io.hpp"
#include "engine/v1/engine_service.pb.h"
#include "grpcpp/grpcpp.h"
#include "spdlog/spdlog.h"

namespace viduce::engine {

namespace {

// Returns a socket path in `socket_dir` unique to a new session, so ingest
// cannot reach a newer session through an older session's path.
std::string NewSocketPath(const std::string& socket_dir) {
  std::string id = boost::uuids::to_string(boost::uuids::random_generator()());
  return (std::filesystem::path(socket_dir) / ("viduce-engine-" + id + ".sock"))
      .string();
}

// absl and gRPC share the canonical status code numbering.
grpc::Status ToGrpcStatus(const absl::Status& status) {
  return grpc::Status(static_cast<grpc::StatusCode>(status.code()),
                      std::string(status.message()));
}

}  // namespace

EngineServiceImpl::EngineServiceImpl(std::string_view socket_dir)
    : socket_dir_(socket_dir) {}

grpc::Status EngineServiceImpl::CreateSession(
    grpc::ServerContext* context, const CreateSessionRequest* request,
    CreateSessionResponse* response) {
  std::lock_guard<std::mutex> lock(mutex_);
  // Only one session runs at a time, so stop the previous session and remove
  // its socket before starting the new one.
  engine_session_.reset();

  std::string socket_path = NewSocketPath(socket_dir_);
  absl::StatusOr<std::unique_ptr<EngineSession>> session =
      EngineSession::Create(socket_path);
  if (!session.ok()) {
    return ToGrpcStatus(session.status());
  }
  engine_session_ = *std::move(session);
  response->set_socket_path(socket_path);
  spdlog::info(
      "Created new engine session with request {{ {} }} and response {{ {} }}",
      request->DebugString(), response->DebugString());
  return grpc::Status::OK;
}

}  // namespace viduce::engine
