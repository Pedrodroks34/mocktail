#include "mocktail/graphics/etc2_bc7_transcoder.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <utility>

#include "mocktail/graphics/etc2_decoder.h"

namespace mocktail::graphics {
namespace {

using Pixels = std::array<std::array<int, 4>, 16>;

constexpr std::uint16_t kPartitions[64] = {
    0xcccc, 0x8888, 0xeeee, 0xecc8, 0xc880, 0xfeec, 0xfec8, 0xec80,
    0xc800, 0xffec, 0xfe80, 0xe800, 0xffe8, 0xff00, 0xfff0, 0xf000,
    0xf710, 0x008e, 0x7100, 0x08ce, 0x008c, 0x7310, 0x3100, 0x8cce,
    0x088c, 0x3110, 0x6666, 0x366c, 0x17e8, 0x0ff0, 0x718e, 0x399c,
    0xaaaa, 0xf0f0, 0x5a5a, 0x33cc, 0x3c3c, 0x55aa, 0x9696, 0xa55a,
    0x73ce, 0x13c8, 0x324c, 0x3bdc, 0x6996, 0xc33c, 0x9966, 0x0660,
    0x0272, 0x04e4, 0x4e40, 0x2720, 0xc936, 0x936c, 0x39c6, 0x639c,
    0x9336, 0x9cc6, 0x817e, 0xe718, 0xccf0, 0x0fcc, 0x7744, 0xee22};
constexpr std::uint8_t kAnchors[64] = {
    15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
    15,  2,  8,  2,  2,  8,  8, 15,  2,  8,  2,  2,  8,  8,  2,  2,
    15, 15,  6,  8,  2,  8, 15, 15,  2,  8,  2,  2,  2, 15, 15,  6,
     6,  2,  6,  8, 15, 15,  2,  2, 15, 15, 15, 15, 15,  2,  2, 15};

class Bits {
 public:
  explicit Bits(const std::uint8_t* block) : block_(block) {}
  int Read(int count) {
    int value = 0;
    for (int bit = 0; bit < count; ++bit, ++position_) {
      value |= ((block_[position_ / 8] >> (position_ % 8)) & 1) << bit;
    }
    return value;
  }
  int position() const { return position_; }

 private:
  const std::uint8_t* block_;
  int position_ = 0;
};

int Widen(int value, int bits) {
  value <<= 8 - bits;
  return value | (value >> bits);
}

int Blend(int a, int b, int index, int bits) {
  static constexpr int kWeights[3][16] = {
      {0, 21, 43, 64},
      {0, 9, 18, 27, 37, 46, 55, 64},
      {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64}};
  const int weight = kWeights[bits - 2][index];
  return ((64 - weight) * a + weight * b + 32) >> 6;
}

// Reads the modes the encoder writes, straight from the format's description.
Pixels DecodeBc7(const std::uint8_t* block) {
  Bits bits(block);
  int mode = 0;
  while (mode < 8 && bits.Read(1) == 0) {
    ++mode;
  }
  EXPECT_TRUE(mode == 1 || mode == 3 || mode == 5 || mode == 6) << mode;
  Pixels pixels{};
  const bool split = mode == 1 || mode == 3;
  const int partition = split ? bits.Read(6) : 0;
  const int rotation = mode == 5 ? bits.Read(2) : 0;
  const int second = split ? kPartitions[partition] : 0;
  const int anchor = split ? kAnchors[partition] : 0;
  const int subsets = split ? 2 : 1;
  const int endpoint_bits = mode == 1 ? 6 : 7;
  int ends[2][2][4];
  for (int c = 0; c < 3; ++c) {
    for (int subset = 0; subset < subsets; ++subset) {
      ends[subset][0][c] = bits.Read(endpoint_bits);
      ends[subset][1][c] = bits.Read(endpoint_bits);
    }
  }
  for (int subset = 0; subset < subsets; ++subset) {
    for (int end = 0; end < 2; ++end) {
      ends[subset][end][3] = 255;
      if (mode == 5) {
        ends[subset][end][3] = bits.Read(8);
      } else if (mode == 6) {
        ends[subset][end][3] = bits.Read(7);
      }
    }
  }
  for (int subset = 0; subset < subsets; ++subset) {
    int pbit = 0;
    for (int end = 0; end < 2; ++end) {
      if (mode != 5 && (mode != 1 || end == 0)) {
        pbit = bits.Read(1);
      }
      for (int c = 0; c < 4; ++c) {
        int& value = ends[subset][end][c];
        if (c == 3 && mode != 6) {
          continue;
        }
        value = mode == 5 ? Widen(value, endpoint_bits)
                          : Widen(value * 2 + pbit, endpoint_bits + 1);
      }
    }
  }
  const int index_bits = mode == 6 ? 4 : mode == 1 ? 3 : 2;
  for (int t = 0; t < 16; ++t) {
    const bool first = t == 0 || (split && t == anchor);
    const int index = bits.Read(index_bits - (first ? 1 : 0));
    const auto& end = ends[(second >> t) & 1];
    for (int c = 0; c < (mode == 5 ? 3 : 4); ++c) {
      pixels[t][c] = Blend(end[0][c], end[1][c], index, index_bits);
    }
  }
  if (mode == 5) {
    for (int t = 0; t < 16; ++t) {
      pixels[t][3] =
          Blend(ends[0][0][3], ends[0][1][3], bits.Read(t == 0 ? 1 : 2), 2);
      if (rotation != 0) {
        std::swap(pixels[t][3], pixels[t][rotation - 1]);
      }
    }
  }
  EXPECT_EQ(bits.position(), 128);
  return pixels;
}

// Returns the mean squared error per channel.
double RoundTrip(const std::uint8_t* etc) {
  std::array<std::uint8_t, 64> rgba;
  EXPECT_TRUE(DecodeEtcImage(EtcFormat::kEtc2Rgb8, etc, 8, 4, 4, rgba.data(),
                             rgba.size()));
  std::array<std::uint8_t, 64> columns;
  for (int t = 0; t < 16; ++t) {
    std::memcpy(&columns[((t & 3) * 4 + (t >> 2)) * 4], &rgba[t * 4], 4);
  }
  std::array<std::uint8_t, kBc7BlockBytes> bc7;
  TranscodeEtc2RgbBlockToBc7(etc, columns.data(), bc7.data());
  const Pixels pixels = DecodeBc7(bc7.data());
  double error = 0;
  for (int t = 0; t < 16; ++t) {
    EXPECT_EQ(pixels[t][3], 255);
    for (int c = 0; c < 3; ++c) {
      const int delta = pixels[t][c] - rgba[t * 4 + c];
      error += delta * delta;
    }
  }
  return error / 48;
}

TEST(Etc2Bc7TranscoderTest, KeepsFlatBlocksWithinOneLevel) {
  for (int value = 0; value < 256; value += 8) {
    const std::uint8_t color = static_cast<std::uint8_t>(value);
    const std::uint8_t etc[8] = {color, color, color, 2, 0, 0, 0, 0};
    EXPECT_LE(RoundTrip(etc), 1.0) << value;
  }
}

TEST(Etc2Bc7TranscoderTest, StaysCloseOnEveryKindOfBlock) {
  std::uint32_t state = 191;
  const auto next = [&state] {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return static_cast<std::uint8_t>(state >> 8);
  };
  // The base colour's red, green or blue overflows: T, H and planar.
  constexpr std::uint8_t kOverflow[4][3] = {
      {0x80, 0x80, 0x80}, {0x04, 0, 0}, {0x80, 0x04, 0}, {0x80, 0x80, 0x04}};
  // Random T, H and planar colours are far harsher than real textures.
  constexpr double kLimit[4] = {2, 6, 30, 200};
  for (int kind = 0; kind < 4; ++kind) {
    double error = 0;
    constexpr int kBlocks = 4000;
    for (int index = 0; index < kBlocks; ++index) {
      std::uint8_t etc[8];
      for (std::uint8_t& byte : etc) {
        byte = next();
      }
      // Random indices with the weakest contrast, as in most textures.
      etc[3] = static_cast<std::uint8_t>((etc[3] & 0x01) | 0x02);
      for (int c = 0; c < 3; ++c) {
        etc[c] = static_cast<std::uint8_t>(
            kOverflow[kind][c] == 0x04 ? (etc[c] & 0x03) | 0x04
                                       : (etc[c] & 0x78) | 0x80);
      }
      error += RoundTrip(etc);
    }
    EXPECT_LT(error / kBlocks, kLimit[kind]) << "kind " << kind;
  }
}

}  // namespace
}  // namespace mocktail::graphics
