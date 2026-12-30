#ifndef MOCKTAIL_GRAPHICS_ETC2_BC7_TRANSCODER_H_
#define MOCKTAIL_GRAPHICS_ETC2_BC7_TRANSCODER_H_

#include <cstdint>

namespace mocktail::graphics {

constexpr int kBc7BlockBytes = 16;

// Converts one opaque ETC2 RGB block to BC7. `rgba` holds the block's decoded
// texels in column-major order: x * 4 + y.
void TranscodeEtc2RgbBlockToBc7(const std::uint8_t* block,
                                const std::uint8_t* rgba, std::uint8_t* bc7);

// The same for a block with alpha: 8 bytes of EAC alpha and 8 of colour.
void TranscodeEtc2RgbaBlockToBc7(const std::uint8_t* block,
                                 const std::uint8_t* rgba, std::uint8_t* bc7);

}  // namespace mocktail::graphics

#endif  // MOCKTAIL_GRAPHICS_ETC2_BC7_TRANSCODER_H_
