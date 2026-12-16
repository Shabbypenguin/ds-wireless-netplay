// Four Swords Recomp online play: the wire format between the program and a relay, and between programs (inside
// relay DATA packets). All integers little-endian. See docs/NETPLAY.md.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace kq9e::net {

constexpr uint16_t kProtocol = 5;
constexpr int kMaxSeats = 4;
constexpr int kNameLen = 16;
constexpr int kRoomLen = 16;
constexpr size_t kMaxPacket = 1200;

// Relay packets (first byte).
enum RelayType : uint8_t {
    kJoin = 1,       // client: u16 protocol, room[16], name[16], u32 password hash (0 none), u8 create if missing,
                     //         u32 token lo, u32 token hi (gets the same seat back after a drop), u8 wanted seat (0xFF any)
    kData = 2,       // client: payload, for every other seat in the room
    kDataFrom = 3,   // relay: u8 seat, payload
    kLeave = 4,      // client: leaving the room
    kKeepalive = 5,  // client: still here (every second when idle)
    kWelcome = 6,    // relay: u8 your seat, then as kRoom
    kRoom = 7,       // relay: u8 seat mask, names[4][16], u8 host seat, u16 ping ms[4], u8 seconds silent[4]
                     //        (0 = here; a silent seat is held for kSeatHoldSeconds), every second
    kRefused = 8,    // relay: u8 reason (see Refusal)
    kList = 9,       // client: u16 protocol; asks for the room list (no room needed)
    kRooms = 10,     // relay: u8 count, then per room: name[16], host name[16], u8 seat mask, u8 locked, u8 status
    kPing = 11,      // relay: u32 token; the client answers kPong (the relay measures each seat's ping)
    kPong = 12,      // client: u32 token, echoed
    kStatus = 13,    // client: u8 room status (shown in the room list)
    kKick = 14,      // client (room host only): u8 seat; the relay removes that player (kRefused kKicked to them)
    kDataTo = 15,    // client: u8 seat mask, payload: like kData but only for those seats (the rest are reached directly)
    kPeers = 16,     // relay: u32 room key, then per seat: public endpoint, local endpoint (see Endpoint), every second;
                     // empty for seats that (or when the receiver) do not allow direct connections (kDirect)
    kLocalAddr = 17, // client: Endpoint: its address on its own network (for players behind the same router)
    kDirect = 18,    // client: u8 1 = allow direct connections. A player's addresses (kPeers) are only shared with players
                     // who allow them too; without this (old clients, or 0) they are never shared.
};

// Packets sent straight between players (not through the relay), once the relay has told them where the others are.
// Every one carries the room key the relay gave the room, so a stranger's packets are ignored.
enum DirectType : uint8_t {
    kP2PProbe = 32,  // u8 from seat, u32 room key, u32 nonce: "can you hear me?" (sent to every known endpoint)
    kP2PAck = 33,    // u8 from seat, u32 room key, u32 nonce echoed
    kP2PData = 34,   // u8 from seat, u32 room key, payload (as in kDataFrom)
};

// An address: 16 bytes (IPv6, or IPv4 as ::ffff:a.b.c.d), u16 port (host order, little-endian on the wire); all zero
// when unknown.
struct Endpoint {
    uint8_t ip[16] = {};
    uint16_t port = 0;
    bool valid() const { return port != 0; }
    bool operator==(const Endpoint& o) const { return port == o.port && std::memcmp(ip, o.ip, 16) == 0; }
};

// A seat whose player went silent (dropped) is kept this long so they can come back to it; the game waits for them.
constexpr int kAwaySeconds = 3;       // silent this long: shown as away
constexpr int kSeatHoldSeconds = 60;  // then the seat is given up (the game's group ends)

enum Refusal : uint8_t {
    kRoomFull = 1,
    kWrongProtocol = 2,
    kWrongPassword = 3,
    kNoSuchRoom = 4,
    kKicked = 5,      // the room host removed you (you cannot rejoin that room for a while)
    kBanned = 6,      // this relay does not accept your address
    kRelayBusy = 7,   // the relay is at its room limit
    kTooMany = 8,     // too many seats or new rooms from your address
};
enum RoomStatus : uint8_t { kRoomLobby = 0, kRoomPlaying = 1 };

// What a relay keeps of a room password: never the password itself. Not strong security (UDP is unencrypted).
inline uint32_t password_hash(const std::string& room, const std::string& password) {
    if (password.empty()) return 0;
    uint32_t h = 2166136261u;
    for (char ch : "kq9e:" + room + ":" + password) h = (h ^ uint8_t(ch)) * 16777619u;
    return h ? h : 1;
}

// Messages between programs, inside kData/kDataFrom (first byte).
enum AppType : uint8_t {
    kParentState = 1,  // a WM parent (the player who made the group), repeated
    kChildState = 2,   // a WM child that wants to join or is joined, repeated
    kSteps = 3,        // DataSharing payloads, the latest few steps
    kBye = 4,          // leaving the group
    kDrop = 5,         // u32 session, u8 AID mask: give up on these players now ("Return to lobby")
    kHash = 6,         // u32 session, u32 step, u8 n, n x u32: hashes of the shared game state at that step (desync check)
    kChat = 7,         // u8 length, text (UTF-8)
    kPaths = 8,        // u16 direct round trip ms to each seat (0xFFFF: through the relay), every 2 s
    kResend = 9,       // u32 session, u8 aid, u8 n, n x u32 step: that player sends those steps' payloads again (kSteps)
                       // (they did not come: lost, e.g. while reconnecting; with rollback the sender may be past them)
};

// Little helpers for building and reading packets.
struct Writer {
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) { u8(uint8_t(v)); u8(uint8_t(v >> 8)); }
    void u32(uint32_t v) { u16(uint16_t(v)); u16(uint16_t(v >> 16)); }
    // [MODS] 64-bit integer helper for mod compatibility hash.
    void u64(uint64_t v) { u32(uint32_t(v)); u32(uint32_t(v >> 32)); }
    void bytes(const void* p, size_t n) { b.insert(b.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
    void endpoint(const Endpoint& e) {
        bytes(e.ip, 16);
        u16(e.port);
    }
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
    // [MODS] Remaining byte count and 64-bit reader for backward-compatible mod hashes.
    size_t remaining() const { return i <= n ? n - i : 0; }
    uint64_t u64() { uint64_t lo = u32(); return lo | (uint64_t(u32()) << 32); }
    void bytes(void* out, size_t k) {
        if (has(k)) { std::memcpy(out, p + i, k); i += k; } else std::memset(out, 0, k);
    }
    Endpoint endpoint() {
        Endpoint e;
        bytes(e.ip, 16);
        e.port = u16();
        return e;
    }
    std::string str(size_t k) {
        std::string s(k, '\0');
        bytes(s.data(), k);
        s.resize(std::strlen(s.c_str()));
        return s;
    }
};

inline uint64_t elapsed_ms(uint64_t now, uint64_t since) { return now >= since ? (now - since) : 0; }

// Direct path is promoted for sending only after a confirmed round trip (ack).
inline bool direct_path_confirmed(bool ack_ok, int rtt_ms) { return ack_ok && rtt_ms >= 0 && rtt_ms < 5000; }

// During reconnect grace, preserve previously known peers (reconstruction, not explicit leave).
inline uint8_t reconcile_room_mask(uint8_t announced, uint8_t previous, bool in_reconnect_grace, int self_seat) {
    if (!in_reconnect_grace) return announced;
    const uint8_t self = (self_seat >= 0 && self_seat < 16) ? uint8_t(1u << self_seat) : 0u;
    return uint8_t(announced | (previous & uint8_t(~self)));
}

// Rollback ring/prediction safety (pure). k = set + delay is the snapshot step needed to correct set.
inline bool prediction_snapshot_evicted(uint32_t pred_set, int pred_delay, uint32_t next_step, uint32_t ring_size) {
    const uint32_t k = pred_set + uint32_t(pred_delay);
    return uint32_t(next_step - k) >= ring_size && uint32_t(next_step - k) < 0x80000000u;
}
// Hold before saving next_step would overwrite the snapshot needed by the oldest unresolved prediction.
inline bool must_hold_for_prediction(uint32_t oldest_pred_set, int oldest_pred_delay, uint32_t next_step, uint32_t ring_size) {
    const uint32_t k = oldest_pred_set + uint32_t(oldest_pred_delay);
    // Saving slot for next_step overwrites same slot as k when next_step == k + ring_size.
    return uint32_t(next_step - k + 1u) >= ring_size && uint32_t(next_step - k) < 0x80000000u;
}

// B: accept correction even when local prediction is off, if we still have rollback state.
inline bool should_accept_correction(bool rollback_mode, bool has_snapshot_for_set) {
    return rollback_mode && has_snapshot_for_set;
}

enum class RevisionAction : uint8_t { IgnoreSame, IgnoreStaleReorder, IgnoreTooOld, Accept };
struct RevisionDecision {
    RevisionAction action = RevisionAction::IgnoreSame;
    bool can_apply_correction = false; // correction mode allows rollback and snapshot exists
};

// Pure decision for a remote revision (B+C).
inline RevisionDecision on_remote_revision(bool same_as_current, bool too_old, uint32_t incoming_hash,
                                           bool has_last_applied_hash, uint32_t last_applied_hash,
                                           bool correction_mode, bool has_snapshot) {
    RevisionDecision d;
    if (same_as_current) { d.action = RevisionAction::IgnoreSame; return d; }
    if (too_old) { d.action = RevisionAction::IgnoreTooOld; return d; }
    if (has_last_applied_hash && incoming_hash == last_applied_hash) { d.action = RevisionAction::IgnoreStaleReorder; return d; }
    d.action = RevisionAction::Accept;
    d.can_apply_correction = correction_mode && has_snapshot;
    return d;
}

// C: reordered UDP guard (no wire change). Accept a revision only when payload differs from the
// last accepted payload for that set/aid. Residual risk: a true duplicate-different-old revision
// that equals neither current nor last-accepted cannot be distinguished without a sequence number.
inline uint32_t payload_hash(const uint8_t* p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

inline bool should_accept_revision_hash(const uint8_t* cur, const uint8_t* incoming, size_t n, uint32_t last_applied_hash, bool has_last_applied) {
    const uint32_t in_h = payload_hash(incoming, n);
    if (std::memcmp(cur, incoming, n) == 0) return false;
    if (has_last_applied && in_h == last_applied_hash) return false;
    return true;
}

// Convenience (kept for tests): compare by bytes.
inline bool should_accept_revision(const uint8_t* cur, const uint8_t* incoming, size_t n, const uint8_t* last_applied, bool has_last_applied) {
    if (std::memcmp(cur, incoming, n) == 0) return false;
    if (has_last_applied && std::memcmp(last_applied, incoming, n) == 0) return false;
    return true;
}

}  // namespace kq9e::net
