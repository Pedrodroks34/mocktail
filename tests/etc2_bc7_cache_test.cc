#include "mocktail/graphics/etc2_bc7_cache.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "mocktail/graphics/etc2_decoder.h"

namespace mocktail::graphics {
namespace {

constexpr std::uint64_t kMaxBytes = 64U << 20;
constexpr std::uint32_t kSize = 256;
constexpr std::size_t kBlocks = kSize / 4 * (kSize / 4);

class Etc2Bc7CacheTest : public testing::Test {
 protected:
  void SetUp() override {
    std::string name =
        (std::filesystem::temp_directory_path() / "bc7-cache-XXXXXX").string();
    ASSERT_NE(mkdtemp(name.data()), nullptr);
    directory_ = name;
    path_ = directory_ / "textures.bin";
  }
  void TearDown() override { std::filesystem::remove_all(directory_); }

  std::unique_ptr<Etc2Bc7Cache> Open(std::uint64_t max_bytes = kMaxBytes) {
    return Etc2Bc7Cache::Open(path_.string(), max_bytes);
  }

  // The index is read in the background.
  static bool LoadSoon(Etc2Bc7Cache* cache, const Etc2Bc7Cache::Key& key,
                       std::vector<std::uint8_t>* out) {
    for (int attempt = 0; attempt < 500; ++attempt) {
      if (cache->Load(key, out->data(), out->size())) return true;
      usleep(1000);
    }
    return false;
  }

  std::filesystem::path directory_;
  std::filesystem::path path_;
};

std::vector<std::uint8_t> Bytes(std::size_t count, unsigned seed) {
  std::mt19937 random(seed);
  std::vector<std::uint8_t> bytes(count);
  for (auto& byte : bytes) byte = static_cast<std::uint8_t>(random());
  return bytes;
}

TEST_F(Etc2Bc7CacheTest, ReturnsWhatAnEarlierSessionStored) {
  const auto blocks = Bytes(4096, 1);
  const auto key = Etc2Bc7Cache::Hash(blocks.data(), 100);
  std::vector<std::uint8_t> out(blocks.size());
  {
    auto cache = Open();
    ASSERT_NE(cache, nullptr);
    EXPECT_FALSE(cache->Load(key, out.data(), out.size()));
    cache->Store(key, blocks.data(), blocks.size());
  }
  auto cache = Open();
  ASSERT_TRUE(LoadSoon(cache.get(), key, &out));
  EXPECT_EQ(out, blocks);
  EXPECT_FALSE(cache->Load(key, out.data(), out.size() - 16));
}

TEST_F(Etc2Bc7CacheTest, HashSeesEveryByteAndTheLength) {
  auto data = Bytes(77, 2);
  const auto key = Etc2Bc7Cache::Hash(data.data(), data.size());
  for (std::size_t at = 0; at < data.size(); ++at) {
    data[at] ^= 1;
    EXPECT_FALSE(Etc2Bc7Cache::Hash(data.data(), data.size()) == key) << at;
    data[at] ^= 1;
  }
  data.push_back(0);
  EXPECT_FALSE(Etc2Bc7Cache::Hash(data.data(), data.size()) == key);
}

TEST_F(Etc2Bc7CacheTest, RejectsDamagedBlocksAndStoresThemAgain) {
  const auto blocks = Bytes(4096, 3);
  const auto key = Etc2Bc7Cache::Hash(blocks.data(), blocks.size());
  Open()->Store(key, blocks.data(), blocks.size());
  {
    std::fstream file(path_, std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(-1, std::ios::end);
    file.put(static_cast<char>(blocks.back() ^ 1));
  }
  std::vector<std::uint8_t> out(blocks.size());
  {
    auto cache = Open();
    EXPECT_FALSE(LoadSoon(cache.get(), key, &out));
    cache->Store(key, blocks.data(), blocks.size());
    ASSERT_TRUE(LoadSoon(cache.get(), key, &out));
  }
  auto cache = Open();
  ASSERT_TRUE(LoadSoon(cache.get(), key, &out));
  EXPECT_EQ(out, blocks);
}

TEST_F(Etc2Bc7CacheTest, KeepsTheTexturesBeforeACutOffWrite) {
  const auto first = Bytes(4096, 4);
  const auto second = Bytes(4096, 5);
  const auto first_key = Etc2Bc7Cache::Hash(first.data(), first.size());
  const auto second_key = Etc2Bc7Cache::Hash(second.data(), second.size());
  {
    auto cache = Open();
    cache->Store(first_key, first.data(), first.size());
    cache->Store(second_key, second.data(), second.size());
  }
  std::filesystem::resize_file(path_, std::filesystem::file_size(path_) - 7);
  std::vector<std::uint8_t> out(4096);
  {
    auto cache = Open();
    ASSERT_TRUE(LoadSoon(cache.get(), first_key, &out));
    EXPECT_FALSE(cache->Load(second_key, out.data(), out.size()));
    cache->Store(second_key, second.data(), second.size());
  }
  auto cache = Open();
  ASSERT_TRUE(LoadSoon(cache.get(), second_key, &out));
  EXPECT_EQ(out, second);
}

TEST_F(Etc2Bc7CacheTest, StaysUnderTheLimitAndStartsOver) {
  constexpr std::uint64_t kLimit = 40000;
  const auto store = [this](unsigned first) {
    auto cache = Open(kLimit);
    for (unsigned seed = first; seed < first + 20; ++seed) {
      const auto blocks = Bytes(4096, seed);
      cache->Store(Etc2Bc7Cache::Hash(blocks.data(), blocks.size()),
                   blocks.data(), blocks.size());
    }
  };
  store(10);
  EXPECT_LE(std::filesystem::file_size(path_), kLimit);
  store(40);
  EXPECT_LE(std::filesystem::file_size(path_), kLimit);
  const auto blocks = Bytes(4096, 40);
  std::vector<std::uint8_t> out(blocks.size());
  auto cache = Open();
  EXPECT_TRUE(LoadSoon(
      cache.get(), Etc2Bc7Cache::Hash(blocks.data(), blocks.size()), &out));
}

TEST_F(Etc2Bc7CacheTest, ReplacesAFileItDidNotWrite) {
  std::ofstream(path_) << "something else entirely, longer than the header";
  const auto blocks = Bytes(4096, 6);
  const auto key = Etc2Bc7Cache::Hash(blocks.data(), blocks.size());
  Open()->Store(key, blocks.data(), blocks.size());
  std::vector<std::uint8_t> out(blocks.size());
  auto cache = Open();
  EXPECT_TRUE(LoadSoon(cache.get(), key, &out));
}

TEST_F(Etc2Bc7CacheTest, RefusesASecondUserAndASymlink) {
  auto cache = Open();
  ASSERT_NE(cache, nullptr);
  EXPECT_EQ(Open(), nullptr);
  const auto link = directory_ / "link";
  std::filesystem::create_symlink(directory_ / "elsewhere", link);
  EXPECT_EQ(Etc2Bc7Cache::Open(link.string(), kMaxBytes), nullptr);
}

TEST_F(Etc2Bc7CacheTest, DecodingGivesTheSameBlocksWithAndWithoutIt) {
  std::vector<std::vector<std::uint8_t>> sources;
  for (unsigned seed = 0; seed < 6; ++seed) {
    sources.push_back(Bytes(kBlocks * 8, 100 + seed % 4));
  }
  // Two with alpha that only differ in the second half.
  sources.push_back(Bytes(kBlocks * 16, 200));
  sources.push_back(sources.back());
  sources.back().back() ^= 1;
  const auto decode = [&sources](Etc2Bc7Cache* cache, std::size_t* cached) {
    std::vector<std::uint8_t> out(sources.size() * kBlocks * 16);
    std::vector<EtcDecodeJob> jobs(sources.size());
    for (std::size_t index = 0; index < jobs.size(); ++index) {
      jobs[index].format = sources[index].size() == kBlocks * 16
                               ? EtcFormat::kEtc2Rgba8
                               : EtcFormat::kEtc2Rgb8;
      jobs[index].source = sources[index].data();
      jobs[index].source_bytes = sources[index].size();
      jobs[index].width = kSize;
      jobs[index].height = kSize;
      jobs[index].destination = out.data() + index * kBlocks * 16;
      jobs[index].destination_bytes = kBlocks * 16;
      jobs[index].bc7 = true;
    }
    DecodeEtcJobs(jobs.data(), jobs.size(), 4, cache);
    *cached = 0;
    for (const EtcDecodeJob& job : jobs) {
      EXPECT_TRUE(job.ok);
      *cached += job.cached ? 1 : 0;
    }
    return out;
  };
  std::size_t cached = 0;
  const auto expected = decode(nullptr, &cached);
  EXPECT_EQ(decode(Open().get(), &cached), expected);
  EXPECT_EQ(cached, 0U);
  auto cache = Open();
  std::vector<std::uint8_t> ready(kBlocks * 16);
  ASSERT_TRUE(LoadSoon(
      cache.get(), Etc2Bc7Cache::Hash(sources[0].data(), sources[0].size()),
      &ready));
  EXPECT_EQ(decode(cache.get(), &cached), expected);
  EXPECT_EQ(cached, sources.size());
}

}  // namespace
}  // namespace mocktail::graphics
