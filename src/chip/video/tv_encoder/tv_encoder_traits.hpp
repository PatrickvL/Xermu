#pragma once
// tv_encoder_traits.hpp — the video encoder parts an Xbox board carries,
// one trait each: its SMBus address and identity.
#include "chip/chip_link.hpp"
#include <cstdint>

namespace chip {
inline namespace video {
inline namespace tv_encoder {


struct Cx25871 {   // Conexant (most boards)
    static constexpr ChipInfo INFO = {"CX25871", "Conexant", "CX25871 video encoder"};
    static constexpr uint8_t ADDRESS = 0x45;
};
struct Fs454 {     // Focus
    static constexpr ChipInfo INFO = {"FS454", "Focus Enhancements", "FS454 video encoder"};
    static constexpr uint8_t ADDRESS = 0x6A;
};
struct Xcalibur {  // 1.6 boards
    static constexpr ChipInfo INFO = {"Xcalibur", "", "Xcalibur video encoder"};
    static constexpr uint8_t ADDRESS = 0x70;
};

// The part on the board (XboxOptions::video_encoder).
enum class VideoEncoder : uint8_t { Conexant, Focus, Xcalibur };

inline uint8_t video_encoder_address(VideoEncoder e) {
    return e == VideoEncoder::Focus ? Fs454::ADDRESS : e == VideoEncoder::Xcalibur ? Xcalibur::ADDRESS
                                                                                   : Cx25871::ADDRESS;
}

} // namespace tv_encoder
} // namespace video
} // namespace chip
