#pragma once

#include "leanstore/base/error.hpp"
#include "leanstore/base/log.hpp"
#include "leanstore/base/result.hpp"
#include "leanstore/c/portable.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <vector>

#include <fcntl.h>
#if defined(__APPLE__)
#include <unistd.h>
#else
#include <libaio.h>
#endif

namespace leanstore::utils {

constexpr size_t kAlignment = 512;

#if defined(__APPLE__)
namespace detail {

struct AppleIoEvent {
  void* data = nullptr;
  ssize_t res = 0;
};

struct AppleIocb {
  enum class Op { kRead, kWrite, kFsync } op_ = Op::kRead;
  int32_t fd_ = -1;
  void* buf_ = nullptr;
  size_t count_ = 0;
  uint64_t offset_ = 0;
};

} // namespace detail
using Iocb = detail::AppleIocb;
using IoEvent = detail::AppleIoEvent;
#else
using Iocb = struct iocb;
using IoEvent = ::io_event;
#endif

class AsyncIo {
public:
  explicit AsyncIo(uint64_t max_batch_size)
      : max_reqs_(max_batch_size),
        num_reqs_(0),
        iocbs_(max_batch_size),
        iocb_ptrs_(max_batch_size),
        io_events_(max_batch_size) {
#if defined(__APPLE__)
    for (uint64_t i = 0; i < max_batch_size; i++) {
      iocb_ptrs_[i] = &iocbs_[i];
    }
#else
    std::memset(&aio_ctx_, 0, sizeof(aio_ctx_));
    auto ret = io_setup(max_reqs_, &aio_ctx_);
    if (ret < 0) {
      Log::Fatal("io_setup failed, error={}", ret);
    }
    for (uint64_t i = 0; i < max_batch_size; i++) {
      iocb_ptrs_[i] = &iocbs_[i];
    }
#endif
  }

  ~AsyncIo() {
#if !defined(__APPLE__)
    auto ret = io_destroy(aio_ctx_);
    if (ret < 0) {
      Log::Fatal("io_destroy failed, error={}", ret);
    }
#endif
  }

  size_t GetNumRequests() {
    return num_reqs_;
  }

  bool IsFull() {
    return num_reqs_ >= max_reqs_;
  }

  bool IsEmpty() {
    return num_reqs_ <= 0;
  }

  void PrepareRead(int32_t fd, void* buf, size_t count, uint64_t offset) {
    LEAN_DCHECK((reinterpret_cast<uint64_t>(buf) & (kAlignment - 1)) == 0);
    LEAN_DCHECK(!IsFull());
#if defined(__APPLE__)
    auto& cb = iocbs_[num_reqs_];
    cb.op_ = detail::AppleIocb::Op::kRead;
    cb.fd_ = fd;
    cb.buf_ = buf;
    cb.count_ = count;
    cb.offset_ = offset;
    iocb_ptrs_[num_reqs_] = &cb;
    num_reqs_++;
#else
    auto slot = num_reqs_++;
    io_prep_pread(&iocbs_[slot], fd, buf, count, offset);
    iocbs_[slot].data = buf;
#endif
  }

  void PrepareWrite(int32_t fd, void* buf, size_t count, uint64_t offset) {
    LEAN_DCHECK((reinterpret_cast<uint64_t>(buf) & (kAlignment - 1)) == 0);
    LEAN_DCHECK(!IsFull());
#if defined(__APPLE__)
    auto& cb = iocbs_[num_reqs_];
    cb.op_ = detail::AppleIocb::Op::kWrite;
    cb.fd_ = fd;
    cb.buf_ = buf;
    cb.count_ = count;
    cb.offset_ = offset;
    iocb_ptrs_[num_reqs_] = &cb;
    num_reqs_++;
#else
    auto slot = num_reqs_++;
    io_prep_pwrite(&iocbs_[slot], fd, buf, count, offset);
    iocbs_[slot].data = buf;
#endif
  }

  // Even for direct IO, fsync is still needed to flush file metadata.
  void PrepareFsync(int32_t fd) {
    LEAN_DCHECK(!IsFull());
#if defined(__APPLE__)
    auto& cb = iocbs_[num_reqs_];
    cb.op_ = detail::AppleIocb::Op::kFsync;
    cb.fd_ = fd;
    cb.buf_ = nullptr;
    iocb_ptrs_[num_reqs_] = &cb;
    num_reqs_++;
#else
    auto slot = num_reqs_++;
    io_prep_fsync(&iocbs_[slot], fd);
#endif
  }

  Result<uint64_t> SubmitAll() {
    if (IsEmpty()) {
      return 0;
    }
#if defined(__APPLE__)
    // macOS has no libaio: execute the batch synchronously and expose the
    // completed events with the same `data` semantics as io_getevents().
    uint64_t submitted = 0;
    for (uint64_t i = 0; i < num_reqs_; i++) {
      auto& cb = iocbs_[i];
      ssize_t res = 0;
      const char* op_name = "pread";
      if (cb.op_ == detail::AppleIocb::Op::kRead) {
        do {
          res = ::pread(cb.fd_, cb.buf_, cb.count_, static_cast<off_t>(cb.offset_));
        } while (res < 0 && errno == EINTR);
      } else if (cb.op_ == detail::AppleIocb::Op::kWrite) {
        op_name = "pwrite";
        do {
          res = ::pwrite(cb.fd_, cb.buf_, cb.count_, static_cast<off_t>(cb.offset_));
        } while (res < 0 && errno == EINTR);
      } else {
        op_name = "fsync";
        res = ::fsync(cb.fd_);
      }
      io_events_[i].data = cb.buf_;
      io_events_[i].res = res;
      if (res < 0) {
        return Error::Aio(op_name, errno, strerror(errno));
      }
      submitted++;
    }
    completed_reqs_ = submitted;
    return submitted;
#else
    int ret = io_submit(aio_ctx_, num_reqs_, &iocb_ptrs_[0]);
    if (ret < 0) {
      auto api_name =
          std::format("io_submit({}, {}, {})", (void*)&aio_ctx_, num_reqs_, (void*)&iocb_ptrs_[0]);
      return Error::Aio(api_name, -ret, strerror(-ret));
    }

    // return requests submitted
    return ret;
#endif
  }

  Result<uint64_t> WaitAll(timespec* timeout [[maybe_unused]] = nullptr) {
    if (IsEmpty()) {
      return 0;
    }
#if defined(__APPLE__)
    auto completed = completed_reqs_;
    completed_reqs_ = 0;
    num_reqs_ = 0;
    return completed;
#else
    int ret = io_getevents(aio_ctx_, num_reqs_, num_reqs_, &io_events_[0], timeout);
    if (ret < 0) {
      return Error::Aio("io_getevents", -ret, strerror(-ret));
    }

    // reset pending requests, allowing new writes
    num_reqs_ = 0;

    // return requests completed
    return ret;
#endif
  }

  const IoEvent* GetIoEvent(size_t i) const {
    return &io_events_[i];
  }

  Result<int32_t> Create4DirectIo(const char* file) {
    int flags = O_TRUNC | O_CREAT | O_RDWR | LEAN_O_DIRECT;
    auto fd = open(file, flags, 0666);
    if (fd == -1) {
      return Error::FileOpen(file, errno, strerror(errno));
    }
    return fd;
  }

private:
  size_t max_reqs_;
  size_t num_reqs_;
#if defined(__APPLE__)
  uint64_t completed_reqs_ = 0;
#else
  io_context_t aio_ctx_;
#endif
  std::vector<Iocb> iocbs_;
  std::vector<Iocb*> iocb_ptrs_;
  std::vector<IoEvent> io_events_;
};

} // namespace leanstore::utils
