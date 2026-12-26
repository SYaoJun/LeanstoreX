#include "leanstore/coro/coro_io.hpp"

#include "leanstore/base/log.hpp"
#include "leanstore/coro/coro_executor.hpp"
#include "leanstore/coro/coroutine.hpp"

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <unistd.h>
#else
#include <libaio.h>
#endif

namespace leanstore {

#if defined(__APPLE__)

void CoroIo::ExecuteAppleReq(const AppleIoReq& req) {
  ssize_t res = 0;
  const char* op_name = "pread";
  if (req.op_ == AppleIoReq::Op::kRead) {
    do {
      res = ::pread(req.fd_, req.buf_, req.count_, static_cast<off_t>(req.offset_));
    } while (res < 0 && errno == EINTR);
  } else if (req.op_ == AppleIoReq::Op::kWrite) {
    op_name = "pwrite";
    do {
      res = ::pwrite(req.fd_, req.buf_, req.count_, static_cast<off_t>(req.offset_));
    } while (res < 0 && errno == EINTR);
  } else {
    op_name = "fsync";
    res = ::fsync(req.fd_);
  }
  if (res < 0) {
    Log::Fatal("Failed to execute {} request, error={}", op_name, strerror(errno));
  }
}

void CoroIo::AppleWorkerMain() {
  while (true) {
    AppleIoReq req;
    {
      std::unique_lock<std::mutex> lock(apple_mu_);
      apple_cv_.wait(lock, [this]() { return apple_stop_ || !apple_pending_.empty(); });
      if (apple_pending_.empty()) {
        if (apple_stop_) {
          return;
        }
        continue;
      }
      req = apple_pending_.front();
      apple_pending_.pop_front();
    }

    ExecuteAppleReq(req);

    {
      std::lock_guard<std::mutex> lock(apple_mu_);
      apple_completed_.push_back(req.coro_);
    }
  }
}

void CoroIo::Read(int32_t fd, void* buf, size_t count, uint64_t offset) {
  Coroutine* self = CoroExecutor::CurrentCoro();
  assert(self != nullptr && "CoroIo::Read() should be called from a coroutine");
  assert((reinterpret_cast<uint64_t>(buf) & (512 - 1)) == 0 &&
         "Buffer must be aligned to 512 bytes for O_DIRECT");
  assert((count & (512 - 1)) == 0 && "Count must be a multiple of 512 bytes for O_DIRECT");
  assert((offset & (512 - 1)) == 0 && "Offset must be a multiple of 512 bytes for O_DIRECT");

  {
    std::lock_guard<std::mutex> lock(apple_mu_);
    apple_pending_.push_back(AppleIoReq{AppleIoReq::Op::kRead, fd, buf, count, offset, self});
  }
  apple_cv_.notify_one();
  num_reqs_++;

  // yield the coroutine, execution will resume when the IO is complete
  self->IncWaitingIoReqs();
  self->Yield(CoroState::kWaitingIo);
}

void CoroIo::Write(int32_t fd, const void* buf, size_t count, uint64_t offset) {
  Coroutine* self = CoroExecutor::CurrentCoro();
  assert(self != nullptr && "CoroIo::Write() should be called from a coroutine");
  assert((reinterpret_cast<uint64_t>(buf) & (512 - 1)) == 0 &&
         "Buffer must be aligned to 512 bytes for O_DIRECT");
  assert((count & (512 - 1)) == 0 && "Count must be a multiple of 512 bytes for O_DIRECT");
  assert((offset & (512 - 1)) == 0 && "Offset must be a multiple of 512 bytes for O_DIRECT");

  {
    std::lock_guard<std::mutex> lock(apple_mu_);
    apple_pending_.push_back(
        AppleIoReq{AppleIoReq::Op::kWrite, fd, const_cast<void*>(buf), count, offset, self});
  }
  apple_cv_.notify_one();
  num_reqs_++;

  // yield the coroutine, execution will resume when the IO is complete
  self->IncWaitingIoReqs();
  self->Yield(CoroState::kWaitingIo);
}

void CoroIo::Fsync(int32_t fd) {
  Coroutine* self = CoroExecutor::CurrentCoro();
  assert(self != nullptr && "CoroIo::Fsync() should be called from a coroutine");

  {
    std::lock_guard<std::mutex> lock(apple_mu_);
    apple_pending_.push_back(AppleIoReq{AppleIoReq::Op::kFsync, fd, nullptr, 0, 0, self});
  }
  apple_cv_.notify_one();
  num_reqs_++;

  // yield the coroutine, execution will resume when the fsync is complete
  self->IncWaitingIoReqs();
  self->Yield(CoroState::kWaitingIo);
}

void CoroIo::Poll() {
  assert(CoroExecutor::CurrentCoro() != nullptr &&
         "CoroIo::Poll() should be called from a coroutine");

  if (num_reqs_ == 0) {
    return;
  }

  std::vector<void*> completed;
  {
    std::lock_guard<std::mutex> lock(apple_mu_);
    completed.swap(apple_completed_);
  }

  for (void* coro : completed) {
    static_cast<Coroutine*>(coro)->DecWaitingIoReqs();
  }
  num_reqs_ -= completed.size();
}

#else

void CoroIo::Read(int32_t fd, void* buf, size_t count, uint64_t offset) {
  Coroutine* self = CoroExecutor::CurrentCoro();
  assert(self != nullptr && "CoroIo::Read() should be called from a coroutine");
  assert((reinterpret_cast<uint64_t>(buf) & (512 - 1)) == 0 &&
         "Buffer must be aligned to 512 bytes for O_DIRECT");
  assert((count & (512 - 1)) == 0 && "Count must be a multiple of 512 bytes for O_DIRECT");
  assert((offset & (512 - 1)) == 0 && "Offset must be a multiple of 512 bytes for O_DIRECT");

  // prepare the iocb for asynchronous read
  struct iocb* cb = new iocb();
  io_prep_pread(cb, fd, buf, count, offset);
  cb->data = self;

  // submit the iocb to the aio context
  int ret = io_submit(aio_ctx_, 1, &cb);
  if (ret < 0) {
    Log::Fatal("Failed to submit aio request, error={}", strerror(errno));
    delete cb;
    throw std::runtime_error("aio_submit failed");
  }
  num_reqs_++;

  // yield the coroutine, execution will resume when the IO is complete
  self->IncWaitingIoReqs();
  self->Yield(CoroState::kWaitingIo);

  // clean up after the coroutine resumes
  delete cb;
}

void CoroIo::Write(int32_t fd, const void* buf, size_t count, uint64_t offset) {
  Coroutine* self = CoroExecutor::CurrentCoro();
  assert(self != nullptr && "CoroIo::Write() should be called from a coroutine");
  assert((reinterpret_cast<uint64_t>(buf) & (512 - 1)) == 0 &&
         "Buffer must be aligned to 512 bytes for O_DIRECT");
  assert((count & (512 - 1)) == 0 && "Count must be a multiple of 512 bytes for O_DIRECT");
  assert((offset & (512 - 1)) == 0 && "Offset must be a multiple of 512 bytes for O_DIRECT");

  // prepare the iocb for asynchronous write
  struct iocb* cb = new iocb();
  io_prep_pwrite(cb, fd, const_cast<void*>(buf), count, offset);
  cb->data = self;

  // submit the iocb to the aio context
  int ret = io_submit(aio_ctx_, 1, &cb);
  if (ret < 0) {
    Log::Fatal("Failed to submit aio request, error={}", strerror(errno));
    delete cb;
    throw std::runtime_error("aio_submit failed");
  }
  num_reqs_++;

  // yield the coroutine, execution will resume when the IO is complete
  self->IncWaitingIoReqs();
  self->Yield(CoroState::kWaitingIo);

  // clean up after the coroutine resumes
  delete cb;
}

void CoroIo::Fsync(int32_t fd) {
  Coroutine* self = CoroExecutor::CurrentCoro();
  assert(self != nullptr && "CoroIo::Fsync() should be called from a coroutine");

  // prepare the iocb for fsync
  struct iocb* cb = new iocb();
  io_prep_fsync(cb, fd);
  cb->data = self;

  // submit the iocb to the aio context
  int ret = io_submit(aio_ctx_, 1, &cb);
  if (ret < 0) {
    Log::Fatal("Failed to submit aio request, error={}", strerror(errno));
    delete cb;
    throw std::runtime_error("aio_submit failed");
  }
  num_reqs_++;

  // yield the coroutine, execution will resume when the fsync is complete
  self->IncWaitingIoReqs();
  self->Yield(CoroState::kWaitingIo);

  // clean up after the coroutine resumes
  delete cb;
}

void CoroIo::Poll() {
  assert(CoroExecutor::CurrentCoro() != nullptr &&
         "CoroIo::Poll() should be called from a coroutine");

  // skip if there are no pending requests
  if (num_reqs_ == 0) {
    return;
  }

  // poll for completed IO requests
  timespec timeout{.tv_sec = 0, .tv_nsec = 0};
  int completed_reqs = io_getevents(aio_ctx_, 1, num_reqs_, &io_events_[0], &timeout);

  // change coroutine state to running for each completed request
  for (int i = 0; i < completed_reqs; i++) {
    Coroutine* coro = static_cast<Coroutine*>(io_events_[i].data);
    assert(coro != nullptr && "CoroIo: Completed IO event has no associated coroutine");
    coro->DecWaitingIoReqs();
  }

  // reduce the number of pending requests
  num_reqs_ -= completed_reqs;
}

#endif

void CoroRead(int32_t fd, void* buf, size_t count, uint64_t offset) {
  CoroExecutor::CurrentCoroIo()->Read(fd, buf, count, offset);
}

void CoroWrite(int32_t fd, const void* buf, size_t count, uint64_t offset) {
  CoroExecutor::CurrentCoroIo()->Write(fd, buf, count, offset);
}

void CoroFsync(int32_t fd) {
  CoroExecutor::CurrentCoroIo()->Fsync(fd);
}

} // namespace leanstore
