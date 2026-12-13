#pragma once

#include <memory>
#include <string_view>

#include "absl/status/statusor.h"
#include "engine/session_ingest.h"

namespace viduce::engine {

// EngineSession is a single engine session: it starts the session's ingest and
// owns it for the session's lifetime.
//
// TODO: Add the data queue and processing to EngineSession.
class EngineSession {
 public:
  // Starts ingest on the socket at `socket_path`. Clients may connect once this
  // returns. Returns the error from SessionIngest::Create() if ingest cannot
  // start.
  static absl::StatusOr<std::unique_ptr<EngineSession>> Create(
      std::string_view socket_path);

  EngineSession(const EngineSession&) = delete;
  EngineSession& operator=(const EngineSession&) = delete;

 private:
  explicit EngineSession(std::unique_ptr<SessionIngest> ingest);

  std::unique_ptr<SessionIngest> ingest_;
};

}  // namespace viduce::engine
