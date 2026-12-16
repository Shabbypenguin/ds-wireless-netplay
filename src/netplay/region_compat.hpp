#pragma once

#include <cstdint>
#include <cstring>

namespace kq9e::net {

constexpr uint64_t kModHashPayloadMask = 0x3FFFFFFFFFFFFFFFULL;

inline uint64_t region_compat_hash(uint64_t mod_hash, const char* game_code) {
    const uint64_t region = game_code && std::memcmp(game_code, "KQ9V", 4) == 0 ? 2 : 1;
    return (region << 62) | (mod_hash & kModHashPayloadMask);
}

inline bool different_game_region(uint64_t a, uint64_t b) {
    const uint64_t ar = a >> 62, br = b >> 62;
    return ar && br && ar != br;
}

}  // namespace kq9e::net
