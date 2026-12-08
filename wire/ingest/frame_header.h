/*
 * Canonical ingest -> engine frame header, shared by the C++ engine (included
 * directly) and the Rust ingest (generated with bindgen in build.rs).
 *
 * Over the Unix domain socket, every frame is this header followed by
 * `payload_len` payload bytes. All fields are little-endian.
 *
 * The layout is naturally aligned with no implicit padding, so the struct can
 * be read from and written to the socket as raw bytes on both sides. Keep it
 * that way: pad explicitly with `reserved` fields when adding new ones.
 */
#ifndef VIDUCE_WIRE_INGEST_FRAME_HEADER_H_
#define VIDUCE_WIRE_INGEST_FRAME_HEADER_H_

#include <assert.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "frame_header.h assumes a little-endian host"
#endif

/* First four bytes of every header: 'V' 'I' 'D' 'U'. */
#define VIDUCE_FRAME_MAGIC 0x55444956u

/* Bits of `flags`. */
#define VIDUCE_FRAME_FLAG_KEYFRAME (1u << 0)

typedef struct viduce_frame_header {
  /* VIDUCE_FRAME_MAGIC */
  uint32_t magic;
  /* Number of payload bytes following this header. */
  uint32_t payload_len;
  /* VIDUCE_FRAME_FLAG_* bits. */
  uint32_t flags;
  /* Must be 0. */
  uint32_t reserved;
  /* Timestamp of the frame in the session's timebase. */
  uint64_t timestamp;
} viduce_frame_header;

static_assert(sizeof(viduce_frame_header) == 24, "unexpected header size");
static_assert(offsetof(viduce_frame_header, magic) == 0, "magic offset");
static_assert(offsetof(viduce_frame_header, payload_len) == 4,
              "payload_len offset");
static_assert(offsetof(viduce_frame_header, flags) == 8, "flags offset");
static_assert(offsetof(viduce_frame_header, reserved) == 12, "reserved offset");
static_assert(offsetof(viduce_frame_header, timestamp) == 16,
              "timestamp offset");

#endif /* VIDUCE_WIRE_INGEST_FRAME_HEADER_H_ */
