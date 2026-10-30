#pragma once

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>

#include "gtest/gtest.h"

namespace viduce::engine::interpolate::testing {

// RAII test helper that creates a POSIX shared memory segment in /dev/shm
// (simulating the Python VFI server) and unlinks it on destruction.
class ScopedTestShm {
 public:
  ScopedTestShm(std::string_view name, size_t size) : name_(name) {
    ::shm_unlink(name_.c_str());
    int fd = ::shm_open(name_.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
      ADD_FAILURE() << "shm_open(" << name_ << "): " << std::strerror(errno);
      return;
    }
    created_ = true;
    int rc = ::ftruncate(fd, static_cast<off_t>(size));
    int err = errno;
    ::close(fd);
    EXPECT_EQ(rc, 0) << "ftruncate(" << name_ << ", " << size
                     << "): " << std::strerror(err);
  }

  ~ScopedTestShm() {
    if (created_) {
      ::shm_unlink(name_.c_str());
    }
  }

  ScopedTestShm(const ScopedTestShm&) = delete;
  ScopedTestShm& operator=(const ScopedTestShm&) = delete;
  ScopedTestShm(ScopedTestShm&&) = delete;
  ScopedTestShm& operator=(ScopedTestShm&&) = delete;

 private:
  std::string name_;
  bool created_ = false;
};

}  // namespace viduce::engine::interpolate::testing
