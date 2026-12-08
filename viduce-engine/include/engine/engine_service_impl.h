#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "engine/engine_session.h"
#include "engine/v1/engine_service.grpc.pb.h"
#include "engine/v1/engine_service.pb.h"
#include "grpcpp/grpcpp.h"

namespace viduce::engine {

class EngineServiceImpl final : public EngineService::Service {
 public:
  // Creates each session's socket in `socket_dir`, which must be visible to
  // ingest.
  explicit EngineServiceImpl(std::string_view socket_dir);

  grpc::Status CreateSession(grpc::ServerContext* context,
                             const CreateSessionRequest* request,
                             CreateSessionResponse* response) override;

 private:
  const std::string socket_dir_;
  std::unique_ptr<EngineSession> engine_session_;
  std::mutex mutex_;
};

}  // namespace viduce::engine
