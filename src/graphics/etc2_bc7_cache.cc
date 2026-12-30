#include "mocktail/graphics/etc2_bc7_cache.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cstring>
#include <utility>

namespace mocktail::graphics {
namespace {

// Change the number whenever the encoder gives different blocks.
constexpr char kFileMagic[16] = "mocktail-bc7-1\n";
constexpr std::uint32_t kRecordMagic = 0x37434242;
constexpr std::size_t kMaxWaitingBytes = 64U << 20;

struct RecordHeader {
  std::uint32_t magic = kRecordMagic;
  std::uint32_t bytes = 0;
  Etc2Bc7Cache::Key key;
  std::uint64_t checksum = 0;
};
static_assert(sizeof(RecordHeader) == 32);

std::uint64_t Mix(std::uint64_t value) {
  value *= 0x9e3779b97f4a7c15ULL;
  return value ^ (value >> 29);
}

bool ReadAll(int file, void* data, std::size_t bytes, std::uint64_t offset) {
  auto* out = static_cast<std::uint8_t*>(data);
  while (bytes > 0) {
    const ssize_t count = pread(file, out, bytes, static_cast<off_t>(offset));
    if (count <= 0) {
      return false;
    }
    out += count;
    offset += static_cast<std::uint64_t>(count);
    bytes -= static_cast<std::size_t>(count);
  }
  return true;
}

}  // namespace

Etc2Bc7Cache::Key Etc2Bc7Cache::Hash(const std::uint8_t* data,
                                     std::size_t bytes) {
  std::uint64_t lanes[4] = {bytes, 1, 2, 3};
  std::size_t at = 0;
  for (; at + 32 <= bytes; at += 32) {
    std::uint64_t words[4];
    std::memcpy(words, data + at, sizeof(words));
    for (int lane = 0; lane < 4; ++lane) {
      lanes[lane] = Mix(lanes[lane] ^ words[lane]);
    }
  }
  for (; at < bytes; at += 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, data + at, bytes - at < 8 ? bytes - at : 8);
    lanes[0] = Mix(lanes[0] ^ word);
  }
  Key key;
  key.low = Mix(Mix(Mix(Mix(lanes[0]) ^ lanes[1]) ^ lanes[2]) ^ lanes[3]);
  key.high = Mix(Mix(Mix(Mix(lanes[3]) ^ lanes[2]) ^ lanes[1]) ^ lanes[0]);
  return key;
}

std::unique_ptr<Etc2Bc7Cache> Etc2Bc7Cache::Open(const std::string& path,
                                                 std::uint64_t max_bytes) {
  const int file = open(path.c_str(),
                        O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (file < 0) {
    return nullptr;
  }
  struct stat status {};
  if (fstat(file, &status) != 0 || !S_ISREG(status.st_mode) ||
      flock(file, LOCK_EX | LOCK_NB) != 0) {
    close(file);
    return nullptr;
  }
  std::unique_ptr<Etc2Bc7Cache> cache(new Etc2Bc7Cache(file, max_bytes));
  if (pthread_create(&cache->writer_, nullptr, RunWriter, cache.get()) != 0) {
    cache->writer_ = {};
    return nullptr;
  }
  return cache;
}

Etc2Bc7Cache::Etc2Bc7Cache(int file, std::uint64_t max_bytes)
    : file_(file), max_bytes_(max_bytes) {}

Etc2Bc7Cache::~Etc2Bc7Cache() {
  if (writer_ != pthread_t{}) {
    {
      std::lock_guard<std::mutex> lock(writes_mutex_);
      stopping_ = true;
    }
    writes_ready_.notify_one();
    pthread_join(writer_, nullptr);
  }
  close(file_);
}

bool Etc2Bc7Cache::Load(const Key& key, std::uint8_t* destination,
                        std::size_t bytes) {
  Entry entry;
  {
    std::shared_lock<std::shared_mutex> lock(entries_mutex_);
    const auto found = entries_.find(key);
    if (found == entries_.end() || found->second.bytes != bytes) {
      return false;
    }
    entry = found->second;
  }
  if (ReadAll(file_, destination, bytes, entry.offset) &&
      Hash(destination, bytes).low == entry.checksum) {
    return true;
  }
  // Damaged on disk. Forget it, so it is stored again.
  std::unique_lock<std::shared_mutex> lock(entries_mutex_);
  entries_.erase(key);
  return false;
}

void Etc2Bc7Cache::Store(const Key& key, const std::uint8_t* blocks,
                         std::size_t bytes) {
  {
    std::lock_guard<std::mutex> lock(writes_mutex_);
    if (full_ || waiting_bytes_ + bytes > kMaxWaitingBytes) {
      return;
    }
    waiting_bytes_ += bytes;
  }
  Write write{key, {blocks, blocks + bytes}};
  {
    std::lock_guard<std::mutex> lock(writes_mutex_);
    writes_.push_back(std::move(write));
  }
  writes_ready_.notify_one();
}

void* Etc2Bc7Cache::RunWriter(void* context) {
  auto* const cache = static_cast<Etc2Bc7Cache*>(context);
  cache->ReadIndex();
  std::unique_lock<std::mutex> lock(cache->writes_mutex_);
  for (;;) {
    cache->writes_ready_.wait(
        lock, [cache] { return cache->stopping_ || !cache->writes_.empty(); });
    if (cache->writes_.empty()) {
      return nullptr;
    }
    const Write write = std::move(cache->writes_.front());
    cache->writes_.pop_front();
    lock.unlock();
    const bool appended = cache->Append(write);
    lock.lock();
    cache->waiting_bytes_ -= write.blocks.size();
    cache->full_ = cache->full_ || !appended;
  }
}

void Etc2Bc7Cache::ReadIndex() {
  struct stat status {};
  const std::uint64_t size =
      fstat(file_, &status) == 0 ? static_cast<std::uint64_t>(status.st_size)
                                 : 0;
  char magic[sizeof(kFileMagic)] = {};
  end_ = sizeof(kFileMagic);
  // shortcut: drops every texture at once, keep the recent ones if players
  // notice the slower load after it.
  if (size >= max_bytes_ - max_bytes_ / 8 || !ReadAll(file_, magic, sizeof(magic), 0) ||
      std::memcmp(magic, kFileMagic, sizeof(magic)) != 0) {
    if (ftruncate(file_, 0) != 0 ||
        pwrite(file_, kFileMagic, sizeof(kFileMagic), 0) !=
            static_cast<ssize_t>(sizeof(kFileMagic))) {
      std::lock_guard<std::mutex> lock(writes_mutex_);
      full_ = true;
    }
    return;
  }
  std::unordered_map<Key, Entry, KeyHash> entries;
  RecordHeader header;
  while (ReadAll(file_, &header, sizeof(header), end_) &&
         header.magic == kRecordMagic &&
         header.bytes <= size - end_ - sizeof(header)) {
    const std::uint64_t offset = end_ + sizeof(header);
    entries[header.key] = {offset, header.bytes, header.checksum};
    end_ = offset + header.bytes;
  }
  if (end_ < size && ftruncate(file_, static_cast<off_t>(end_)) != 0) {
    std::lock_guard<std::mutex> lock(writes_mutex_);
    full_ = true;
  }
  std::unique_lock<std::shared_mutex> lock(entries_mutex_);
  entries_ = std::move(entries);
}

bool Etc2Bc7Cache::Append(const Write& write) {
  RecordHeader header;
  header.bytes = static_cast<std::uint32_t>(write.blocks.size());
  header.key = write.key;
  header.checksum = Hash(write.blocks.data(), write.blocks.size()).low;
  const std::uint64_t total = sizeof(header) + write.blocks.size();
  const Entry entry{end_ + sizeof(header), header.bytes, header.checksum};
  {
    std::shared_lock<std::shared_mutex> lock(entries_mutex_);
    // The same texture can be waiting twice.
    if (entries_.count(write.key) != 0) {
      return true;
    }
  }
  if (end_ + total > max_bytes_) {
    return false;
  }
  iovec parts[2] = {
      {&header, sizeof(header)},
      {const_cast<std::uint8_t*>(write.blocks.data()), write.blocks.size()}};
  if (pwritev(file_, parts, 2, static_cast<off_t>(end_)) !=
      static_cast<ssize_t>(total)) {
    return false;
  }
  end_ += total;
  std::unique_lock<std::shared_mutex> lock(entries_mutex_);
  entries_[write.key] = entry;
  return true;
}

}  // namespace mocktail::graphics
