#pragma once

#include <cstdint>
#include <vector>

namespace kq9e::net {

struct BlockRun {
    uint16_t first, count;
};

inline constexpr BlockRun kDesyncBlockRuns[] = {
#include "desync_blocks.inc"
};

inline constexpr BlockRun kUsaLanguageBlockRuns[] = {
    {4152, 1}, {4936, 1}, {5391, 5}, {5455, 5}, {5986, 2}, {6051, 1},
};
inline constexpr BlockRun kEuropeLanguageBlockRuns[] = {
    {4867, 1}, {4936, 1}, {5391, 5}, {5455, 5}, {5986, 1}, {6051, 1},
};

// These static localized text/UI blocks differ between language settings; omit them for every room of that region.
inline bool desync_block_excluded(bool europe, uint32_t block) {
    // Block 8489 is a per-console heap/UI block; mixed-language relay runs show it differs in both regions.
    if (block == 8489) return true;
    const BlockRun* exclusions = europe ? kEuropeLanguageBlockRuns : kUsaLanguageBlockRuns;
    const size_t count = europe ? std::size(kEuropeLanguageBlockRuns) : std::size(kUsaLanguageBlockRuns);
    for (size_t i = 0; i < count; ++i)
        if (block >= exclusions[i].first && block < uint32_t(exclusions[i].first) + exclusions[i].count)
            return true;
    return false;
}

inline std::vector<uint16_t> build_desync_blocks(bool europe) {
    std::vector<uint16_t> blocks;
    blocks.reserve(508);
    for (const BlockRun& run : kDesyncBlockRuns) {
        for (uint32_t block = run.first; block < uint32_t(run.first) + run.count; ++block) {
            if (desync_block_excluded(europe, block)) continue;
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

}  // namespace kq9e::net
