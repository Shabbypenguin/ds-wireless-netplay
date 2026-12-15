#pragma once

#include <cstdint>
#include <cstring>

namespace fsr::net {

constexpr uint64_t kModHashPayloadMask = 0x07FFFFFFFFFFFFFFULL;

inline uint64_t region_compat_hash(uint64_t mod_hash, const char* game_code, uint8_t language = 1) {
    const uint64_t region = game_code && std::memcmp(game_code, "KQ9V", 4) == 0 ? 2 : 1;
    return (region << 62) | (uint64_t(language & 7) << 59) | (mod_hash & kModHashPayloadMask);
}

inline bool different_game_region(uint64_t a, uint64_t b) {
    const uint64_t ar = a >> 62, br = b >> 62;
    return ar && br && ar != br;
}

inline bool different_game_language(uint64_t a, uint64_t b) {
    const uint64_t al = (a >> 59) & 7, bl = (b >> 59) & 7;
    return al && bl && al != bl;
}

}  // namespace fsr::net
