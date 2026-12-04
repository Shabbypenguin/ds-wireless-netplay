// Four Swords Recomp online play: the wire format between the program and a relay, and between programs (inside
// relay DATA packets). All integers little-endian. See docs/NETPLAY.md.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace fsr::net {

constexpr uint16_t kProtocol = 1;
constexpr int kMaxSeats = 4;
constexpr int kNameLen = 16;
constexpr int kRoomLen = 16;
constexpr size_t kMaxPacket = 1200;

// Relay packets (first byte).
enum RelayType : uint8_t {
    kJoin = 1,       // client: u16 protocol, room[16], name[16]
    kData = 2,       // client: payload, for every other seat in the room
    kDataFrom = 3,   // relay: u8 seat, payload
    kLeave = 4,      // client: leaving the room
    kKeepalive = 5,  // client: still here (every second when idle)
    kWelcome = 6,    // relay: u8 your seat, u8 seat mask, names[4][16]
    kRoom = 7,       // relay: u8 seat mask, names[4][16] (when it changes, and every few seconds)
    kRefused = 8,    // relay: u8 reason (1 room full, 2 protocol)
};

// Messages between programs, inside kData/kDataFrom (first byte).
enum AppType : uint8_t {
    kParentState = 1,  // a WM parent (the player who made the group), repeated
    kChildState = 2,   // a WM child that wants to join or is joined, repeated
    kSteps = 3,        // DataSharing payloads, the latest few steps
    kBye = 4,          // leaving the group
};

// Little helpers for building and reading packets.
struct Writer {
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) { u8(uint8_t(v)); u8(uint8_t(v >> 8)); }
    void u32(uint32_t v) { u16(uint16_t(v)); u16(uint16_t(v >> 16)); }
    void bytes(const void* p, size_t n) { b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
    void str(const std::string& s, size_t n) {
        std::string t = s.substr(0, n);
        t.resize(n, '\0');
        bytes(t.data(), n);
    }
};

struct Reader {
    const uint8_t* p;
    size_t n, i = 0;
    bool bad = false;
    Reader(const void* data, size_t size) : p((const uint8_t*)data), n(size) {}
    bool has(size_t k) { if (i + k > n) bad = true; return !bad; }
    uint8_t u8() { return has(1) ? p[i++] : 0; }
    uint16_t u16() { uint16_t v = u8(); return uint16_t(v | (u8() << 8)); }
    uint32_t u32() { uint32_t v = u16(); return v | (uint32_t(u16()) << 16); }
    void bytes(void* out, size_t k) {
        if (has(k)) { std::memcpy(out, p + i, k); i += k; } else std::memset(out, 0, k);
    }
    std::string str(size_t k) {
        std::string s(k, '\0');
        bytes(s.data(), k);
        s.resize(std::strlen(s.c_str()));
        return s;
    }
};

}  // namespace fsr::net
