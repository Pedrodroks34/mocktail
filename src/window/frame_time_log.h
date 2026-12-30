#ifndef MOCKTAIL_WINDOW_FRAME_TIME_LOG_H_
#define MOCKTAIL_WINDOW_FRAME_TIME_LOG_H_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace mocktail {
namespace window {

// Writes "monotonic_ns,event" lines from its own thread. Record never blocks
// or allocates: an entry that finds the buffer full or busy is counted and
// written as "dropped,<total>".
class FrameTimeLog final {
 public:
  explicit FrameTimeLog(std::FILE* file, std::size_t capacity = 1U << 16);
  ~FrameTimeLog();

  FrameTimeLog(const FrameTimeLog&) = delete;
  FrameTimeLog& operator=(const FrameTimeLog&) = delete;

  // event must be a string literal.
  void Record(const char* event, std::uint64_t now_ns);
  void Flush();

 private:
  struct Entry {
    std::uint64_t now_ns;
    const char* event;
  };

  void Run();

  std::FILE* const file_;
  const std::size_t capacity_;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::vector<Entry> pending_;
  bool stopping_ = false;
  std::atomic<std::uint64_t> dropped_{0};
  std::mutex write_mutex_;
  std::vector<Entry> writing_;
  std::uint64_t reported_drops_ = 0;
  std::thread writer_;
};

// Records into the file named by MOCKTAIL_FRAME_TIMES. Does nothing without it.
void RecordFrameEvent(const char* event);

}  // namespace window
}  // namespace mocktail

#endif  // MOCKTAIL_WINDOW_FRAME_TIME_LOG_H_
