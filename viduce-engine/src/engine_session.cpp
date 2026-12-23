#include "engine/engine_session.h"

#include <memory>
#include <string_view>
#include <utility>

#include "absl/status/statusor.h"
#include "engine/session_ingest.h"

namespace viduce::engine {

EngineSession::EngineSession(std::unique_ptr<SessionIngest> ingest)
    : ingest_(std::move(ingest)) {}

absl::StatusOr<std::unique_ptr<EngineSession>> EngineSession::Create(
    std::string_view socket_path) {
  absl::StatusOr<std::unique_ptr<SessionIngest>> ingest =
      SessionIngest::Create(socket_path);
  if (!ingest.ok()) {
    return ingest.status();
  }
  // The constructor is private, so std::make_unique cannot be used.
  return std::unique_ptr<EngineSession>(new EngineSession(*std::move(ingest)));
}

}  // namespace viduce::engine
