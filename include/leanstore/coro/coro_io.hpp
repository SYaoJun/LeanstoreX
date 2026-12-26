#pragma once

#include "leanstore/base/log.hpp"
#include "leanstore/utils/scoped_timer.hpp"

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <expected>
#include <vector>

#include <fcntl.h>
#if defined(__APPLE__)
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#else
#include <libaio.h>
#endif

namespace leanstore {

extern void CoroRead(int32_t fd, void* buf, size_t count, uint64_t offset);
extern void CoroWrite(int32_t fd, const void* buf, size_t count, uint64_t offset);
extern void CoroFsync(int32_t fd);

class CoroIo {
public:
  explicit CoroIo(uint64_t max_batch_size)
      : max_reqs_(max_batch_size),
        num_reqs_(0)
#if !defined(__APPLE__)
        ,
        io_events_(max_batch_size)
#endif
  {
    ScopedTimer timer([this](double elapsed_ms) {
      Log::Info("CoroIo created, max_reqs={}, elapsed={}ms", max_reqs_, elapsed_ms);
    });

#if defined(__APPLE__)
    apple_worker_ = std::thread([this]() { AppleWorkerMain(); });
#else
    std::memset(&aio_ctx_, 0, sizeof(aio_ctx_));
    auto ret = io_setup(max_reqs_, &aio_ctx_);
    if (ret < 0) {
      Log::Fatal("io_setup failed, error={}", ret);
    }
#endif
  }

  ~CoroIo() {
    ScopedTimer timer([](double elapsed_ms) {
      // Log the elapsed time for deinitialization
      Log::Info("CoroIo destroyed, elapsed={}ms", elapsed_ms);
    });

#if defined(__APPLE__)
    {
      std::lock_guard<std::mutex> lock(apple_mu_);
      apple_stop_ = true;
    }
    apple_cv_.notify_all();
    if (apple_worker_.joinable()) {
      apple_worker_.join();
    }
#else
    auto ret = io_destroy(aio_ctx_);
    if (ret < 0) {
      Log::Fatal("io_destroy failed, error={}", ret);
    }
#endif
  }

  /// Read data from a file descriptor asynchronously.
  /// The coroutine will yield until the read operation is complete.
  void Read(int32_t fd, void* buf, size_t count, uint64_t offset);

  /// Write data to a file descriptor asynchronously.
  /// The coroutine will yield until the write operation is complete.
  void Write(int32_t fd, const void* buf, size_t count, uint64_t offset);

  /// Synchronously flush the file descriptor to disk.
  ///
  /// The coroutine will yield until the fsync operation is complete. This is
  /// necessary to ensure that all data written to the file descriptor is safely
  /// stored on disk.
  void Fsync(int32_t fd);

  /// Poll for completed IO requests.
  ///
  /// It will change the state of the coroutines that have completed IO to
  /// running, after that the coroutine can be resumed in the next round of
  /// scheduling.
  ///
  /// This should be called periodically to check for completed IO operations
  /// during Coroutine scheduling in the current thread.
  void Poll();

private:
  size_t max_reqs_;
  size_t num_reqs_;
#if defined(__APPLE__)
  struct AppleIoReq {
    enum class Op { kRead, kWrite, kFsync } op_;
    int32_t fd_;
    void* buf_;
    size_t count_;
    uint64_t offset_;
    void* coro_;
  };

  void AppleWorkerMain();
  void ExecuteAppleReq(const AppleIoReq& req);

  std::mutex apple_mu_;
  std::condition_variable apple_cv_;
  std::thread apple_worker_;
  std::deque<AppleIoReq> apple_pending_;
  std::vector<void*> apple_completed_;
  bool apple_stop_ = false;
#else
  io_context_t aio_ctx_;
  std::vector<io_event> io_events_;
#endif
};

} // namespace leanstore