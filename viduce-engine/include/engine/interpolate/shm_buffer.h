#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "absl/status/status.h"
#include "absl/status/statusor.h"

namespace viduce::engine::interpolate {

// RAII wrapper around a POSIX shared memory mapped segment.
// Represents a raw contiguous memory buffer mapped into the process virtual
// address space at byte offset 0.
//
// Thread/process safety: ShmBuffer performs no internal locking and relies on
// external synchronization (e.g. the gRPC RPC boundary with the Python daemon)
// to coordinate reads and writes across processes. It also assumes the owning
// process does not truncate or resize the segment while mapped.
class ShmBuffer {
 public:
  enum class AccessMode {
    kReadWrite,
    kReadOnly,
  };

  // Attaches to an existing shared memory segment created by the server.
  // Validates that the segment size is at least `min_size` bytes and maps the
  // entire segment. Destroying the returned ShmBuffer unmaps the memory from
  // this process without unlinking the segment from /dev/shm.
  //
  // With `AccessMode::kReadOnly` (used for the server-written output buffer),
  // the segment is opened with O_RDONLY and mapped PROT_READ so the OS enforces
  // immutability and works with read-only permissions, while WriteFrame()
  // returns PermissionDeniedError instead of faulting on read-only pages.
  static absl::StatusOr<std::unique_ptr<ShmBuffer>> Open(
      std::string_view name, size_t min_size,
      AccessMode access_mode = AccessMode::kReadWrite);

  ~ShmBuffer();

  ShmBuffer(const ShmBuffer&) = delete;
  ShmBuffer& operator=(const ShmBuffer&) = delete;
  ShmBuffer(ShmBuffer&&) = delete;
  ShmBuffer& operator=(ShmBuffer&&) = delete;

  // Total mapped size in bytes.
  size_t size() const { return size_; }

  // POSIX shared memory name (e.g. "/viduce_abc123_in").
  std::string_view name() const { return name_; }

  // Access mode the buffer was opened with.
  AccessMode access_mode() const { return access_mode_; }

  // Writes `frame_bytes` of contiguous pixel data into the buffer at
  // `frame_index * frame_bytes`.
  absl::Status WriteFrame(size_t frame_index, const uint8_t* src,
                          size_t frame_bytes);

  // Reads `frame_bytes` of contiguous pixel data from the buffer at
  // `frame_index * frame_bytes` into `dest`.
  absl::Status ReadFrame(size_t frame_index, uint8_t* dest,
                         size_t frame_bytes) const;

 private:
  ShmBuffer(std::string name, uint8_t* data, size_t size,
            AccessMode access_mode);

  const std::string name_;
  // TODO: If zero-copy access (e.g. direct sws_scale into/out of SHM) is needed
  // later, expose bounds-checked absl::Span<const uint8_t> / absl::Span<uint8_t>
  // frame slices instead of raw base pointers.
  uint8_t* const data_;
  const size_t size_;
  // Checked in WriteFrame() to return PermissionDeniedError before memcpy
  // faults on PROT_READ pages when opened with AccessMode::kReadOnly.
  const AccessMode access_mode_;
};

}  // namespace viduce::engine::interpolate
