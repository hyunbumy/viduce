#pragma once

#include <cstdint>
#include <vector>

namespace viduce::engine {

// A chunk of encoded media received from ingest
struct FrameFragment {
  // Timestamp in the session's timebase (see wire/ingest/frame_header.h)
  uint64_t timestamp = 0;
  // Whether ingest flagged the fragment as a keyframe
  bool is_keyframe = false;
  // Encoded payload bytes
  std::vector<uint8_t> data;
};

}  // namespace viduce::engine
