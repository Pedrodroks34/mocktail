#include "window/frame_time_log.h"

#include <chrono>
#include <cstdlib>

namespace mocktail {
namespace window {

FrameTimeLog::FrameTimeLog(std::FILE* file, std::size_t capacity)
    : file_(file), capacity_(capacity) {
  pending_.reserve(capacity_);
  writing_.reserve(capacity_);
  std::fputs("monotonic_ns,event\n", file_);
  writer_ = std::thread(&FrameTimeLog::Run, this);
}

FrameTimeLog::~FrameTimeLog() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  wake_.notify_all();
  writer_.join();
  Flush();
  std::fclose(file_);
}

void FrameTimeLog::Record(const char* event, std::uint64_t now_ns) {
  std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock() || pending_.size() == capacity_) {
    dropped_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  pending_.push_back({now_ns, event});
}

void FrameTimeLog::Flush() {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    writing_.swap(pending_);
  }
  for (const Entry& entry : writing_) {
    std::fprintf(file_, "%llu,%s\n",
                 static_cast<unsigned long long>(entry.now_ns), entry.event);
  }
  writing_.clear();
  const std::uint64_t dropped = dropped_.load(std::memory_order_relaxed);
  if (dropped != reported_drops_) {
    std::fprintf(file_, "dropped,%llu\n",
                 static_cast<unsigned long long>(dropped));
    reported_drops_ = dropped;
  }
  std::fflush(file_);
}

void FrameTimeLog::Run() {
  std::unique_lock<std::mutex> lock(mutex_);
  while (!stopping_) {
    wake_.wait_for(lock, std::chrono::seconds(1));
    lock.unlock();
    Flush();
    lock.lock();
  }
}

void RecordFrameEvent(const char* event) {
  static FrameTimeLog* const log = []() -> FrameTimeLog* {
    const char* path = std::getenv("MOCKTAIL_FRAME_TIMES");
    if (path == nullptr || path[0] == '\0') {
      return nullptr;
    }
    std::FILE* file = std::fopen(path, "we");
    if (file == nullptr) {
      std::perror("  [perf] cannot open MOCKTAIL_FRAME_TIMES");
      return nullptr;
    }
    // Never destroyed: the render thread can outlive static destructors. The
    // writer flushes once a second.
    return new FrameTimeLog(file);
  }();
  if (log == nullptr) {
    return;
  }
  log->Record(event,
              static_cast<std::uint64_t>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count()));
}

}  // namespace window
}  // namespace mocktail
