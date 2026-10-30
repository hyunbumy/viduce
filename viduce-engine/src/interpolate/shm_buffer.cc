#include "engine/interpolate/shm_buffer.h"

#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_format.h"

namespace viduce::engine::interpolate {

namespace {

absl::Status ValidateShmName(std::string_view name) {
  if (name.size() > NAME_MAX) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Invalid shared memory name: length (%zu) exceeds NAME_MAX (%d)",
        name.size(), NAME_MAX));
  }
  if (name.find('\0') != std::string_view::npos) {
    return absl::InvalidArgumentError(
        "Invalid shared memory name: must not contain embedded NUL bytes");
  }
  if (name.size() < 2 || name.front() != '/') {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Invalid shared memory name '%s': must start with '/' followed by at "
        "least one character",
        name));
  }
  if (name.find('/', 1) != std::string_view::npos) {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Invalid shared memory name '%s': must not contain additional '/' "
        "characters",
        name));
  }
  if (name == "/." || name == "/..") {
    return absl::InvalidArgumentError(absl::StrFormat(
        "Invalid shared memory name '%s': reserved directory name", name));
  }
  return absl::OkStatus();
}

absl::Status MakeErrnoStatus(int err, std::string_view action,
                             std::string_view name) {
  return absl::ErrnoToStatus(
      err, absl::StrFormat("Failed to %s '%s'", action, name));
}

absl::StatusOr<size_t> ComputeFrameOffset(size_t frame_index,
                                          size_t frame_bytes,
                                          size_t buffer_size) {
  if (frame_bytes == 0) {
    return absl::InvalidArgumentError("frame_bytes must be positive");
  }
  if (frame_bytes > buffer_size ||
      frame_index > (buffer_size - frame_bytes) / frame_bytes) {
    return absl::OutOfRangeError(absl::StrFormat(
        "Frame out of range: frame_index (%zu) * frame_bytes (%zu) + "
        "frame_bytes exceeds buffer size (%zu)",
        frame_index, frame_bytes, buffer_size));
  }
  return frame_index * frame_bytes;
}

}  // namespace

absl::StatusOr<std::unique_ptr<ShmBuffer>> ShmBuffer::Open(
    std::string_view name, size_t min_size, AccessMode access_mode) {
  if (absl::Status status = ValidateShmName(name); !status.ok()) {
    return status;
  }

  std::string shm_name(name);
  const bool read_only = (access_mode == AccessMode::kReadOnly);
  int flags = read_only ? O_RDONLY : O_RDWR;
  int fd = ::shm_open(shm_name.c_str(), flags, 0);
  if (fd < 0) {
    return MakeErrnoStatus(errno, "open shared memory", shm_name);
  }
  absl::Cleanup close_fd = [fd] { ::close(fd); };

  struct stat sb;
  if (::fstat(fd, &sb) < 0) {
    return MakeErrnoStatus(errno, "stat shared memory", shm_name);
  }
  if (sb.st_size <= 0) {
    return absl::FailedPreconditionError(absl::StrFormat(
        "Shared memory segment '%s' has non-positive size (%lld); cannot map",
        shm_name, static_cast<long long>(sb.st_size)));
  }

  static_assert(sizeof(size_t) >= sizeof(off_t),
                "Expected size_t to cover off_t");
  size_t actual_size = static_cast<size_t>(sb.st_size);
  if (actual_size < min_size) {
    return absl::FailedPreconditionError(absl::StrFormat(
        "Shared memory segment '%s' size (%zu bytes) is smaller than requested "
        "min_size (%zu bytes)",
        shm_name, actual_size, min_size));
  }

  int prot = PROT_READ;
  if (!read_only) {
    prot |= PROT_WRITE;
  }

  void* addr = ::mmap(nullptr, actual_size, prot, MAP_SHARED, fd, 0);
  if (addr == MAP_FAILED) {
    return MakeErrnoStatus(errno, "mmap shared memory", shm_name);
  }

  return std::unique_ptr<ShmBuffer>(new ShmBuffer(
      std::move(shm_name), static_cast<uint8_t*>(addr), actual_size,
      access_mode));
}

ShmBuffer::ShmBuffer(std::string name, uint8_t* data, size_t size,
                     AccessMode access_mode)
    : name_(std::move(name)),
      data_(data),
      size_(size),
      access_mode_(access_mode) {}

ShmBuffer::~ShmBuffer() {
  if (data_ != nullptr) {
    ::munmap(data_, size_);
  }
}

absl::Status ShmBuffer::WriteFrame(size_t frame_index, const uint8_t* src,
                                   size_t frame_bytes) {
  // Check before memcpy so read-only buffers return an error status instead of
  // triggering SIGSEGV on PROT_READ pages.
  if (access_mode_ == AccessMode::kReadOnly) {
    return absl::PermissionDeniedError(
        absl::StrFormat("Cannot write to read-only ShmBuffer '%s'", name_));
  }
  if (src == nullptr) {
    return absl::InvalidArgumentError("Source frame pointer is null");
  }

  absl::StatusOr<size_t> offset =
      ComputeFrameOffset(frame_index, frame_bytes, size_);
  if (!offset.ok()) {
    return offset.status();
  }

  std::memcpy(data_ + *offset, src, frame_bytes);
  return absl::OkStatus();
}

absl::Status ShmBuffer::ReadFrame(size_t frame_index, uint8_t* dest,
                                  size_t frame_bytes) const {
  if (dest == nullptr) {
    return absl::InvalidArgumentError("Destination frame pointer is null");
  }

  absl::StatusOr<size_t> offset =
      ComputeFrameOffset(frame_index, frame_bytes, size_);
  if (!offset.ok()) {
    return offset.status();
  }

  std::memcpy(dest, data_ + *offset, frame_bytes);
  return absl::OkStatus();
}

}  // namespace viduce::engine::interpolate
