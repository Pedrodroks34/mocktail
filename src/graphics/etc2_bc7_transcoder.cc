#include "mocktail/graphics/etc2_bc7_transcoder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace mocktail::graphics {
namespace {

constexpr int kWeights2[4] = {0, 21, 43, 64};

// BC7 two-subset partitions, bit y * 4 + x set where the texel is in the second
// subset, and the anchor texel of that subset.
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
constexpr int kLeftRight = 0;
constexpr int kTopBottom = 13;

enum class PBits { kNone, kPerSubset, kPerEndpoint, kOnes };

struct Mode {
  int index_bits;
  int endpoint_bits;
  PBits pbits;
};
constexpr Mode kMode1 = {3, 6, PBits::kPerSubset};
// Mode 5 gives one channel its own endpoints and indices.
constexpr Mode kMode5 = {2, 7, PBits::kNone};
constexpr Mode kMode5Channel = {2, 8, PBits::kNone};
// Mode 4 does the same with a finer alpha and a coarser colour.
constexpr Mode kMode4 = {2, 5, PBits::kNone};
constexpr Mode kMode4Alpha = {3, 6, PBits::kNone};
// The p-bit is also the lowest bit of the alpha, which has to be 255.
constexpr Mode kMode6 = {4, 7, PBits::kOnes};
constexpr Mode kMode6Alpha = {4, 7, PBits::kPerEndpoint};
constexpr Mode kMode7 = {2, 5, PBits::kPerEndpoint};

// Squared error over a block at which no other mode is tried: under one level
// per channel.
constexpr float kGoodEnough = 100;
// How much a wrong alpha counts next to a wrong colour. Texels that should be
// clear or solid show it most.
float AlphaWeight(float alpha) {
  return alpha > 0.0F && alpha < 255.0F ? 4.0F : 64.0F;
}
// The same for the fast path, about two levels.
constexpr int kFastError = 192;

// Colours to fit and how many texels of the subset have each. Four are enough
// for all but planar blocks, which take one per texel. The unused ones weigh 0,
// so that every loop has a fixed length and vectorizes.
template <int N, int C = 3>
struct Colors {
  alignas(32) float color[C][N];
  alignas(32) float weight[N];
};

struct Fit {
  float error = 1e30F;
  int endpoint[2][4];  // Quantized, without the p-bit.
  int pbit[2];
  alignas(32) std::array<int, 16> index;  // By colour, and then by texel.
};

int Expand(int value, int bits) {
  return (value << (8 - bits)) | (value >> (2 * bits - 8));
}

int Interpolate(int a, int b, int weight) {
  return ((64 - weight) * a + weight * b + 32) >> 6;
}

// Rounds a colour to the nearest value whose lowest bit is the p-bit.
template <int C>
float Quantize(const float (&color)[C], const Mode& mode, int pbit,
               int* out) {
  const int step = mode.pbits == PBits::kNone ? 1 : 2;
  const int bits = mode.endpoint_bits + step - 1;
  const float scale = static_cast<float>((1 << bits) - 1) / 255.0F;
  const float inverse = 1.0F / static_cast<float>(step);
  float error = 0;
  for (int c = 0; c < C; ++c) {
    const float target = std::clamp(color[c], 0.0F, 255.0F);
    const int value = std::clamp(
        static_cast<int>((target * scale - static_cast<float>(pbit)) *
                             inverse +
                         0.5F),
        0, (1 << mode.endpoint_bits) - 1);
    out[c] = value;
    const float delta =
        static_cast<float>(Expand(value * step + pbit, bits)) - target;
    error += delta * delta;
  }
  return error;
}

template <int N, int C>
void TryEndpoints(const Colors<N, C>& colors, const Mode& mode,
                  const float (*ends)[C], Fit* best) {
  Fit fit;
  int choice[2][2][C];
  float cost[2][2];
  for (int end = 0; end < 2; ++end) {
    for (int pbit = 0; pbit < 2; ++pbit) {
      cost[end][pbit] = Quantize(ends[end], mode, pbit, choice[end][pbit]);
    }
    fit.pbit[end] = cost[end][1] < cost[end][0] ? 1 : 0;
    if constexpr (C == 4) {
      // Only one of the p-bits can hold a clear or an opaque alpha exactly.
      const float alpha = ends[end][3];
      fit.pbit[end] = alpha < 0.5F     ? 0
                      : alpha > 254.5F ? 1
                                       : fit.pbit[end];
    }
  }
  if (mode.pbits == PBits::kPerSubset) {
    fit.pbit[0] = fit.pbit[1] =
        cost[0][1] + cost[1][1] < cost[0][0] + cost[1][0] ? 1 : 0;
  } else if (mode.pbits == PBits::kOnes) {
    fit.pbit[0] = fit.pbit[1] = 1;
  } else if (mode.pbits == PBits::kNone) {
    fit.pbit[0] = fit.pbit[1] = 0;
  }
  int full[2][C];
  for (int end = 0; end < 2; ++end) {
    for (int c = 0; c < C; ++c) {
      fit.endpoint[end][c] = choice[end][fit.pbit[end]][c];
      full[end][c] =
          mode.pbits == PBits::kNone
              ? Expand(fit.endpoint[end][c], mode.endpoint_bits)
              : Expand(fit.endpoint[end][c] * 2 + fit.pbit[end],
                       mode.endpoint_bits + 1);
    }
  }
  float start[C];
  float axis[C];
  float length = 0;
  float origin = 0;
  for (int c = 0; c < C; ++c) {
    start[c] = static_cast<float>(full[0][c]);
    axis[c] = static_cast<float>(full[1][c] - full[0][c]);
    length += axis[c] * axis[c];
    origin += axis[c] * start[c];
  }
  const float last = static_cast<float>((1 << mode.index_bits) - 1);
  const float step = length > 0 ? last / length : 0.0F;
  const float weight_step = 64.0F / last;
  float error = 0;
  for (int t = 0; t < N; ++t) {
    float along = -origin;
    for (int c = 0; c < C; ++c) {
      along += colors.color[c][t] * axis[c];
    }
    along *= step;
    const float inside = along > 0.0F ? (along < last ? along : last) : 0.0F;
    const int level = static_cast<int>(inside + 0.5F);
    // Matches the BC7 weight tables for two, three and four index bits.
    const float weight = static_cast<float>(
        static_cast<int>(static_cast<float>(level) * weight_step + 0.5F));
    float texel_error = 0;
    for (int c = 0; c < C; ++c) {
      const float value = start[c] + axis[c] * weight * (1.0F / 64.0F);
      const float delta = colors.color[c][t] - value;
      texel_error += delta * delta * (c == 3 ? AlphaWeight(colors.color[3][t]) : 1.0F);
    }
    fit.index[t] = level;
    error += texel_error * colors.weight[t];
  }
  fit.error = error;
  if (fit.error < best->error) {
    *best = fit;
  }
}

// Least squares: the endpoints that suit the current indices best.
template <int N, int C>
bool Refine(const Colors<N, C>& colors, const Mode& mode, const Fit& fit,
            float (*ends)[C]) {
  const float scale = 1.0F / static_cast<float>((1 << mode.index_bits) - 1);
  float aa = 0;
  float ab = 0;
  float bb = 0;
  float ax[C] = {};
  float bx[C] = {};
  for (int t = 0; t < N; ++t) {
    const float b = static_cast<float>(fit.index[t]) * scale;
    const float weighted_b = b * colors.weight[t];
    const float weighted_a = colors.weight[t] - weighted_b;
    aa += weighted_a * (1.0F - b);
    ab += weighted_a * b;
    bb += weighted_b * b;
    for (int c = 0; c < C; ++c) {
      ax[c] += weighted_a * colors.color[c][t];
      bx[c] += weighted_b * colors.color[c][t];
    }
  }
  const float determinant = aa * bb - ab * ab;
  if (determinant < 1e-4F) {
    return false;
  }
  for (int c = 0; c < C; ++c) {
    ends[0][c] = (ax[c] * bb - bx[c] * ab) / determinant;
    ends[1][c] = (bx[c] * aa - ax[c] * ab) / determinant;
  }
  return true;
}

// The colours furthest apart along the subset's main direction.
template <int N, int C>
void InitialEnds(const Colors<N, C>& colors, float (*ends)[C]) {
  float count = 0;
  float mean[C] = {};
  for (int t = 0; t < N; ++t) {
    count += colors.weight[t];
    for (int c = 0; c < C; ++c) {
      mean[c] += colors.color[c][t] * colors.weight[t];
    }
  }
  for (float& value : mean) {
    value /= count;
  }
  float covariance[C][C];
  for (int a = 0; a < C; ++a) {
    for (int b = a; b < C; ++b) {
      float sum = 0;
      for (int t = 0; t < N; ++t) {
        sum += (colors.color[a][t] - mean[a]) * (colors.color[b][t] - mean[b]) *
               colors.weight[t];
      }
      covariance[a][b] = covariance[b][a] = sum;
    }
  }
  int widest = 0;
  for (int c = 1; c < C; ++c) {
    widest = covariance[c][c] > covariance[widest][widest] ? c : widest;
  }
  float axis[C];
  std::copy(covariance[widest], covariance[widest] + C, axis);
  for (int round = 0; round < 3; ++round) {
    float next[C];
    float largest = 1e-6F;
    for (int a = 0; a < C; ++a) {
      next[a] = 0;
      for (int b = 0; b < C; ++b) {
        next[a] += covariance[a][b] * axis[b];
      }
      largest = std::max(largest, std::fabs(next[a]));
    }
    for (int a = 0; a < C; ++a) {
      axis[a] = next[a] / largest;
    }
  }
  float length = 0;
  for (const float value : axis) {
    length += value * value;
  }
  float first = 0;
  float last = 0;
  if (length > 1e-6F) {
    for (int t = 0; t < N; ++t) {
      float along = 0;
      for (int c = 0; c < C; ++c) {
        along += (colors.color[c][t] - mean[c]) * axis[c];
      }
      along *= colors.weight[t] > 0 ? 1.0F : 0.0F;
      first = along < first ? along : first;
      last = along > last ? along : last;
    }
    first /= length;
    last /= length;
  }
  for (int c = 0; c < C; ++c) {
    ends[0][c] = mean[c] + first * axis[c];
    ends[1][c] = mean[c] + last * axis[c];
  }
}

template <int N, int C>
Fit FitSubset(const Colors<N, C>& colors, const Mode& mode,
              const float (*start)[C]) {
  float ends[2][C];
  std::memcpy(ends, start, sizeof(ends));
  Fit best;
  TryEndpoints(colors, mode, ends, &best);
  for (int round = 0; round < 1 && best.error > 16.0F; ++round) {
    const float before = best.error;
    if (!Refine(colors, mode, best, ends)) {
      break;
    }
    TryEndpoints(colors, mode, ends, &best);
    if (best.error >= before) {
      break;
    }
  }
  return best;
}

class BitWriter {
 public:
  void Write(std::uint32_t value, int bits) {
    const int word = position_ >> 6;
    const int shift = position_ & 63;
    words_[word] |= static_cast<std::uint64_t>(value) << shift;
    if (shift + bits > 64) {
      words_[word + 1] |= static_cast<std::uint64_t>(value) >> (64 - shift);
    }
    position_ += bits;
  }
  void Store(std::uint8_t* out) const { std::memcpy(out, words_, 16); }

 private:
  std::uint64_t words_[2] = {};
  int position_ = 0;
};

// The top index bit of each anchor texel is not stored, so it must be zero.
void FixAnchor(Fit* fit, int anchor, std::uint16_t texels, int index_bits) {
  const int last = (1 << index_bits) - 1;
  if (fit->index[anchor] <= last / 2) {
    return;
  }
  std::swap(fit->endpoint[0], fit->endpoint[1]);
  std::swap(fit->pbit[0], fit->pbit[1]);
  for (int t = 0; t < 16; ++t) {
    if ((texels >> t) & 1) {
      fit->index[t] = last - fit->index[t];
    }
  }
}

void WriteTwoSubsets(const Mode& mode, int partition, Fit* fits,
                     std::uint8_t* out) {
  const std::uint16_t second = kPartitions[partition];
  const int anchor = kAnchors[partition];
  FixAnchor(&fits[0], 0, static_cast<std::uint16_t>(~second), mode.index_bits);
  FixAnchor(&fits[1], anchor, second, mode.index_bits);
  BitWriter bits;
  const bool alpha = &mode == &kMode7;
  bits.Write(alpha ? 128 : 2, alpha ? 8 : 2);
  bits.Write(static_cast<std::uint32_t>(partition), 6);
  for (int c = 0; c < (alpha ? 4 : 3); ++c) {
    for (int subset = 0; subset < 2; ++subset) {
      for (int end = 0; end < 2; ++end) {
        bits.Write(static_cast<std::uint32_t>(fits[subset].endpoint[end][c]),
                   mode.endpoint_bits);
      }
    }
  }
  for (int subset = 0; subset < 2; ++subset) {
    bits.Write(static_cast<std::uint32_t>(fits[subset].pbit[0]), 1);
    if (mode.pbits == PBits::kPerEndpoint) {
      bits.Write(static_cast<std::uint32_t>(fits[subset].pbit[1]), 1);
    }
  }
  for (int t = 0; t < 16; ++t) {
    bits.Write(static_cast<std::uint32_t>(fits[(second >> t) & 1].index[t]),
               mode.index_bits - (t == 0 || t == anchor ? 1 : 0));
  }
  bits.Store(out);
}

void WriteMode6(Fit* fit, std::uint8_t* out) {
  FixAnchor(fit, 0, 0xffff, kMode6.index_bits);
  BitWriter bits;
  bits.Write(64, 7);
  for (int c = 0; c < 4; ++c) {
    bits.Write(static_cast<std::uint32_t>(fit->endpoint[0][c]), 7);
    bits.Write(static_cast<std::uint32_t>(fit->endpoint[1][c]), 7);
  }
  bits.Write(static_cast<std::uint32_t>(fit->pbit[0]), 1);
  bits.Write(static_cast<std::uint32_t>(fit->pbit[1]), 1);
  for (int t = 0; t < 16; ++t) {
    bits.Write(static_cast<std::uint32_t>(fit->index[t]), t == 0 ? 3 : 4);
  }
  bits.Store(out);
}

// `channel` is stored where the alpha would be, and the alpha, if it is another
// channel, in its place.
void WriteMode5(int channel, Fit* color, Fit* single, std::uint8_t* out) {
  FixAnchor(color, 0, 0xffff, kMode5.index_bits);
  FixAnchor(single, 0, 0xffff, kMode5Channel.index_bits);
  BitWriter bits;
  bits.Write(32, 6);
  bits.Write(static_cast<std::uint32_t>((channel + 1) & 3), 2);
  for (int c = 0; c < 3; ++c) {
    bits.Write(static_cast<std::uint32_t>(color->endpoint[0][c]), 7);
    bits.Write(static_cast<std::uint32_t>(color->endpoint[1][c]), 7);
  }
  bits.Write(static_cast<std::uint32_t>(single->endpoint[0][0]), 8);
  bits.Write(static_cast<std::uint32_t>(single->endpoint[1][0]), 8);
  for (const Fit* fit : {color, single}) {
    for (int t = 0; t < 16; ++t) {
      bits.Write(static_cast<std::uint32_t>(fit->index[t]), t == 0 ? 1 : 2);
    }
  }
  bits.Store(out);
}

void WriteMode4(Fit* color, Fit* alpha, std::uint8_t* out) {
  FixAnchor(color, 0, 0xffff, kMode4.index_bits);
  FixAnchor(alpha, 0, 0xffff, kMode4Alpha.index_bits);
  BitWriter bits;
  bits.Write(16, 8);
  for (int c = 0; c < 3; ++c) {
    bits.Write(static_cast<std::uint32_t>(color->endpoint[0][c]), 5);
    bits.Write(static_cast<std::uint32_t>(color->endpoint[1][c]), 5);
  }
  bits.Write(static_cast<std::uint32_t>(alpha->endpoint[0][0]), 6);
  bits.Write(static_cast<std::uint32_t>(alpha->endpoint[1][0]), 6);
  for (int t = 0; t < 16; ++t) {
    bits.Write(static_cast<std::uint32_t>(color->index[t]), t == 0 ? 1 : 2);
  }
  for (int t = 0; t < 16; ++t) {
    bits.Write(static_cast<std::uint32_t>(alpha->index[t]), t == 0 ? 2 : 3);
  }
  bits.Store(out);
}

enum class EtcMode { kHalves, kT, kH, kPlanar };

EtcMode ModeOf(const std::uint8_t* block) {
  static constexpr int kDelta[8] = {0, 1, 2, 3, -4, -3, -2, -1};
  if ((block[3] & 2) == 0) {
    return EtcMode::kHalves;
  }
  constexpr EtcMode kOverflow[3] = {EtcMode::kT, EtcMode::kH,
                                    EtcMode::kPlanar};
  for (int c = 0; c < 3; ++c) {
    const int sum = (block[c] >> 3) + kDelta[block[c] & 7];
    if (sum < 0 || sum > 31) {
      return kOverflow[c];
    }
  }
  return EtcMode::kHalves;
}

// Moves bits from the ETC order, x * 4 + y, to y * 4 + x.
std::uint16_t Transpose(int bits) {
  int swap = (bits ^ (bits >> 3)) & 0x0a0a;
  bits ^= swap ^ (swap << 3);
  swap = (bits ^ (bits >> 6)) & 0x00cc;
  bits ^= swap ^ (swap << 6);
  return static_cast<std::uint16_t>(bits);
}

constexpr int CountBits(unsigned bits) {
  bits -= (bits >> 1) & 0x5555;
  bits = (bits & 0x3333) + ((bits >> 2) & 0x3333);
  return static_cast<int>((((bits + (bits >> 4)) & 0x0f0f) * 0x0101) >> 8 &
                          0x1f);
}

// The texels of each colour of a block, row-major.
template <int N, int C = 3>
struct Block {
  Colors<N, C> colors;
  std::uint16_t mask[N];
};

const std::uint8_t* TexelAt(const std::uint8_t* rgba, int t) {
  return rgba + ((t & 3) * 4 + (t >> 2)) * 4;
}

template <int N, int C>
void SetColor(const std::uint8_t* rgba, int index, std::uint16_t mask,
              Block<N, C>* block) {
  block->mask[index] = mask;
  block->colors.weight[index] = static_cast<float>(CountBits(mask));
  const std::uint8_t* color =
      TexelAt(rgba, mask != 0 ? __builtin_ctz(mask) : 0);
  for (int c = 0; c < C; ++c) {
    block->colors.color[c][index] = color[c];
  }
}

struct Best {
  float error = 1e30F;
  const Mode* mode = nullptr;
  int partition = 0;  // The separate channel in mode 5.
  Fit fits[2];
};

template <int N, int C>
void SetTexelIndices(const Block<N, C>& block, std::uint16_t subset, Fit* fit) {
  std::array<int, 16> index{};
  for (int color = 0; color < N; ++color) {
    for (unsigned mask = block.mask[color] & subset; mask != 0;
         mask &= mask - 1) {
      index[__builtin_ctz(mask)] = fit->index[color];
    }
  }
  fit->index = index;
}

// `halves` holds the colours of each subset, or twice the block's.
template <int N, int C>
void TryPartition(const Block<N, C>* const (&halves)[2], int partition,
                  Best* best) {
  const Mode& mode = C == 4 ? kMode7 : kMode1;
  const std::uint16_t second = kPartitions[partition];
  Colors<N, C> colors[2] = {halves[0]->colors, halves[1]->colors};
  float ends[2][2][C];
  for (int subset = 0; subset < 2; ++subset) {
    const unsigned texels = subset == 0 ? ~second & 0xffff : second;
    for (int color = 0; color < N; ++color) {
      colors[subset].weight[color] =
          static_cast<float>(CountBits(halves[subset]->mask[color] & texels));
    }
    InitialEnds(colors[subset], ends[subset]);
  }
  Fit fits[2];
  fits[0] = FitSubset(colors[0], mode, ends[0]);
  if (fits[0].error >= best->error) {
    return;
  }
  fits[1] = FitSubset(colors[1], mode, ends[1]);
  const float error = fits[0].error + fits[1].error;
  if (error < best->error) {
    best->error = error;
    best->mode = &mode;
    best->partition = partition;
    best->fits[0] = fits[0];
    best->fits[1] = fits[1];
  }
}

template <int N, int C>
void TryWhole(const Colors<N, C>& colors, Best* best) {
  float ends[2][C];
  InitialEnds(colors, ends);
  Fit fit = FitSubset(colors, C == 4 ? kMode6Alpha : kMode6, ends);
  if (fit.error < best->error) {
    if constexpr (C == 3) {
      fit.endpoint[0][3] = fit.endpoint[1][3] = 127;
    }
    best->error = fit.error;
    best->mode = &kMode6;
    best->fits[0] = fit;
  }
}

template <int N, int C>
void TryChannelApart(const Colors<N, C>& colors, int channel, Best* best,
                     const Mode& mode = kMode5,
                     const Mode& channel_mode = kMode5Channel) {
  Colors<N> color;
  Colors<N> single{};
  std::copy(colors.color[0], colors.color[0] + 3 * N, color.color[0]);
  std::copy(colors.weight, colors.weight + N, color.weight);
  std::copy(colors.weight, colors.weight + N, single.weight);
  if (channel < 3) {
    std::fill(color.color[channel], color.color[channel] + N, 255.0F);
  } else {
    for (int t = 0; t < N; ++t) {
      single.weight[t] *= AlphaWeight(colors.color[channel][t]);
    }
  }
  std::copy(colors.color[channel], colors.color[channel] + N, single.color[0]);
  float ends[2][3];
  InitialEnds(color, ends);
  Fit fits[2];
  fits[0] = FitSubset(color, mode, ends);
  if (fits[0].error >= best->error) {
    return;
  }
  InitialEnds(single, ends);
  fits[1] = FitSubset(single, channel_mode, ends);
  const float error = fits[0].error + fits[1].error;
  if (error < best->error) {
    best->error = error;
    best->mode = &mode;
    best->partition = channel;
    best->fits[0] = fits[0];
    best->fits[1] = fits[1];
  }
}

constexpr auto kPartitionSizes = [] {
  std::array<std::uint8_t, 64> sizes{};
  for (int partition = 0; partition < 64; ++partition) {
    sizes[partition] =
        static_cast<std::uint8_t>(CountBits(kPartitions[partition]));
  }
  return sizes;
}();
constexpr auto kInverse = [] {
  std::array<float, 17> inverse{};
  for (int size = 1; size <= 16; ++size) {
    inverse[size] = 1.0F / static_cast<float>(size);
  }
  return inverse;
}();

// Tries the partitions closest to the split between a T or H block's colours,
// given by the texels on one side of it.
template <int N, int C>
void TryClosestPartitions(const Block<N, C>& block, unsigned split,
                          Best* best) {
  // Each subset can hold one line of colours, so the best split leaves the
  // least of one colour among the other.
  constexpr int kCandidates = 2;
  int closest[kCandidates] = {};
  float fewest[kCandidates];
  std::fill(fewest, fewest + kCandidates, 1e9F);
  const int total = CountBits(split);
  for (int partition = 0; partition < 64; ++partition) {
    const int size = kPartitionSizes[partition];
    const int inside = CountBits(split & kPartitions[partition]);
    const int outside = total - inside;
    float mixed =
        static_cast<float>(inside * (size - inside)) * kInverse[size] +
        static_cast<float>(outside * (16 - size - outside)) *
            kInverse[16 - size];
    int candidate = partition;
    for (int rank = 0; rank < kCandidates; ++rank) {
      if (mixed < fewest[rank]) {
        std::swap(mixed, fewest[rank]);
        std::swap(candidate, closest[rank]);
      }
    }
  }
  for (int rank = 0; rank < kCandidates; ++rank) {
    if (best->error <= kGoodEnough || (rank > 0 && fewest[rank - 1] == 0)) {
      return;
    }
    TryPartition<N, C>({&block, &block}, closest[rank], best);
  }
}

template <int N, int C>
void Finish(const Block<N, C>* const (&halves)[2], Best* best,
            std::uint8_t* bc7) {
  const bool split = best->mode == &kMode1 || best->mode == &kMode7;
  const std::uint16_t second = split ? kPartitions[best->partition] : 0xffff;
  SetTexelIndices(*halves[0], split ? ~second & 0xffff : 0xffff,
                  &best->fits[0]);
  if (best->mode == &kMode6) {
    WriteMode6(&best->fits[0], bc7);
    return;
  }
  SetTexelIndices(*halves[1], second, &best->fits[1]);
  if (split) {
    WriteTwoSubsets(*best->mode, best->partition, best->fits, bc7);
  } else if (best->mode == &kMode4) {
    WriteMode4(&best->fits[0], &best->fits[1], bc7);
  } else {
    WriteMode5(best->partition, &best->fits[0], &best->fits[1], bc7);
  }
}

// Spreads 16 bits to the even bits of 32.
std::uint32_t Spread(std::uint32_t bits) {
  bits = (bits | (bits << 8)) & 0x00ff00ff;
  bits = (bits | (bits << 4)) & 0x0f0f0f0f;
  bits = (bits | (bits << 2)) & 0x33333333;
  return (bits | (bits << 1)) & 0x55555555;
}

// Most blocks: each half has up to four evenly spread shades of one colour,
// which mode 3 holds almost exactly. False when the error is too large.
bool TranscodeHalves(const std::uint8_t* block, const std::uint8_t* rgba,
                     std::uint8_t* bc7) {
  const std::uint16_t dark = Transpose((block[4] << 8) | block[5]);
  const std::uint16_t strong = Transpose((block[6] << 8) | block[7]);
  const int partition = (block[3] & 1) != 0 ? kTopBottom : kLeftRight;
  const std::uint16_t second = kPartitions[partition];
  const std::uint16_t shades[4] = {
      static_cast<std::uint16_t>(dark & strong),
      static_cast<std::uint16_t>(dark & ~strong),
      static_cast<std::uint16_t>(~dark & ~strong),
      static_cast<std::uint16_t>(~dark & strong)};
  int endpoint[2][2][3];
  int pbit[2][2];
  std::uint32_t high_bits = 0;
  std::uint32_t low_bits = 0;
  int error = 0;
  for (int subset = 0; subset < 2; ++subset) {
    const std::uint16_t half =
        subset == 0 ? static_cast<std::uint16_t>(~second) : second;
    const std::uint8_t* color[4];
    std::uint16_t mask[4];
    int used = 0;
    for (const std::uint16_t shade : shades) {
      mask[used] = shade & half;
      if (mask[used] != 0) {
        const int t = __builtin_ctz(mask[used]);
        color[used++] = rgba + ((t & 3) * 4 + (t >> 2)) * 4;
      }
    }
    const std::uint8_t* ends[2] = {color[0], color[used - 1]};
    std::uint16_t half_high = 0;
    std::uint16_t half_low = 0;
    if (used > 1) {
      half_high = half_low = mask[used - 1];
    }
    const int start = ends[0][0] + ends[0][1] + ends[0][2];
    const int range = ends[1][0] + ends[1][1] + ends[1][2] - start;
    for (int shade = 1; shade < used - 1; ++shade) {
      const std::uint8_t* c = color[shade];
      const int along = (c[0] + c[1] + c[2] - start) * 64;
      const int level = along * 2 < range * 21   ? 0
                        : along * 2 < range * 64 ? 1
                        : along * 2 < range * 107 ? 2
                                                  : 3;
      half_high |= (level & 2) != 0 ? mask[shade] : 0;
      half_low |= (level & 1) != 0 ? mask[shade] : 0;
      int shade_error = 0;
      for (int k = 0; k < 3; ++k) {
        const int delta =
            c[k] - Interpolate(ends[0][k], ends[1][k], kWeights2[level]);
        shade_error += delta * delta;
      }
      error += shade_error * CountBits(mask[shade]);
    }
    const int anchor = subset == 0 ? 0 : 15;
    if ((half_high >> anchor) & 1) {
      half_high = static_cast<std::uint16_t>(~half_high & half);
      half_low = static_cast<std::uint16_t>(~half_low & half);
      std::swap(ends[0], ends[1]);
    }
    high_bits |= half_high;
    low_bits |= half_low;
    for (int end = 0; end < 2; ++end) {
      const std::uint8_t* c = ends[end];
      // The lowest bit most channels have keeps the others within one level.
      const int bit = (c[0] & 1) + (c[1] & 1) + (c[2] & 1) >= 2 ? 1 : 0;
      pbit[subset][end] = bit;
      for (int k = 0; k < 3; ++k) {
        endpoint[subset][end][k] = std::min((c[k] + 1 - bit) >> 1, 127);
      }
    }
  }
  if (error > kFastError) {
    return false;
  }
  BitWriter bits;
  bits.Write(8, 4);
  bits.Write(static_cast<std::uint32_t>(partition), 6);
  for (int c = 0; c < 3; ++c) {
    bits.Write(static_cast<std::uint32_t>(
                   endpoint[0][0][c] | endpoint[0][1][c] << 7 |
                   endpoint[1][0][c] << 14 | endpoint[1][1][c] << 21),
               28);
  }
  bits.Write(static_cast<std::uint32_t>(pbit[0][0] | pbit[0][1] << 1 |
                                        pbit[1][0] << 2 | pbit[1][1] << 3),
             4);
  // Texels 0 and 15 are the anchors: their high bits are zero and not stored.
  const std::uint32_t indices = Spread(low_bits) | Spread(high_bits) << 1;
  bits.Write((indices & 1) | (indices >> 2) << 1, 30);
  bits.Store(bc7);
  return true;
}

}  // namespace

void TranscodeEtc2RgbBlockToBc7(const std::uint8_t* block,
                                const std::uint8_t* rgba, std::uint8_t* bc7) {
  const EtcMode mode = ModeOf(block);
  if (mode == EtcMode::kHalves && TranscodeHalves(block, rgba, bc7)) {
    return;
  }
  Best best;
  if (mode == EtcMode::kPlanar) {
    Block<16> texels;
    for (int t = 0; t < 16; ++t) {
      SetColor(rgba, t, static_cast<std::uint16_t>(1U << t), &texels);
    }
    TryWhole(texels.colors, &best);
    for (const int partition : {kLeftRight, kTopBottom}) {
      if (best.error > kGoodEnough) {
        TryPartition<16, 3>({&texels, &texels}, partition, &best);
      }
    }
    Finish<16, 3>({&texels, &texels}, &best, bc7);
    return;
  }
  const unsigned high = Transpose((block[4] << 8) | block[5]);
  const unsigned low = Transpose((block[6] << 8) | block[7]);
  const unsigned masks[4] = {~(high | low), low & ~high, high & ~low,
                             high & low};
  if (mode == EtcMode::kHalves) {
    const int partition = (block[3] & 1) != 0 ? kTopBottom : kLeftRight;
    const unsigned second = kPartitions[partition];
    Block<4> halves[2];
    for (int color = 0; color < 4; ++color) {
      SetColor(rgba, color, static_cast<std::uint16_t>(masks[color] & ~second),
               &halves[0]);
      SetColor(rgba, color, static_cast<std::uint16_t>(masks[color] & second),
               &halves[1]);
    }
    TryPartition<4, 3>({&halves[0], &halves[1]}, partition, &best);
    Finish<4, 3>({&halves[0], &halves[1]}, &best, bc7);
    return;
  }
  Block<4> colors;
  for (int color = 0; color < 4; ++color) {
    SetColor(rgba, color, static_cast<std::uint16_t>(masks[color]), &colors);
  }
  TryWhole(colors.colors, &best);
  for (int channel = 0; channel < 3; ++channel) {
    if (best.error > kGoodEnough) {
      TryChannelApart(colors.colors, channel, &best);
    }
  }
  // T sets its first colour apart, H its first pair.
  TryClosestPartitions(
      colors,
      mode == EtcMode::kT ? colors.mask[0] : colors.mask[0] | colors.mask[1],
      &best);
  Finish<4, 3>({&colors, &colors}, &best, bc7);
}

void TranscodeEtc2RgbaBlockToBc7(const std::uint8_t* block,
                                 const std::uint8_t* rgba, std::uint8_t* bc7) {
  const std::uint8_t* const color = block + 8;
  Block<16, 4> texels;
  bool opaque = true;
  for (int t = 0; t < 16; ++t) {
    SetColor(rgba, t, static_cast<std::uint16_t>(1U << t), &texels);
    opaque = opaque && texels.colors.color[3][t] == 255.0F;
  }
  if (opaque) {
    TranscodeEtc2RgbBlockToBc7(color, rgba, bc7);
    return;
  }
  Best best;
  TryChannelApart(texels.colors, 3, &best);
  if (best.error > kGoodEnough) {
    TryWhole(texels.colors, &best);
  }
  if (best.error > kGoodEnough) {
    TryChannelApart(texels.colors, 3, &best, kMode4, kMode4Alpha);
  }
  if (best.error > kGoodEnough) {
    const EtcMode mode = ModeOf(color);
    if (mode == EtcMode::kT || mode == EtcMode::kH) {
      const unsigned high = Transpose((color[4] << 8) | color[5]);
      const unsigned low = Transpose((color[6] << 8) | color[7]);
      TryClosestPartitions(
          texels, (mode == EtcMode::kT ? ~(high | low) : ~high) & 0xffff,
          &best);
    } else if (mode == EtcMode::kHalves) {
      TryPartition<16, 4>({&texels, &texels},
                          (color[3] & 1) != 0 ? kTopBottom : kLeftRight, &best);
    }
  }
  Finish<16, 4>({&texels, &texels}, &best, bc7);
}

}  // namespace mocktail::graphics
