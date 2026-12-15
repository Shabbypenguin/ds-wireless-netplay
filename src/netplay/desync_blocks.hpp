#pragma once

#include <cstdint>
#include <vector>

namespace fsr::net {

struct BlockRun {
    uint16_t first, count;
};

inline constexpr BlockRun kDesyncBlockRuns[] = {
#include "desync_blocks.inc"
};

inline std::vector<uint16_t> build_desync_blocks(bool europe) {
    std::vector<uint16_t> blocks;
    blocks.reserve(europe ? 522 : 523);
    for (const BlockRun& run : kDesyncBlockRuns) {
        for (uint32_t block = run.first; block < uint32_t(run.first) + run.count; ++block) {
            if (europe && block == 8489) continue;
            blocks.push_back(static_cast<uint16_t>(block));
        }
    }
    return blocks;
}

inline uint32_t desync_blocks_checksum(const std::vector<uint16_t>& blocks) {
    uint32_t hash = 2166136261u;
    for (uint16_t block : blocks) {
        hash = (hash ^ static_cast<uint8_t>(block)) * 16777619u;
        hash = (hash ^ static_cast<uint8_t>(block >> 8)) * 16777619u;
    }
    return hash;
}

}  // namespace fsr::net
