#ifndef MOCKTAIL_GRAPHICS_ETC2_BC7_CACHE_H_
#define MOCKTAIL_GRAPHICS_ETC2_BC7_CACHE_H_

#include <pthread.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mocktail::graphics {

// Keeps BC7 blocks on disk under a hash of the ETC2 blocks they came from, so
// a texture is only converted once. Load and Store may run on any thread.
class Etc2Bc7Cache final {
 public:
  struct Key {
    std::uint64_t low = 0;
    std::uint64_t high = 0;
    bool operator==(const Key& other) const {
      return low == other.low && high == other.high;
    }
  };

  // Null when the file cannot be used, for instance because another process
  // has it open. A file that is nearly max_bytes long starts over.
  static std::unique_ptr<Etc2Bc7Cache> Open(const std::string& path,
                                            std::uint64_t max_bytes);
  // Finishes the writes that are still waiting.
  ~Etc2Bc7Cache();

  Etc2Bc7Cache(const Etc2Bc7Cache&) = delete;
  Etc2Bc7Cache& operator=(const Etc2Bc7Cache&) = delete;

  static Key Hash(const std::uint8_t* data, std::size_t bytes);

  // May leave partial data in destination when it returns false.
  bool Load(const Key& key, std::uint8_t* destination, std::size_t bytes);
  // Copies the blocks and writes them later.
  void Store(const Key& key, const std::uint8_t* blocks, std::size_t bytes);

 private:
  struct KeyHash {
    std::size_t operator()(const Key& key) const { return key.low; }
  };
  struct Entry {
    std::uint64_t offset = 0;
    std::uint32_t bytes = 0;
    std::uint64_t checksum = 0;
  };
  struct Write {
    Key key;
    std::vector<std::uint8_t> blocks;
  };

  Etc2Bc7Cache(int file, std::uint64_t max_bytes);
  static void* RunWriter(void* cache);
  void ReadIndex();
  bool Append(const Write& write);

  const int file_;
  const std::uint64_t max_bytes_;
  std::uint64_t end_ = 0;  // Only for the writer.

  std::shared_mutex entries_mutex_;
  std::unordered_map<Key, Entry, KeyHash> entries_;

  std::mutex writes_mutex_;
  std::condition_variable writes_ready_;
  std::deque<Write> writes_;
  std::size_t waiting_bytes_ = 0;
  bool stopping_ = false;
  bool full_ = false;
  pthread_t writer_{};
};

}  // namespace mocktail::graphics

#endif  // MOCKTAIL_GRAPHICS_ETC2_BC7_CACHE_H_
