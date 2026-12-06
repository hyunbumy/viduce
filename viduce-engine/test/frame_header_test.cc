#include "wire/ingest/frame_header.h"

#include <cstdint>
#include <cstring>
#include <type_traits>

#include "gtest/gtest.h"

namespace {

static_assert(std::is_trivially_copyable_v<viduce_frame_header>);

TEST(FrameHeaderTest, DecodesLittleEndianBytes) {
  const uint8_t bytes[] = {
      'V',  'I',  'D',  'U',                           // magic
      0x04, 0x03, 0x02, 0x01,                          // payload_len
      0x01, 0x00, 0x00, 0x00,                          // flags
      0x00, 0x00, 0x00, 0x00,                          // reserved
      0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,  // timestamp
  };
  static_assert(sizeof(bytes) == sizeof(viduce_frame_header));

  viduce_frame_header header;
  std::memcpy(&header, bytes, sizeof(header));

  EXPECT_EQ(header.magic, VIDUCE_FRAME_MAGIC);
  EXPECT_EQ(header.payload_len, 0x01020304u);
  EXPECT_EQ(header.flags, VIDUCE_FRAME_FLAG_KEYFRAME);
  EXPECT_EQ(header.reserved, 0u);
  EXPECT_EQ(header.timestamp, 0x0102030405060708);
}

}  // namespace
