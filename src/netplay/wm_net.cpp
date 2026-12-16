// A native stand-in for the ARM7 wireless service (WM) and for WM DataSharing, over the relay.
//
// The game's ARM9 WM library sends commands to the ARM7 as PXI tag-10 words (a pointer to a 0x100-byte command block)
// and the ARM7 answers through one callback buffer (the ENABLE command's third argument), one callback at a time:
// it sets bit 0 of the halfword at 0x02FFFF96, sends the buffer's address with tag 10, and the ARM9's WmReceiveFifo
// clears the bit when done. The ARM7 also keeps a status block (ENABLE's second argument) that the ARM9 library
// reads. This file answers the commands the game uses the way a real session recorded in this build does, with the
// other players' consoles learned from the relay instead of the radio.
//
// DataSharing (the game's per-frame exchange of 56 bytes per player) is replaced at function level by a lockstep:
// every console sends its payload for step k, and Step returns the full set for step k - N on every console.
#include "wm_net.hpp"

#ifndef KQ9E_DEV_NET_SWITCHES
#define KQ9E_DEV_NET_SWITCHES 1
#endif

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cctype>
#include <cstdio>
#include <functional>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <thread>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif
#include <vector>

#include "net_client.hpp"
#include "ntr/nitro.h"
#include "ntr/runtime.hpp"
#include "protocol.hpp"
#include "region_compat.hpp"
#include "../kq9e_hooks.hpp"
#include "desync_blocks.hpp"

namespace kq9e::net {

namespace {

unsigned g_game_region_tag = 1;
const kq9e::GameAddresses* g_addresses = &kq9e::kUsaGameAddresses;
uint64_t tagged_mod_hash(uint64_t hash) {
    return (uint64_t(g_game_region_tag) << 62) | (hash & kModHashPayloadMask);
}
std::string region_pair(uint64_t a, uint64_t b) {
    if (kq9e::net::different_game_region(a, b)) return "Rooms are per game region (USA/Europe).";
    return {};
}

static uint64_t now_us();  // forward declaration (defined later in this TU)
static bool rbdbg_on();  // forward declaration (defined later in this TU)

// ---- constants ----
constexpr uint32_t kTagWm = 10;

enum Api : uint16_t {
    kApiReset = 0x01, kApiEnable = 0x03, kApiDisable = 0x04, kApiPowerOn = 0x05, kApiPowerOff = 0x06,
    kApiSetPParam = 0x07, kApiStartParent = 0x08, kApiEndParent = 0x09, kApiEndScan = 0x0B,
    kApiStartConnect = 0x0C, kApiDisconnect = 0x0D, kApiStartMp = 0x0E, kApiSetMpData = 0x0F, kApiEndMp = 0x10,
    kApiSetGameInfo = 0x18, kApiMeasureChannel = 0x1E, kApiStartScanEx = 0x26, kApiIndication = 0x80,
};

enum WmState : uint16_t {
    kStReady = 1, kStIdle = 2, kStScan = 5, kStParent = 7, kStChild = 8, kStMpParent = 9, kStMpChild = 10,
};

constexpr uint32_t kErrNoDataset = 5;
constexpr int kBssDescSize = 0x66;
constexpr int kPayloadSize = 56;
constexpr int kMaxAids = 4;

// A WMBssDesc as a real parent's beacon produced it (only bssid and the game info change).
constexpr uint32_t kBssTemplate[] = {
    0x00800033, 0x00000000, 0x00000000, 0, 0, 0, 0, 0, 0, 0, 0, 0x00030021, 0x00d50003, 0x00010002, 0x00000000,
    0x00000026, 0x00010001, 0x00000000, 0x01160014, 0x003800e4,
};

// The desync check hashes sampled 256-byte main-RAM blocks every second into kHashRegions groups; consoles compare.
constexpr int kHashRegions = 64;
constexpr uint32_t kHashEvery = 60;  // steps
constexpr int kRbdbgMaxBlocks = 64;  // Diagnostic (KQ9E_NET_RBDBG=1): cap on blocks dumped per desync event
std::vector<uint16_t> g_desync_blocks = build_desync_blocks(false);

// Masked bytes in [begin, end) are skipped by the per-region hash and retained for masked-byte diagnostics.
// Their containing blocks remain hashed; only those byte contributions are omitted.
static bool is_hash_masked(uint32_t addr) {
    for (const auto& m : g_addresses->netplay.mask_ranges) {
        if (addr < m.begin || addr >= m.end) continue;
        if (m.stride == 0 || ((addr - m.begin) % m.stride) < m.len) return true;
    }
    return false;
}

static inline uint8_t read_guest_u8(const NtrCpu* c, uint32_t addr) {
    const uint8_t* page = c->read_pages[addr >> 12];
    return page ? page[addr & 0xFFFu] : 0u;
}

// Remote-player off-screen indicator entities (type 0x10):
// - subtype 0x00 (fn_main_02063194): camera-following indicator manager (+50/+54 track local camera 0x0212C628+32/34).
// - subtype 0x01 (fn_main_020630cc -> fn_main_02076858(0x10, 1, seat)): per-remote-player indicator (+11 < 4).
// Dynamically allocated in the 0x80-byte entity pool (0x0212F870..0x02134870) on an AID-gated branch (0x0212C4E4).
static bool is_per_console_indicator_slot(const NtrCpu* c, uint32_t addr) {
    const uint32_t kEntityPoolBegin = g_addresses->netplay.entity_pool_begin;
    const uint32_t kEntityPoolEnd = g_addresses->netplay.entity_pool_end;
    static constexpr uint32_t kEntitySlotSize = 0x80u;
    if (addr < kEntityPoolBegin || addr >= kEntityPoolEnd) return false;
    const uint32_t slot_base = kEntityPoolBegin + ((addr - kEntityPoolBegin) / kEntitySlotSize) * kEntitySlotSize;
    if (read_guest_u8(c, slot_base + 9u) != 0x10u) return false;
    const uint8_t subtype = read_guest_u8(c, slot_base + 10u);
    return subtype == 0x00u || (subtype == 0x01u && read_guest_u8(c, slot_base + 11u) < 4u);
}

struct StateHash {
    std::array<uint32_t, kHashRegions> regions{};
    std::vector<uint8_t> masked;
};

// Diagnostic: KQ9E_NET_HASH_EVERY=1 hashes every step so the first divergence can be located.
static uint32_t hash_every() {
    static const uint32_t v = [] {
#if KQ9E_DEV_NET_SWITCHES
        const char* e = std::getenv("KQ9E_NET_HASH_EVERY");
        if (!e) return kHashEvery;
        const long n = std::strtol(e, nullptr, 10);
        return n > 0 ? uint32_t(n) : kHashEvery;
#else
        return kHashEvery;
#endif
    }();
    return v;
}

// ---- helpers ----
uint32_t rd32(NtrCpu* c, uint32_t a) { return ntr_rd32(c, a); }
uint16_t rd16(NtrCpu* c, uint32_t a) { return uint16_t(ntr_rd16(c, a)); }
void wr32(NtrCpu* c, uint32_t a, uint32_t v) { ntr_wr32(c, a, v); }
void wr16(NtrCpu* c, uint32_t a, uint32_t v) { ntr_wr16(c, a, v); }
void wr8(NtrCpu* c, uint32_t a, uint32_t v) { ntr_wr8(c, a, v); }

static std::string format_net_log(const char* fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int n = std::vsnprintf(nullptr, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) return std::string("net: (format error)");
    std::string body((size_t)n, '\0');
    va_list ap3;
    va_copy(ap3, ap);
    std::vsnprintf(body.data(), body.size() + 1, fmt, ap3);
    va_end(ap3);
    while (!body.empty() && body.back() == '\n') body.pop_back();
    return "net: " + body;
}

static std::function<void(const std::string&)> g_net_log_sink;

void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void log(const char* fmt, ...) {
    static const bool on = net_log_enabled();
    if (!on) return;
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "net: ");
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    if (g_net_log_sink) {
        try {
            va_list apc;
            va_start(apc, fmt);
            std::string sink_text = format_net_log(fmt, apc);
            va_end(apc);
            g_net_log_sink(sink_text);
        } catch (...) {
            // never let a sink failure propagate into the frame hook
        }
    }
}

void log_stderr(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void log_stderr(const char* fmt, ...) {
    static const bool on = net_log_enabled();
    if (!on) return;
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "net: ");
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
}

// log_always is defined at kq9e::net scope (see below) so net_client can call it.

// A callback for the ARM9: the words to write into the callback buffer (index, value) and status block changes.
struct Callback {
    std::vector<std::pair<int, uint32_t>> words;
    std::vector<std::pair<uint32_t, uint32_t>> status;  // offset, 32-bit value
    std::vector<std::pair<uint32_t, uint16_t>> status16;
};

struct Child {
    std::array<uint8_t, 6> mac{};
    int seat = -1;
    uint16_t aid = 0;
    uint32_t from_step = 0;
    uint64_t last_ms = 0;
};

struct RosterChange {
    uint32_t from;
    uint16_t bitmap;
};

struct RemoteParent {
    int seat = -1;
    uint32_t session = 0;
    std::array<uint8_t, 6> mac{};
    bool open = false;
    bool alive = true;  // false once the group ended (a player left): its children leave too
    int delay = 2;
    int menu_delay = 0;
    bool has_menu_delay = false;
    int rollback_mode = -1;  // absent on hosts that infer rollback from the delay
    // [MODS] Host's effective mod hash (0 = vanilla).
    uint64_t mod_hash = 0;
    bool has_mod_hash = false;
    std::vector<uint8_t> bss;
    std::vector<Child> children;
    std::vector<RosterChange> roster;
    uint64_t last_ms = 0;
};

// Accumulated microseconds spent inside ds_step_call's step wait loop during the current frame.
// ds_step_call adds to it; frame_tick reads and resets it each frame.
static uint64_t step_wait_us = 0;
static uint64_t outer_hold_us = 0;

// Diagnostic (KQ9E_NET_RBDBG=1): NtrCpu to dump blocks from for the desync check (set in desync_check).
static NtrCpu* rbdbg_cpu = nullptr;

class Service {
public:
    NetClient net;
    std::string name = "Player";
    int fixed_delay = 0;  // testing: KQ9E_NET_DELAY
    std::array<uint8_t, 6> mac{};
    bool wm_online = false;   // the game's WM was turned on while online: this file answers it until it is off
    bool wm_offline = false;  // the game's WM is on through the emulated hardware
    bool dead = false;        // the group ended (someone left): DataSharing gives no data, the game ends its session
    std::string event;
    uint64_t wait_since = 0;
    std::string waiting_for;
    NtrCpu* cpu = nullptr;  // for work between frames (while the game is held)

    // Held between frames: the next step needs a player's data that has not come. The game is not run (it never
    // sees the gap), the UI keeps going.
    HoldKind hold_kind = HoldKind::None;
    uint64_t hold_since = 0, hold_sent_ms = 0;
    std::string hold_who;
    int hold_left = 0;
    uint32_t ended_session = 0;  // a group this console left: tell its host if it still counts us
    uint32_t hosted_session = 0;  // the last group this console made: players it dropped are told so when they return
    uint64_t drop_reply_ms = 0;
    uint64_t bye_reply_ms = 0;

    // ---- Rollback (docs/ROLLBACK.md) ----
    // During play, a step whose data has not come runs on guessed payloads; when the real ones differ, the machine
    // goes back to the state saved before that step and runs forward again (the frame driver: rollback_point()).
    bool rb_pref = false;      // this player wants rollback (setting)
    bool rb_capable = false;   // this build/runtime can save states
    std::map<int, bool> rb_peer;  // what each seat reported (kPaths flags)
    // [MODS] Local and per-seat mod hashes (0 = vanilla) + one-shot mismatch warning suppression.
    uint64_t local_mod_hash = 0;
    std::string local_mod_summary = "vanilla";
    std::map<int, uint64_t> peer_mods;
    std::map<int, uint32_t> warned_mod_parent;
    std::map<int, uint32_t> warned_mod_child;
    struct Pred {
        uint16_t mask = 0;  // AIDs guessed in this set
        int delay = 0;      // ds_delay in effect when this set was guessed
        std::array<std::array<uint8_t, kPayloadSize>, kMaxAids> p{};
    };
    std::map<uint32_t, Pred> preds;           // by set step (js)
    std::map<uint32_t, uint32_t> superseded_rev; // (step<<8|aid) -> hash of payload superseded by an accepted correction
    uint32_t rb_target = UINT32_MAX;          // earliest set whose guess turned out wrong
    int rb_target_delay = 2;                 // ds_delay in effect when rb_target was set
    static constexpr uint32_t kRbWindow = 8;  // steps guessed ahead at most (then hold)
    bool rb_disabled = false;                 // turned off for this group (a replay did not match)
    // This PC cannot keep up with saving every frame and re-running after wrong guesses: rollback off for the rest of
    // the session (told to the others, so the next group uses the normal delay). Pending: no new guesses are made
    // until the ones still open are settled, then it switches off (switching with open guesses would desync).
    bool rb_too_slow = false, rb_slow_pending = false;
    bool rb_off_pending = false;  // the setting was turned off while guesses were open: same, then rb_pref = false
    double rb_save_ema_ms = 0;
    uint64_t rb_saves = 0;
    std::deque<uint64_t> rb_slow_episodes;    // when re-runs took too long (ms), the last 10 s
    uint64_t rb_rollbacks = 0, rb_frames_rerun = 0, rb_guessed = 0, rb_held = 0, rb_revised = 0;
    uint64_t hash_checks = 0, hash_mismatches = 0;

    bool group_rollback = false;  // immutable from StartParent / admission until reset_group
    bool offers_rollback() const { return rb_pref && rb_capable && !rb_too_slow; }
    bool new_group_rollback() const {
        if (!offers_rollback()) return false;
        for (int seat = 0; seat < kMaxSeats; ++seat) {
            if (seat == net.seat() || !(net.seat_mask() & (1u << seat))) continue;
            auto it = rb_peer.find(seat);
            if (it == rb_peer.end() || !it->second) return false;
        }
        return true;
    }
    // Full prediction mode: may guess missing payloads.
    bool rb_mode() const {
        return rb_pref && rb_capable && !rb_disabled && !rb_too_slow && wm_online && ds_running && ds_step_known && group_rollback &&
               !dead && (parent || connected);
    }
    // Correction mode: may still apply a peer's revised payload by rolling back to a saved snapshot,
    // even when local prediction is off/slow. Does NOT permit guessing new payloads.
    bool rb_can_correct() const {
        return rb_capable && !rb_disabled && wm_online && ds_running && ds_step_known && group_rollback &&
               !dead && (parent || connected);
    }

    // A player's payload `ahead` steps after a real one: the same buttons held, the link frame counter advanced, the
    // button history shifted (the payload: +6 buttons now, +8..+15 the 4 frames before, +16 the link frame counter).
    static std::array<uint8_t, kPayloadSize> guess(const std::array<uint8_t, kPayloadSize>& from, uint32_t ahead) {
        std::array<uint8_t, kPayloadSize> g = from;
        auto h = [&](int o) { return uint16_t(g[size_t(o)] | g[size_t(o + 1)] << 8); };
        auto put = [&](int o, uint16_t v) {
            g[size_t(o)] = uint8_t(v);
            g[size_t(o + 1)] = uint8_t(v >> 8);
        };
        const uint16_t cur = h(6);
        uint16_t hist[4] = {h(8), h(10), h(12), h(14)};  // 1..4 frames before
        for (uint32_t i = 0; i < ahead && i < 4; i++) {
            hist[3] = hist[2];
            hist[2] = hist[1];
            hist[1] = hist[0];
            hist[0] = cur;
        }
        for (int i = 0; i < 4; i++) put(8 + 2 * i, hist[i]);
        const uint32_t fr = link_frame(g) + ahead;
        for (int i = 0; i < 4; i++) g[size_t(16 + i)] = uint8_t(fr >> (8 * i));
        return g;
    }

    // A payload of a player in play (a stage): link state 0x50 and the payload builder's "in play" byte. In menus
    // the payload carries menu data, which depends on the other players: no guessing there.
    static bool in_play(const std::array<uint8_t, kPayloadSize>& p) { return p[4] == 0x50 && p[5] == 1; }

    static uint32_t link_frame(const std::array<uint8_t, kPayloadSize>& p) {
        return uint32_t(p[16]) | uint32_t(p[17]) << 8 | uint32_t(p[18]) << 16 | uint32_t(p[19]) << 24;
    }

    // The latest real payload of `aid` before set `js`, if guessing from it is sound: within the window, and the
    // player is in play (its link frame counter advances one per step; in menus it does not, and menus wait).
    const std::array<uint8_t, kPayloadSize>* guess_base(int aid, uint32_t js, uint32_t& base) const {
        const uint16_t bit = uint16_t(1u << aid);
        auto it = steps.lower_bound(js);
        const std::array<uint8_t, kPayloadSize>* last = nullptr;
        uint32_t last_st = 0;
        while (it != steps.begin()) {
            --it;
            if (!(it->second.present & bit)) continue;
            if (!last) {
                last = &it->second.p[size_t(aid)];
                last_st = it->first;
                if (js - last_st > kRbWindow) return nullptr;
                continue;
            }
            const auto& prev = it->second.p[size_t(aid)];
            const uint32_t f1 = link_frame(*last), f0 = link_frame(prev);
            if (!in_play(*last) || !in_play(prev) || f1 == 0 || f1 - f0 != last_st - it->first) return nullptr;
            base = last_st;
            return last;
        }
        return nullptr;
    }

    // Guesses the missing payloads of set `js`; false if one cannot be guessed (then the game waits, as without
    // rollback).
    bool guess_set(uint32_t js, uint16_t missing, Pred& out) const {
        out.mask = missing;
        out.delay = ds_delay;
        // This console in play too (its latest payload: this step's once made, else the one before).
        const int me = parent ? 0 : my_aid;
        auto mine = steps.find(ds_step);
        if (mine == steps.end() || !(mine->second.present & (1u << me))) mine = steps.find(ds_step - 1);
        if (mine == steps.end() || !(mine->second.present & (1u << me)) || !in_play(mine->second.p[size_t(me)])) return false;
        for (int a = 0; a < kMaxAids; a++) {
            if (!(missing & (1u << a))) continue;
            uint32_t base = 0;
            const auto* from = guess_base(a, js, base);
            if (!from) return false;
            out.p[size_t(a)] = guess(*from, js - base);
        }
        return true;
    }

    void rb_debug(uint32_t js, uint16_t missing) const {
#if KQ9E_DEV_NET_SWITCHES
        if (static const bool dbg = std::getenv("KQ9E_RB_DEBUG") != nullptr; dbg && ds_step % 30 == 0) {
#else
        if (false) {
#endif
                    auto mine = steps.find(ds_step);
                    const int me = parent ? 0 : my_aid;
                    std::string why = "step " + std::to_string(ds_step) + " js " + std::to_string(js) + " missing " +
                                      std::to_string(missing);
                    if (mine != steps.end()) {
                        char b[64];
                        std::snprintf(b, sizeof b, " mine %02x %02x f%u", mine->second.p[size_t(me)][4],
                                      mine->second.p[size_t(me)][5], link_frame(mine->second.p[size_t(me)]));
                        why += b;
                    }
                    for (int a = 0; a < kMaxAids; a++) {
                        if (!(missing & (1u << a))) continue;
                        int n = 0;
                        for (auto it = steps.lower_bound(js); it != steps.begin() && n < 3;) {
                            --it;
                            if (!(it->second.present & (1u << a))) continue;
                            char b[64];
                            std::snprintf(b, sizeof b, " [aid%d st%u %02x %02x f%u]", a, it->first, it->second.p[size_t(a)][4],
                                          it->second.p[size_t(a)][5], link_frame(it->second.p[size_t(a)]));
                            why += b;
                            n++;
                        }
                    }
                    log("rb no guess: %s\n", why.c_str());
                }
    }

    // What the frame driver saves with each state: this layer's part of what the game sees.
    struct Snap {
        int frame = 0, beacon_timer = 0, state_timer = 0;
        std::deque<Callback> queue;
        uint32_t ds_step = 0;
        bool ds_step_known = false;
        int ds_delay = 0;
    };
    void rb_save(Snap& s) const {
        s.frame = frame;
        s.beacon_timer = beacon_timer;
        s.state_timer = state_timer;
        s.queue = queue;
        s.ds_step = ds_step;
        s.ds_step_known = ds_step_known;
        s.ds_delay = ds_delay;
    }
    void rb_load(const Snap& s) {
        frame = s.frame;
        beacon_timer = s.beacon_timer;
        state_timer = s.state_timer;
        queue = s.queue;
        ds_step = s.ds_step;
        ds_step_known = s.ds_step_known;
        ds_delay = s.ds_delay;
        if (delay_latched) ds_delay = menu_delay;  // rollback restore keeps the latched delay
    }

    // Desync check
    std::map<uint32_t, StateHash> my_hashes;               // by step
    std::map<int, std::map<uint32_t, StateHash>> their_hashes;  // by seat, step
    std::map<int, int> desync_strikes;
    bool desync_warned = false;
    bool rbdbg_first_logged = false;

    // Scene-transition instrumentation (measurement only).
    struct TransPending {
        int seat = 0;
        bool old_ip = false, new_ip = false;
        uint32_t old_lf = 0, new_lf = 0;
    };
    std::vector<TransPending> trans_pending;
    std::array<bool, kMaxAids> trans_have{};
    std::array<bool, kMaxAids> trans_last_ip{};
    std::array<uint32_t, kMaxAids> trans_last_lf{};
    std::array<uint64_t, kMaxAids> trans_win_start{};
    std::array<int, kMaxAids> trans_win_count{};
    std::array<bool, kMaxAids> trans_suppressed{};
    std::array<bool, kMaxAids> trans_suppress_noted{};

    void note_real_payload(int aid, const std::array<uint8_t, kPayloadSize>& pl) {
        if (aid < 0 || aid >= kMaxAids) return;
        const bool ip = in_play(pl);
        const uint32_t lf = link_frame(pl);
        if (!trans_have[aid]) {
            trans_have[aid] = true;
            trans_last_ip[aid] = ip;
            trans_last_lf[aid] = lf;
            return;
        }
        const bool ip_changed = (trans_last_ip[aid] != ip);
        const bool link_reset = (!ip_changed) && (lf < trans_last_lf[aid]);
        const bool old_ip = trans_last_ip[aid];
        const uint32_t old_lf = trans_last_lf[aid];
        trans_last_ip[aid] = ip;
        trans_last_lf[aid] = lf;
        if (!ip_changed && !link_reset) return;
        trans_pending.push_back({aid, old_ip, ip, old_lf, lf});
    }

    // Room chat
    std::deque<ChatLine> chat;
    int chat_unread = 0;

    // WM state
    uint32_t status = 0, cb_buf = 0;
    uint16_t state = 0;
    std::deque<Callback> queue;
    int frame = 0;

    // parent
    bool parent = false;
    uint32_t session = 0;
    uint32_t pparam = 0;
    uint32_t ginfo_ptr = 0;
    uint16_t ginfo_len = 0;
    uint16_t parent_size = 0xE4, child_size = 0x38;
    int beacon_timer = 0;
    bool entry_open = true;  // WM_SetEntry: the group takes new players
    bool play_started = false;  // latched once the group has closed entry (stage/room begun); stays closed for the session
    std::vector<Child> children;

    // child
    uint32_t scan_buf = 0;
    int scan_timer = -1;
    uint64_t scan_start_ms = 0;
    bool scan_retry_logged = false;
    uint32_t scan_wait_ms = 3000;  // KQ9E_NET_SCAN_WAIT_MS (default 3000)
    bool connecting = false, connected = false;
    std::array<uint8_t, 6> target{};
    uint32_t target_session = 0;
    uint16_t my_aid = 0;
    std::map<int, RemoteParent> parents;  // by seat

    // DataSharing lockstep
    bool ds_running = false;
    uint32_t ds_step = 0;        // next step this console sends
    bool ds_step_known = false;
    uint32_t ds_first_set = 0;   // the first set this console returns
    int ds_delay = 2;
    int menu_delay = 4;        // RTT-derived delay negotiated at admission and frozen for the session
    // Rollback input-delay policy. 0 = today's behaviour (RTT-derived delay), 1 = latch 2 whenever
    // the group runs rollback, 2 = benchmark the savestate cost at admission and latch 2 only if the
    // machine can clearly keep up. Overridable with KQ9E_RB_DELAY for testing; the two builds ship
    // with 1 and 2 as their compiled default.
    static constexpr int kDefaultRbDelayPolicy = 2;
    static int rb_delay_policy() {
        static const int p = [] {
            const char* e = std::getenv("KQ9E_RB_DELAY");
            if (!e || !e[0]) return kDefaultRbDelayPolicy;
            const int v = std::atoi(e);
            return (v >= 0 && v <= 2) ? v : kDefaultRbDelayPolicy;
        }();
        return p;
    }
    bool delay_latched = false;  // true once the session delay has been negotiated; never resampled afterwards
    uint16_t ds_aids = 0xF;
    std::vector<RosterChange> roster;
    struct StepData {
        std::array<std::array<uint8_t, kPayloadSize>, kMaxAids> p{};
        uint16_t present = 0;
        int delay = 0;  // ds_delay when this set was consumed; 0 = not consumed yet
    };
    std::map<uint32_t, StepData> steps;
    int state_timer = 0;

    // ---------------------------------------------------------------------------------------------------------
    std::mt19937 rng{std::random_device{}()};

    Service() { mac = {0x00, 0x09, 0xBF, uint8_t(rng()), uint8_t(rng()), uint8_t(rng())}; log_always("rollback delay policy: %s (KQ9E_RB_DELAY overrides)\n",
               rb_delay_policy() == 1 ? "lowdelay" : rb_delay_policy() == 2 ? "measured" : "auto"); }

    // The delay to latch for a group that is about to start DataSharing. `want_rollback` is the
    // group's rollback mode (group_rollback), not rb_mode(): the latter needs ds_running, which is
    // false at admission.
    int latch_delay(bool want_rollback) {
        switch (rb_delay_policy()) {
        case 1:
            return want_rollback ? 2 : auto_delay();
        case 2: {
            if (!want_rollback) return auto_delay();
            // Savestate cost is the whole machine (~19 MB), so it barely changes between the lobby
            // and gameplay. Twenty saves is ~150 ms of setup and predicts the steady-state cost.
            const double ms = measure_save_ms(20);
            const bool fast = ms > 0.0 && ms < kBdFastSaveMs * slow_scale();
            log_always("rollback delay: savestate %.2f ms, %s -> delay %d\n",
                       ms, fast ? "fast enough" : "too slow", fast ? 2 : auto_delay());
            return fast ? 2 : auto_delay();
        }
        default:
            return auto_delay();
        }
    }
    static constexpr double kBdFastSaveMs = 4.0;
    double measure_save_ms(int n);

    // The delay a group gets: the worst peer-to-peer round trip (for relay paths, seat_ping(a) + seat_ping(b);
    // for direct paths, direct_rtt(a, b)), converted to frames (ceil(rtt / 16.67 ms)) plus 1 frame for jitter,
    // clamped 2..12. Lockstep needs a full round trip of input delay so neither peer stalls waiting for the other.
    int auto_delay() const {
        if (fixed_delay) return std::clamp(fixed_delay, 2, 12);
        const int me = net.seat();
        auto rtt = [&](int a, int b) {  // a direct round trip between two seats, -1 if they go through the relay
            int v = -1;
            if (a == me) v = net.direct_rtt(b);
            else if (b == me) v = net.direct_rtt(a);
            auto it = paths.find(a);
            if (it != paths.end() && it->second[size_t(b)] >= 0) v = std::max(v, it->second[size_t(b)]);
            it = paths.find(b);
            if (it != paths.end() && it->second[size_t(a)] >= 0) v = std::max(v, it->second[size_t(a)]);
            return v;
        };
        int worst = -1;
        for (int a = 0; a < kMaxSeats; a++)
            for (int b = a + 1; b < kMaxSeats; b++) {
                if (!(net.seat_mask() & (1u << a)) || !(net.seat_mask() & (1u << b))) continue;
                const int d = rtt(a, b);
                int pair_rtt;
                if (d >= 0) pair_rtt = d;
                else if (net.seat_ping(a) >= 0 && net.seat_ping(b) >= 0) pair_rtt = net.seat_ping(a) + net.seat_ping(b);
                else continue;
                worst = std::max(worst, pair_rtt);
            }
        if (worst < 0) {  // alone in the room: as if a player like this one joined
            if (me < 0 || net.seat_ping(me) < 0) return 4;
            worst = net.seat_ping(me) * 2;
        }
        return std::clamp(int((worst * 60 + 999) / 1000) + 1, 2, 12);
    }

    // Each player's direct round trips to the others (kPaths), by seat; -1 = through the relay.
    std::map<int, std::array<int, kMaxSeats>> paths;
    uint64_t paths_sent_ms = 0;
    void send_paths() {
        const uint64_t t = now_ms();
        if (t - paths_sent_ms < 2000 || !net.joined()) return;
        paths_sent_ms = t;
        Writer w;
        w.u8(kPaths);
        for (int s = 0; s < kMaxSeats; s++) w.u16(net.direct_rtt(s) >= 0 ? uint16_t(net.direct_rtt(s)) : 0xFFFF);
        w.u8(2 | (offers_rollback() ? 1 : 0));  // bit 1: understands explicit group mode
        // [MODS] Broadcast active mod hash in room keepalive paths packet.
        w.u64(local_mod_hash);
        net.send(w.b);
    }
    void on_paths(int seat, Reader& r) {
        std::array<int, kMaxSeats> v{};
        for (int& x : v) {
            const uint16_t u = r.u16();
            x = u == 0xFFFF ? -1 : u;
        }
        const uint8_t flags = r.u8();
        uint64_t mh = 0;
        bool has_mh = false;
        if (r.remaining() >= 8) {
            mh = r.u64();
            has_mh = true;
        }
        if (!r.bad && seat >= 0 && seat < kMaxSeats) {
            paths[seat] = v;
            rb_peer[seat] = (flags & 3) == 3;
            // [MODS] Track peer mod hash (older clients without this field default to 0 / vanilla).
            peer_mods[seat] = has_mh ? mh : 0;
        }
    }

    std::string seat_name(int seat) const {
        const std::string& n = seat >= 0 ? net.seat_name(seat) : std::string();
        return n.empty() ? "a player" : n;
    }

    // Everything about the running group goes away (a new StartParent or StartConnect starts over).
    void reset_group() {
        parent = connecting = connected = false;
        group_rollback = false;
        children.clear();
        roster.clear();
        steps.clear();
        ds_running = ds_step_known = false;
        dead = false;
        play_started = false;
        wait_since = 0;
        my_hashes.clear();
        their_hashes.clear();
        pending_hashes.clear();
        preds.clear();
        rb_target = UINT32_MAX;
        rb_disabled = false;
        if (rb_slow_pending) rb_too_slow = true;  // the group ended first: nothing open any more
        if (rb_off_pending) rb_pref = false;
        rb_slow_pending = rb_off_pending = false;
        rb_slow_episodes.clear();
        desync_strikes.clear();
        desync_warned = false;
        rbdbg_first_logged = false;
        // A genuinely new session: drop the negotiated delay latch so it can be taken again.
        delay_latched = false;
        ds_delay = 2;
        menu_delay = 4;
        // Clear any pending scan retry state so a deferred callback cannot outlive the scan.
        scan_timer = -1;
        scan_start_ms = 0;
        scan_retry_logged = false;
    }

    uint32_t mac_lo() const { return uint32_t(mac[0]) | uint32_t(mac[1]) << 8 | uint32_t(mac[2]) << 16 | uint32_t(mac[3]) << 24; }
    static uint32_t mac_lo(const std::array<uint8_t, 6>& m) {
        return uint32_t(m[0]) | uint32_t(m[1]) << 8 | uint32_t(m[2]) << 16 | uint32_t(m[3]) << 24;
    }
    static uint32_t mac_hi(const std::array<uint8_t, 6>& m) { return uint32_t(m[4]) | uint32_t(m[5]) << 8; }
    uint32_t sizes() const { return uint32_t(child_size) << 16 | parent_size; }

    void push(Callback cb) { queue.push_back(std::move(cb)); }

    Callback simple(uint16_t api) {
        Callback cb;
        cb.words = {{0, api}};
        return cb;
    }

    // ---- delivery: one callback at a time, when the ARM9 has taken the previous one ----
    void deliver(NtrCpu* c) {
        if (queue.empty() || !cb_buf) return;
        if (rd16(c, g_addresses->netplay.busy_flag) & 1) return;
        Callback& cb = queue.front();
        for (auto& [off, v] : cb.status) wr32(c, status + off, v);
        for (auto& [off, v] : cb.status16) wr16(c, status + off, v);
        for (auto& [i, v] : cb.words) wr32(c, cb_buf + uint32_t(i) * 4, v);
        wr16(c, g_addresses->netplay.busy_flag, rd16(c, g_addresses->netplay.busy_flag) | 1);
        if (!ntr::nitro::ipc_send_from_arm7(c, kTagWm | (cb_buf << 6))) {
            wr16(c, g_addresses->netplay.busy_flag, rd16(c, g_addresses->netplay.busy_flag) & ~1u);
            return;  // FIFO full: try again later
        }
        queue.pop_front();
    }

    // ---- commands from the ARM9 ----
    void command(NtrCpu* c, uint32_t block) {
        uint32_t a[16];
        for (int i = 0; i < 16; i++) a[i] = rd32(c, block + uint32_t(i) * 4);
        const uint16_t api = uint16_t(a[0]);
        wr16(c, block, rd16(c, block) | 0x8000);  // the block is free again
        log("cmd %02x %08x %08x %08x\n", api, a[1], a[2], a[3]);
        switch (api) {
        case kApiEnable: {
            status = a[2];
            cb_buf = a[3];
            Callback cb = simple(api);
            cb.status = {{0x000, kStReady}, {0x040, 0x00f00104}, {0x044, 0x000003e8}, {0x048, 0x0000020b},
                         {0x058, 0x00010001}, {0x05c, 6}, {0x1ec, 0x00010000}, {0x7c0, 0x00010001}, {0x7c4, 6}};
            for (uint32_t o = 0x1f8; o <= 0x2f4; o += 4) cb.status.push_back({o, 0x00010001});
            state = kStReady;
            push(cb);
            return;
        }
        case kApiPowerOn: {
            Callback cb = simple(api);
            cb.status = {{0x000, kStIdle}, {0x020, 0x38382e32}, {0x024, 0x0030302e}, {0x028, 0x0003c340},
                         {0x02c, 0x5b1a006d}, {0x0e0, mac_lo()}, {0x1ec, 0x00010002}, {0x1f4, 0x10413ffe},
                         {0x7b8, 0x001ff621}};
            cb.status16 = {{0x0e4, uint16_t(mac[4] | mac[5] << 8)}};
            state = kStIdle;
            push(cb);
            return;
        }
        case kApiMeasureChannel: {
            Callback cb = simple(api);
            cb.words.push_back({2, a[1] >> 16});  // the channel measured; busy ratio 0
            cb.status = {{0x0c4, 0x00010000}};
            cb.status16 = {{0x0e6, 2}};
            push(cb);
            return;
        }
        case kApiSetPParam: {
            pparam = a[1];
            for (uint32_t o = 0; o < 0x38; o += 4) wr32(c, status + 0xe8 + o, rd32(c, pparam + o));
            parent_size = rd16(c, pparam + 0x34);
            child_size = rd16(c, pparam + 0x36);
            ginfo_ptr = rd32(c, pparam);
            ginfo_len = rd16(c, pparam + 4);
            Callback cb = simple(api);
            cb.words.push_back({2, 0x0d});
            push(cb);
            return;
        }
        case kApiStartParent: {
            reset_group();
            parent = true;
            group_rollback = new_group_rollback();
            session = uint32_t(rng()) | 1;
            hosted_session = session;
            entry_open = true;
            state = kStParent;
            Callback cb;
            cb.words = {{0, api}, {1, 0}, {2, 0}, {11, sizes()}};
            const uint32_t s = sizes(), s2 = uint32_t(child_size + 2) << 16 | uint32_t(parent_size + 4);
            cb.status = {{0x000, kStParent}, {0x030, s}, {0x034, s}, {0x038, s2}, {0x03c, s2}};
            cb.status16 = {{0x0e6, 1}};
            push(cb);
            beacon_timer = 6;
            return;
        }
        case kApiStartMp: {
            const bool child = state == kStChild;
            state = child ? kStMpChild : kStMpParent;
            Callback cb;
            cb.words = {{0, api}, {1, 0x0a}};
            cb.status = {{0x000, state}, {0x060, 1}, {0x070, a[2] << 16}, {0x074, a[1]}, {0x078, a[1] + a[2]},
                         {0x07c, a[3]}, {0x080, a[4]}, {0x0a0, 0x3c}, {0x0bc, child ? 0xffff0003u : 0xffff0000u},
                         {0x0c0, 0x00010001}};
            push(cb);
            return;
        }
        case kApiSetGameInfo: {
            ginfo_ptr = a[1];
            ginfo_len = uint16_t(a[2]);
            wr32(c, status + 0xe8, ginfo_ptr);
            wr32(c, status + 0xec, ginfo_len);
            push(simple(api));
            return;
        }
        case kApiStartScanEx: {
            scan_buf = a[1];
            state = kStScan;
            scan_timer = 6;  // ~3 channels x 31 ms
            scan_start_ms = now_ms();
            scan_retry_logged = false;
            return;
        }
        case kApiEndScan: {
            scan_timer = -1;
            scan_start_ms = 0;
            scan_retry_logged = false;
            state = kStIdle;
            Callback cb;
            cb.words = {{0, api}, {1, 0}};
            cb.status = {{0x000, kStIdle}};
            push(cb);
            return;
        }
        case kApiStartConnect: {
            reset_group();
            const uint32_t bss = a[1];
            for (int i = 0; i < 6; i++) target[size_t(i)] = uint8_t(ntr_rd8(c, bss + 4 + uint32_t(i)));
            target_session = 0;
            for (auto& [seat, p] : parents)
                if (p.mac == target) target_session = p.session;
            connecting = true;
            connected = false;
            Callback cb;
            cb.words = {{0, api}, {1, 0}, {2, 6u | 0x10410000u}};
            push(cb);
            state_timer = 0;
            return;
        }
        case 0x21: {  // SET_ENTRY: a[1] = new players allowed
            entry_open = a[1] != 0;
            if (!entry_open && !play_started) {
                play_started = true;
                log("entry closed: in play\n");
            } else {
                log("entry %s\n", entry_open ? "open" : "closed");
            }
            push(simple(api));
            return;
        }
        case kApiSetMpData: {
            // Only DataSharing sends MP data, and DataSharing is replaced: nothing should get here.
            Callback cb;
            cb.words = {{0, api}, {1, 0}};
            push(cb);
            return;
        }
        case kApiEndMp: {
            state = parent ? kStParent : kStChild;
            Callback cb = simple(api);
            cb.status = {{0x000, state}, {0x00c, 0}};
            push(cb);
            return;
        }
        case kApiEndParent: {
            send_bye();
            parent = false;
            state = kStIdle;
            children.clear();
            Callback cb = simple(api);
            cb.status = {{0x000, kStIdle}, {0x030, 0}, {0x034, 0}, {0x038, 0}, {0x03c, 0}, {0x0c0, 1}};
            cb.status16 = {{0x182, 0}};
            push(cb);
            return;
        }
        case kApiDisconnect:
        case kApiReset: {
            send_bye();
            connected = connecting = parent = false;
            children.clear();
            state = kStIdle;
            scan_timer = -1;
            scan_start_ms = 0;
            scan_retry_logged = false;
            Callback cb = simple(api);
            cb.status = {{0x000, kStIdle}, {0x00c, 0}, {0x030, 0}, {0x034, 0}, {0x038, 0}, {0x03c, 0}, {0x0c0, 1}};
            cb.status16 = {{0x182, 0}, {0x188, 0}};
            push(cb);
            return;
        }
        case kApiPowerOff: {
            state = kStReady;
            scan_timer = -1;
            scan_start_ms = 0;
            scan_retry_logged = false;
            Callback cb = simple(api);
            cb.status = {{0x000, kStReady}};
            push(cb);
            return;
        }
        case kApiDisable: {
            state = 0;
            reset_group();
            Callback cb = simple(api);
            cb.status = {{0x000, 0}};
            push(cb);
            return;
        }
        default:
            push(simple(api));
            return;
        }
    }

    // ---- the lobby over the relay ----
    std::vector<uint8_t> bss_desc(NtrCpu* c) {
        std::vector<uint8_t> b(kBssDescSize, 0);
        for (size_t i = 0; i < std::size(kBssTemplate); i++) std::memcpy(&b[i * 4], &kBssTemplate[i], 4);
        std::memcpy(&b[0x44], &g_addresses->netplay.group_id, sizeof(uint32_t));
        std::memcpy(&b[4], mac.data(), 6);
        if (pparam) {
            const uint32_t ggid = rd32(c, pparam + 8);
            const uint16_t tgid = rd16(c, pparam + 0xc);
            std::memcpy(&b[0x44], &ggid, 4);
            std::memcpy(&b[0x48], &tgid, 2);
        }
        const uint16_t len = std::min<uint16_t>(ginfo_len, uint16_t(kBssDescSize - 0x50));
        b[0x4a] = uint8_t(len);
        const uint16_t glen = uint16_t(0x10 + len);
        std::memcpy(&b[0x3c], &glen, 2);
        for (uint16_t i = 0; i < len; i++) b[0x50 + i] = uint8_t(ntr_rd8(c, ginfo_ptr + i));
        std::memcpy(&b[0x4c], &parent_size, 2);
        std::memcpy(&b[0x4e], &child_size, 2);
        return b;
    }

    void send_parent_state(NtrCpu* c) {
        Writer w;
        w.u8(kParentState);
        w.u32(session);
        w.bytes(mac.data(), 6);
        w.u8(entry_open && !dead && children.size() < 3 && !play_started ? 1 : 0);
        w.u8(dead ? 0 : 1);
        w.u8(uint8_t(ds_delay));
        w.u8(uint8_t(menu_delay));
        const auto b = bss_desc(c);
        w.u16(uint16_t(b.size()));
        w.bytes(b.data(), b.size());
        w.u8(uint8_t(children.size()));
        for (const Child& ch : children) {
            w.bytes(ch.mac.data(), 6);
            w.u8(uint8_t(ch.aid));
            w.u8(uint8_t(ch.seat));
            w.u32(ch.from_step);
        }
        const size_t n = std::min<size_t>(roster.size(), 8);
        w.u8(uint8_t(n));
        for (size_t i = roster.size() - n; i < roster.size(); i++) {
            w.u32(roster[i].from);
            w.u16(roster[i].bitmap);
        }
        // [MODS] Attach parent's active mod hash to group beacon state.
        w.u64(local_mod_hash);
        w.u8(group_rollback ? 1 : 0);
        net.send(w.b);
    }

    void send_child_state() {
        Writer w;
        w.u8(kChildState);
        w.u32(target_session);
        w.bytes(mac.data(), 6);
        w.bytes(target.data(), 6);
        // [MODS] Attach child's active mod hash to group join request.
        w.u64(local_mod_hash);
        w.u8(offers_rollback() ? 1 : 0);
        net.send(w.b);
    }

    void send_bye() {
        if (!parent && target_session) ended_session = target_session;
        Writer w;
        w.u8(kBye);
        w.u32(parent ? session : target_session);
        w.bytes(mac.data(), 6);
        net.send(w.b, true);  // through the relay: must not be lost
    }

    void on_parent_state(int seat, Reader& r) {
        RemoteParent p;
        p.seat = seat;
        p.session = r.u32();
        r.bytes(p.mac.data(), 6);
        p.open = r.u8() != 0;
        p.alive = r.u8() != 0;
        p.delay = r.u8();
        if (r.remaining() >= 1) {
            p.menu_delay = r.u8();
            p.has_menu_delay = true;
        } else {
            p.menu_delay = 0;
            p.has_menu_delay = false;
        }
        const uint16_t bl = r.u16();
        if (bl > 256) return;
        p.bss.resize(bl);
        r.bytes(p.bss.data(), bl);
        const int nc = r.u8();
        for (int i = 0; i < nc && i < 3; i++) {
            Child ch;
            r.bytes(ch.mac.data(), 6);
            ch.aid = r.u8();
            ch.seat = int8_t(r.u8());
            ch.from_step = r.u32();
            p.children.push_back(ch);
        }
        const int nr = r.u8();
        for (int i = 0; i < nr && i < 8; i++) {
            RosterChange rc;
            rc.from = r.u32();
            rc.bitmap = r.u16();
            p.roster.push_back(rc);
        }
        // [MODS] Read parent's mod hash if present.
        if (r.remaining() >= 8) {
            p.mod_hash = r.u64();
            p.has_mod_hash = true;
        }
        if (r.remaining()) p.rollback_mode = r.u8();
        if (r.bad) return;
        p.last_ms = now_ms();
        // A host that still counts this console in a group it left (it was away when we gave up): tell it again.
        if (ended_session && p.session == ended_session && !(parent && p.session == session) &&
            p.last_ms - bye_reply_ms > 500)
            for (const Child& ch : p.children)
                if (ch.mac == mac) {
                    bye_reply_ms = p.last_ms;
                    Writer w;
                    w.u8(kBye);
                    w.u32(ended_session);
                    w.bytes(mac.data(), 6);
                    net.send(w.b, true);  // through the relay: must not be lost
                }
        parents[seat] = p;
    }

    void on_child_state(NtrCpu* c, int seat, Reader& r) {
        const uint32_t want = r.u32();
        std::array<uint8_t, 6> cm{}, pm{};
        r.bytes(cm.data(), 6);
        r.bytes(pm.data(), 6);
        // [MODS] Read child's mod hash (defaults to 0 for legacy unmodded clients).
        const uint64_t child_mod_hash = r.remaining() >= 8 ? r.u64() : 0;
        const int offer = r.remaining() ? r.u8() : -1;
        if (r.bad || !parent || dead || pm != mac || (want && want != session)) return;
        // [MODS] Block mismatched mods from entering the DataSharing group so multiplayer cannot desync silently.
        if (child_mod_hash != local_mod_hash) {
            auto wit = warned_mod_child.find(seat);
            if (wit == warned_mod_child.end() || wit->second != session) {
                warned_mod_child[seat] = session;
                const std::string who = seat_name(seat);
                if (const std::string reason = region_pair(child_mod_hash, local_mod_hash); !reason.empty()) {
                    log_always("net: rejected join from %s (seat %d): %s\n", who.c_str(), seat, reason.c_str());
                    event = "Blocked " + who + " from joining: " + reason;
                } else {
                    log_always("mods: rejected join from %s (seat %d): mod hash %016llx != ours %016llx\n",
                        who.c_str(), seat, (unsigned long long)child_mod_hash, (unsigned long long)local_mod_hash);
                    event = "Blocked " + who + " from joining: mods do not match yours.";
                }
                add_chat({}, event, true);
            }
            return;
        }
        for (Child& ch : children)
            if (ch.mac == cm) {
                ch.last_ms = now_ms();
                return;
            }
        // A latched session must not admit latecomers even if the game reopens the entry.
        if (play_started) { log("admission refused: session in play\n"); return; }
        if (children.size() >= 3 || !entry_open) return;
        // Don't add a seat to the roster until its session-specific offer agrees.
        // A legacy peer could enable prediction independently at delay 2.
        if (want != session || offer < 0 || offer > 1 || (group_rollback && !offer)) return;
        uint16_t used = 1;
        for (const Child& ch : children) used |= uint16_t(1u << ch.aid);
        Child ch;
        ch.mac = cm;
        ch.seat = seat;
        for (uint16_t a = 1; a < kMaxAids; a++)
            if (!(used & (1u << a))) {
                ch.aid = a;
                break;
            }
        if (children.empty()) {
            if (!delay_latched) {
                menu_delay = latch_delay(group_rollback);
                ds_delay = menu_delay;  // frozen for the DataSharing session
                delay_latched = true;
                log_always("delay latched at admission: %d (me=%d ping=%d, peer=%d ping=%d direct_rtt=%d)\n", ds_delay, net.seat(),
                    net.seat_ping(net.seat()), seat, net.seat_ping(seat), net.direct_rtt(seat));
            } else {
                // Latch already taken: keep the negotiated delay for the lifetime of the group.
                ds_delay = menu_delay;
                log_always("admission declined to retune delay (latched %d)\n", menu_delay);
            }
        }
        // The child's data counts from a step far enough ahead that no console has used that set yet.
        ch.from_step = (ds_running ? ds_step : 0) + uint32_t(ds_delay) + 30;
        ch.last_ms = now_ms();
        children.push_back(ch);
        uint16_t bm = roster.empty() ? 1 : roster.back().bitmap;
        bm |= uint16_t(1u << ch.aid);
        roster.push_back({ch.from_step, bm});
        log("child %02x:%02x aid %d from step %u (now %u)\n", cm[4], cm[5], ch.aid, ch.from_step, ds_step);
        // As the real ARM7: an indication, then StartParent CONNECTED with the child's MAC and AID.
        Callback ind;
        ind.words = {{0, kApiIndication}, {1, 0x13}, {2, 2}, {11, sizes()}};
        push(ind);
        Callback cb;
        cb.words = {{0, kApiStartParent}, {1, 0x13}, {2, 7u | (uint32_t(cm[0]) | uint32_t(cm[1]) << 8) << 16},
                    {3, uint32_t(cm[2]) | uint32_t(cm[3]) << 8 | uint32_t(cm[4]) << 16 | uint32_t(cm[5]) << 24},
                    {4, ch.aid}, {11, sizes()}};
        const uint32_t mo = 0x122 + uint32_t(ch.aid) * 6;
        cb.status16 = {{mo, uint16_t(cm[0] | cm[1] << 8)}, {mo + 2, uint16_t(cm[2] | cm[3] << 8)},
                       {mo + 4, uint16_t(cm[4] | cm[5] << 8)}, {0x182, uint16_t(connected_bitmap())}};
        push(cb);
        send_parent_state(c);
    }

    uint16_t connected_bitmap() const {
        uint16_t b = 0;
        for (const Child& ch : children) b |= uint16_t(1u << ch.aid);
        return b;
    }

    void on_steps(int seat, Reader& r) {
        (void)seat;
        const uint32_t sess = r.u32();
        const uint8_t aid = r.u8();
        const int n = r.u8();
        if (aid >= kMaxAids) return;
        if (aid != 0 && sess == hosted_session && !in_my_group(sess, aid)) return;
        if (dead || sess != (parent ? session : target_session)) return;
        if (parent)
            for (Child& ch : children)
                if (ch.aid == aid) ch.last_ms = now_ms();
        for (int i = 0; i < n; i++) {
            const uint32_t st = r.u32();
            std::array<uint8_t, kPayloadSize> pl{};
            r.bytes(pl.data(), kPayloadSize);
            if (r.bad) return;
#if KQ9E_DEV_NET_SWITCHES
            if (static const bool dbg = std::getenv("KQ9E_RB_DEBUG") != nullptr; dbg) {
#else
            if (false) {
#endif
                auto pit = preds.find(st);
                if (pit != preds.end() && (pit->second.mask & (1u << aid)))
                    log("payload aid %u set %u for an open guess: %s%s\n", aid, st,
                        ds_running && (uint32_t(ds_step - st) > 64u && uint32_t(ds_step - st) < 0x80000000u) ? "too old, " : "",
                        (steps.count(st) && (steps[st].present & (1u << aid))) ? "already present" : "new");
            }
            if (ds_running && (uint32_t(ds_step - st) > 64u && uint32_t(ds_step - st) < 0x80000000u)) continue;  // long used
            StepData& sd = steps[st];
            if ((sd.present & (1u << aid)) && sd.p[aid] != pl && aid != my_aid_now()) {
                // C: reject stale reordered UDP revision equal to a previously superseded value.
                const uint32_t rev_key = (st << 8) | uint32_t(aid);
                auto rh = superseded_rev.find(rev_key);
                const bool has_prev = (rh != superseded_rev.end());
                const uint32_t in_hash = payload_hash(pl.data(), pl.size());
                if (has_prev && rh->second == in_hash) {
                    continue; // stale reorder of an older revision
                }
                // A player's payload revised after its rollback (see ds_step_call). Used already: roll back to it.
                const uint32_t old_hash = payload_hash(sd.p[aid].data(), sd.p[aid].size());
                sd.p[aid] = pl;
                superseded_rev[rev_key] = old_hash;
                note_real_payload(aid, pl);
                // Judge "already used" against the delay this set was consumed at. A set consumed on a
                // guess records it in `preds`; one consumed from real payloads records it in StepData.
                // Falling back to ds_delay keeps the old behaviour for any set with neither.
                auto pit = preds.find(st);
                const int used_delay = sd.delay ? sd.delay
                                     : (pit != preds.end() && pit->second.delay) ? pit->second.delay
                                     : ds_delay;
                if (uint32_t(ds_step - st) > uint32_t(used_delay)) {
                    // B: accept correction when correction-capable (even if local guessing is off).
                    // rollback_point() will apply if snapshot exists, or explicitly disable if not.
                    if (rb_can_correct()) {
                        if (st < rb_target) {
                            rb_target = st;
                            rb_target_delay = used_delay;
                        }
                    } else {
                        log("a payload for step %u changed after it was used (desync)\n", st);
                    }
                }
                continue;
            }
            if (!(sd.present & (1u << aid))) {
                sd.p[aid] = pl;
                sd.present |= uint16_t(1u << aid);
                note_real_payload(aid, pl);
                // A set that ran on a guess for this player: right, or roll back to it.
                auto pit = preds.find(st);
                if (pit != preds.end() && (pit->second.mask & (1u << aid))) {
                    if (pit->second.p[aid] != pl && st < rb_target) { rb_target = st; rb_target_delay = pit->second.delay ? pit->second.delay : ds_delay; }
                    pit->second.mask = uint16_t(pit->second.mask & ~(1u << aid));
                    if (!pit->second.mask && rb_target != st) preds.erase(pit);
                }
            }
        }
    }

    bool in_my_group(uint32_t sess, int aid) const {
        if (!parent || sess != session || dead) return false;
        for (const Child& ch : children)
            if (ch.aid == aid) return true;
        return false;
    }

    // A player this console's group dropped (away too long, or "Return to lobby") came back and still sends for that
    // group: tell it (also after the game has left its multiplayer menus).
    void drop_reply(const std::vector<uint8_t>& msg) {
        Reader r(msg.data() + 1, msg.size() - 1);
        const uint32_t sess = r.u32();
        const uint8_t aid = r.u8();
        if (r.bad || aid == 0 || aid >= kMaxAids || !hosted_session || sess != hosted_session) return;
        if (in_my_group(sess, aid) || now_ms() - drop_reply_ms < 500) return;
        drop_reply_ms = now_ms();
        Writer w;
        w.u8(kDrop);
        w.u32(sess);
        w.u8(uint8_t(1u << aid));
        net.send(w.b, true);  // through the relay: must not be lost
        log("told aid %d of session %08x it was dropped\n", aid, sess);
    }

    void on_bye(int seat, Reader& r) {
        const uint32_t sess = r.u32();
        std::array<uint8_t, 6> m{};
        r.bytes(m.data(), 6);
        if (r.bad) return;
        if (parent && sess == session) {
            for (const Child& ch : children)
                if (ch.mac == m) return child_lost(ch, seat);
        } else if (connected && sess == target_session && m == target) {
            parent_lost("host bye");
        }
    }

    // A player left the group (Back on the recruit screen, quit, lost connection). As on the hardware, their data
    // just stops: from the first set this console has not used yet, the group is everyone else, and the game reacts
    // the way it does to a console going out of range. Their last payloads go out once more so the others can
    // finish the sets before that.
    void child_lost(Child ch, int seat) {
        event = seat_name(seat >= 0 ? seat : ch.seat) + " left the group.";
        children.erase(std::remove_if(children.begin(), children.end(), [&](const Child& x) { return x.aid == ch.aid; }),
                       children.end());
        const uint32_t from = ds_step_known ? ds_step - uint32_t(std::min<uint32_t>(ds_step, uint32_t(ds_delay))) : 0;
        uint16_t bm = roster.empty() ? 1 : roster.back().bitmap;
        bm = uint16_t(bm & ~(1u << ch.aid));
        roster.push_back({std::max(from, roster.empty() ? 0u : roster.back().from), bm});
        log("child aid %d left: out of the group from step %u\n", ch.aid, roster.back().from);
        // Forward what we have of theirs for the steps before.
        Writer w;
        w.u8(kSteps);
        w.u32(session);
        w.u8(uint8_t(ch.aid));
        std::vector<uint32_t> list;
        for (uint32_t st = from >= 16 ? from - 16 : 0; st < from; st++) {
            auto it = steps.find(st);
            if (it != steps.end() && (it->second.present & (1u << ch.aid))) list.push_back(st);
        }
        w.u8(uint8_t(list.size()));
        for (uint32_t st : list) {
            w.u32(st);
            w.bytes(steps[st].p[ch.aid].data(), kPayloadSize);
        }
        net.send(w.b);
        const auto& cm = ch.mac;
        Callback cb;
        cb.words = {{0, kApiStartParent}, {1, 0x13}, {2, 9u | (uint32_t(cm[0]) | uint32_t(cm[1]) << 8) << 16},
                    {3, uint32_t(cm[2]) | uint32_t(cm[3]) << 8 | uint32_t(cm[4]) << 16 | uint32_t(cm[5]) << 24},
                    {4, ch.aid}, {11, sizes()}};
        cb.status16 = {{0x182, connected_bitmap()}};
        push(cb);
    }

    void parent_lost(const char* reason) {
        if (dead) return;
        dead = true;
        RemoteParent* p = my_parent();
        event = (p ? seat_name(p->seat) : std::string("The host")) + " ended the group.";
        ended_session = target_session;
        log("parent gone: group ends (%s; child step %u, clock %llu ms)\n",
            reason, ds_step, (unsigned long long)now_ms());
        Callback cb;
        cb.words = {{0, kApiStartConnect}, {1, 0}, {2, 9u | uint32_t(my_aid) << 16}};
        push(cb);
    }

    // Players who left the room (Leave room) are gone at once; ones who went silent get kSeatHoldSeconds (the relay
    // counts, so every console agrees) to come back.
    void watch_group() {
        if (dead) return;
        // Not in the room any more (removed by the room host, or refused on rejoin): the group is over here.
        if (wm_online && !net.joined() && !net.reconnecting() && (parent ? !children.empty() : connected)) {
            log("out of the room: group ends\n");
            if (parent) {
                std::vector<Child> drop = children;
                for (const Child& ch : drop) child_lost(ch, ch.seat);
            } else {
                parent_lost("local room exit");
            }
            return;
        }
        if (parent) {
            for (const Child& ch : children)
                if (ch.seat >= 0 && (!(net.seat_mask() & (1u << ch.seat)) || net.seat_away(ch.seat) >= kSeatHoldSeconds))
                    return child_lost(ch, ch.seat);
        } else if (connected) {
            RemoteParent* p = my_parent();
            if (!p || !p->alive || !(net.seat_mask() & (1u << p->seat)) || net.seat_away(p->seat) >= kSeatHoldSeconds)
                parent_lost("parent unavailable in room");
        }
    }

    void pump(NtrCpu* c, size_t packet_limit = 4096) {
        int seat;
        std::vector<uint8_t> msg;
        size_t processed = 0;
        while (processed < packet_limit && net.poll(seat, msg)) {
            ++processed;
            if (msg.empty()) continue;
            Reader r(msg.data() + 1, msg.size() - 1);
            if (msg[0] == kChat) {
                on_chat(seat, r);
                continue;
            }
            if (msg[0] == kPaths) {
                on_paths(seat, r);
                continue;
            }
            if (msg[0] == kSteps) drop_reply(msg);
            if (!wm_online || !c) continue;
            switch (msg[0]) {
            case kParentState: on_parent_state(seat, r); break;
            case kChildState: on_child_state(c, seat, r); break;
            case kSteps: on_steps(seat, r); break;
            case kBye: on_bye(seat, r); break;
            case kDrop: on_drop(r); break;
            case kHash: on_hash(seat, r); break;
            case kResend: on_resend(r); break;
            default: break;
            }
        }
    }

    // ---- rollback: is this PC fast enough? ----
    static double slow_scale() {  // testing: KQ9E_RB_SLOW=0.01 makes the limits 100 times smaller
        static const double v = [] {
#if KQ9E_DEV_NET_SWITCHES
            const char* e = std::getenv("KQ9E_RB_SLOW");
            return e ? std::max(0.0001, std::atof(e)) : 1.0;
#else
            return 1.0;
#endif
        }();
        return v;
    }
    void rb_note_save(double ms) {
        rb_saves++;
        rb_save_ema_ms = rb_saves == 1 ? ms : rb_save_ema_ms * 0.98 + ms * 0.02;
        // Saving runs every frame: past half a frame on average, there is no room left for the game itself.
        if (rb_saves > 240 && rb_save_ema_ms > 8.0 * slow_scale()) rb_slow("saving the game every frame takes too long");
    }
    void rb_note_episode(double ms) {  // a rollback, from loading the state to the end of re-running
        // The audio queue covers about 3 frames; a rollback taking longer than 4 frames is heard and seen.
        if (ms <= 4 * 1000.0 / 60 * slow_scale()) return;
        const uint64_t t = now_ms();
        rb_slow_episodes.push_back(t);
        while (!rb_slow_episodes.empty() && t - rb_slow_episodes.front() > 10000) rb_slow_episodes.pop_front();
        if (rb_slow_episodes.size() >= 3) rb_slow("re-running frames after wrong guesses takes too long");
    }
    void rb_slow(const char* why) {
        if (rb_too_slow || rb_slow_pending) return;
        // With a 2-frame delay there is no slack to fall back to: switching rollback off here
        // would leave every step waiting for real data, which is worse than hitches. Keep rollback
        // on and let it cost what it costs.
        if (ds_delay <= 2) {
            static bool warned = false;
            if (!warned) { warned = true; log_always("rollback: this PC is slow (%s) but the delay is 2, so rollback stays on\n", why); }
            return;
        }
        rb_slow_pending = true;
        log("rollback: this PC is too slow (%s, saving %.1f ms): turning rollback off\n", why, rb_save_ema_ms);
    }
    void rb_settle() {  // no guesses open any more: switch off now
        if ((!rb_slow_pending && !rb_off_pending) || !preds.empty() || rb_target != UINT32_MAX) return;
        if (rb_off_pending) {
            rb_off_pending = false;
            rb_pref = false;
            paths_sent_ms = 0;
            send_paths();
        }
        if (!rb_slow_pending) return;
        rb_slow_pending = false;
        rb_too_slow = true;
        log("rollback: off now (no guesses open, %llu steps guessed so far)\n", (unsigned long long)rb_guessed);
        paths_sent_ms = 0;
        send_paths();
        send_chat("(rollback turned off on my PC: too slow to re-run frames. The next group uses the normal delay)");
    }

    // ---- chat ----
    void add_chat(const std::string& who, const std::string& text, bool system) {
        chat.push_back({who, text, system});
        while (chat.size() > 200) chat.pop_front();
        chat_unread++;
    }

    void on_chat(int seat, Reader& r) {
        const int n = r.u8();
        std::string text(size_t(n), '\0');
        r.bytes(text.data(), size_t(n));
        if (r.bad) return;
        for (char& ch : text)
            if (uint8_t(ch) < 0x20) ch = ' ';
        add_chat(seat_name(seat), text, false);
        log_stderr("chat from %s: %s\n", seat_name(seat).c_str(), text.c_str());
    }

    void send_chat(const std::string& text) {
        std::string t = text.substr(0, 200);
        if (t.empty() || !net.joined()) return;
        Writer w;
        w.u8(kChat);
        w.u8(uint8_t(t.size()));
        w.bytes(t.data(), t.size());
        net.send(w.b, true);  // through the relay: must not be lost
        add_chat(net.seat_name(net.seat()).empty() ? name : net.seat_name(net.seat()), t, false);
        chat_unread--;
    }

    // ---- holding the game while a player's data is missing ----
    // AIDs whose data the next step needs and that has not come (0: the next frame can run).
    uint16_t missing_now() {
        if (!wm_online || !ds_running || !ds_step_known || dead || (!parent && !connected)) return 0;
        const int32_t j = int32_t(ds_step) - ds_delay;
        if (j < int32_t(ds_first_set)) return 0;
        const uint16_t need = roster_at(uint32_t(j));
        auto it = steps.find(uint32_t(j));
        const uint16_t have = it != steps.end() ? it->second.present : 0;
        const uint16_t missing = uint16_t(need & ~have);
        Pred g;
        if (missing && rb_mode() && !rb_slow_pending && !rb_off_pending && guess_set(uint32_t(j), missing, g)) return 0;  // rollback: run on a guess
        if (missing && rb_mode()) rb_debug(uint32_t(j), missing);
        return missing;
    }

    void clear_hold() {
        hold_kind = HoldKind::None;
        hold_since = 0;
        hold_who.clear();
        wait_since = 0;
    }

    // Gives up on players: the host drops them from the group (the game ends its session as when a DS goes out of
    // range); a player gives up on the group if the host is among them or this console lost the relay.
    void give_up(uint16_t aids, bool self_lost) {
        log("giving up on aids %x%s\n", aids, self_lost ? " (this console lost the relay)" : "");
        if (parent) {
            std::vector<Child> drop;
            for (const Child& ch : children)
                if (self_lost || (aids & (1u << ch.aid))) drop.push_back(ch);
            for (const Child& ch : drop) child_lost(ch, ch.seat);
        } else if (self_lost || (aids & 1u)) {
            const std::string host = seat_name(seat_of_aid(0));
            parent_lost("hold give-up");
            event = self_lost ? "Could not get back to the relay in time: the group ended."
                              : "Stopped waiting for " + host + ": the group ended.";
        }
        clear_hold();
    }

    void return_to_lobby() {
        const uint16_t m = missing_now();
        if (hold_kind == HoldKind::SelfLost) return give_up(m, true);
        Writer w;
        w.u8(kDrop);
        w.u32(parent ? session : target_session);
        w.u8(uint8_t(m));
        net.send(w.b, true);  // through the relay: must not be lost
        give_up(m, false);
    }

    void on_drop(Reader& r) {
        const uint32_t sess = r.u32();
        const uint16_t m = r.u8();
        if (r.bad || dead) return;
        if (parent && sess == session) give_up(uint16_t(m & ~1u), false);
        else if (!parent && connected && sess == target_session && (m & (1u | (1u << my_aid)))) parent_lost("received drop");
    }

    bool evaluate_hold() {
        const uint16_t m = missing_now();
        if (!m) {
            // A: never step past a snapshot needed by the oldest unresolved prediction.
            if (rb_mode() && !preds.empty()) {
                const auto& oldest = *preds.begin();
                const uint32_t k = oldest.first + uint32_t(oldest.second.delay ? oldest.second.delay : ds_delay);
                const uint32_t next = ds_step;
                if (uint32_t(next - k) < 0x80000000u && uint32_t(next - k + 1u) >= 16u) {
                    if (net.silent_ms() > 30000) {
                        log_always("net: prediction for step %u would outlive rollback ring; ending session\n", oldest.first);
                        give_up(0, true);
                        rb_target = UINT32_MAX;
                        preds.clear();
                        return false;
                    }
                    hold_kind = HoldKind::Lag;
                    hold_who = "rollback sync";
                    if (!hold_since) hold_since = now_ms();
                    hold_left = 30 - int(elapsed_ms(now_ms(), (uint64_t)net.silent_ms() ? 0 : 0) / 1000);
                    hold_left = std::max(0, 30 - int(net.silent_ms() / 1000));
                    return true;
                }
            }
            clear_hold();
            return false;
        }
        const uint64_t t = now_ms();
        if (!hold_since) hold_since = t;
        if (!wait_since) wait_since = t;
        waiting_for = missing_names(m);
        if (net.reconnecting() || net.silent_ms() > 2500) {
            hold_kind = HoldKind::SelfLost;
            hold_who.clear();
            hold_left = kSeatHoldSeconds - int(net.silent_ms() / 1000);
            if (hold_left <= 0) {
                give_up(m, true);
                return false;
            }
            return true;
        }
        int away = 0;
        std::string who;
        for (int a = 0; a < kMaxAids; a++) {
            if (!(m & (1u << a))) continue;
            const int seat = seat_of_aid(a);
            const int s_away = seat >= 0 ? net.seat_away(seat) : int((t - hold_since) / 1000) + kAwaySeconds;
            if (s_away <= 0) continue;
            away = std::max(away, s_away);
            who += (who.empty() ? "" : ", ") + seat_name(seat);
        }
        if (away > 0) {
            hold_kind = HoldKind::Away;
            hold_who = who;
            hold_left = kSeatHoldSeconds - away;
            if (hold_left <= 0) {
                uint16_t gone = 0;
                for (int a = 0; a < kMaxAids; a++)
                    if ((m & (1u << a)) && seat_of_aid(a) >= 0 && net.seat_away(seat_of_aid(a)) >= kSeatHoldSeconds)
                        gone |= uint16_t(1u << a);
                give_up(gone ? gone : m, false);
                return false;
            }
            return true;
        }
        // The player is there but slow: wait (the game slows down). A long wait with the relay still hearing them
        // is something else: let the game see it.
        if (t - hold_since > 10000) return false;
        hold_kind = HoldKind::Lag;
        hold_who = waiting_for;
        return true;
    }

    // Between frames while held: keep the conversation going (and resend, in case packets were lost).
    void idle() {
        if (!cpu) return;
        pump(cpu);
        watch_group();
        const uint64_t t = now_ms();
        if (t - hold_sent_ms < 100) return;
        hold_sent_ms = t;
        if (ds_running && ds_step_known) send_steps();
        if (parent) send_parent_state(cpu);
        if (connecting) send_child_state();
    }

    // ---- the child's view of its parent ----
    RemoteParent* my_parent() {
        for (auto& [seat, p] : parents)
            if (p.mac == target && (!target_session || p.session == target_session)) return &p;
        return nullptr;
    }

    void child_tick() {
        if (!connecting) return;
        RemoteParent* p = my_parent();
        if (!p) return;
        if (!p->has_menu_delay) {
            return;  // reject legacy hosts that do not advertise menu_delay
        }
        target_session = p->session;
        for (const Child& ch : p->children)
            if (ch.mac == mac) {
                if (!connected) {
                    connected = true;
                    my_aid = ch.aid;
                    ds_first_set = ch.from_step;
                    menu_delay = p->menu_delay;
                    ds_delay = p->delay;
                    delay_latched = true;  // adopted the parent's latched delay
                    group_rollback = p->rollback_mode == 1;
                    roster = p->roster;
                    state = kStChild;
                    log_always("connected as aid %d, first step %u, delay %d\n", my_aid, ds_first_set, ds_delay);
                    const auto& pm = p->mac;
                    const uint32_t s = uint32_t(child_size) << 16 | parent_size;
                    const uint32_t s2 = uint32_t(parent_size + 4) << 16 | uint32_t(child_size + 2);
                    Callback cb;
                    cb.words = {{0, kApiStartConnect}, {1, 0}, {2, 7u | uint32_t(my_aid) << 16},
                                {3, mac_lo(pm)}, {4, mac_hi(pm) | uint32_t(parent_size) << 16}, {5, child_size}};
                    cb.status = {{0x000, kStChild}, {0x030, s}, {0x034, s}, {0x038, s2}, {0x03c, s2},
                                 {0x084, 0x00010000}, {0x0b8, 0x00140000}, {0x0bc, 3}, {0x0c0, 0x00010000},
                                 {0x180, 0x00010000}};
                    cb.status16 = {{0x188, my_aid}, {0x18a, uint16_t(pm[0] | pm[1] << 8)},
                                   {0x18c, uint16_t(pm[2] | pm[3] << 8)}, {0x18e, uint16_t(pm[4] | pm[5] << 8)}};
                    push(cb);
                }
                roster = p->roster;
                return;
            }
        // Not in the host's list any more: it dropped this console (gave up while we were away).
        if (connected && !dead && now_ms() - p->last_ms < 3000) parent_lost("parent announcement omitted child");
    }

    // A child hears its parent's beacon about every 200 ms: a BEACON_RECV indication with the parent's current game
    // info (the game keeps its group's state in the user part, which SetGameInfo updates).
    void beacon_recv() {
        RemoteParent* p = my_parent();
        if (!p || p->bss.size() < 0x50) return;
        const std::vector<uint8_t>& b = p->bss;
        uint16_t glen = 0;
        std::memcpy(&glen, &b[0x3c], 2);
        Callback cb;
        cb.words = {{0, kApiIndication}, {1, 0x00140010}, {2, 0x000au | uint32_t(glen) << 16}};
        for (int i = 0; i < 12; i++) {
            uint32_t w = 0;
            const size_t at = 0x40 + size_t(i) * 4;
            if (at + 4 <= b.size()) std::memcpy(&w, &b[at], 4);
            cb.words.push_back({3 + i, w});
        }
        cb.words.push_back({0x0f, 0x00390000});
        cb.words.push_back({0x10, uint32_t(child_size) << 16 | parent_size});
        cb.words.push_back({0x14, 3});
        static std::vector<uint8_t> last;
        if (b != last) {
            last = b;
            std::string hex;
            for (size_t i = 0x50; i < b.size() && i < 0x5c; i++) {
                char t[4];
                std::snprintf(t, sizeof t, "%02x", b[i]);
                hex += t;
            }
            log("beacon game info now %s\n", hex.c_str());
        }
        push(cb);
    }

    void scan_tick(NtrCpu* c) {
        // A deferred callback must not outlive the scan: cancel any pending retry once we are no longer scanning.
        if (state != kStScan) { scan_timer = -1; return; }
        if (scan_timer < 0 || --scan_timer > 0) return;
        // Parents heard in the last 2 seconds that take players.
        std::vector<const RemoteParent*> found;
        const uint64_t t = now_ms();
        for (auto& [seat, p] : parents) {
            if (t - p.last_ms < 2000 && p.open && !p.bss.empty()) {
                // [MODS] Hide groups whose active mods differ from ours to prevent silent multiplayer desync.
                if (p.mod_hash != local_mod_hash) {
                    auto wit = warned_mod_parent.find(seat);
                    if (wit == warned_mod_parent.end() || wit->second != p.session) {
                        warned_mod_parent[seat] = p.session;
                        const std::string who = seat_name(seat);
                        if (const std::string reason = region_pair(p.mod_hash, local_mod_hash); !reason.empty()) {
                            log_always("net: skipping host %s (seat %d): %s\n", who.c_str(), seat, reason.c_str());
                            event = "Cannot join " + who + "'s group: " + reason;
                        } else {
                            log_always("mods: skipping host %s (seat %d): mod hash %016llx != ours %016llx\n",
                                who.c_str(), seat, (unsigned long long)p.mod_hash, (unsigned long long)local_mod_hash);
                            event = "Cannot join " + who + "'s group: mods do not match yours.";
                        }
                        add_chat({}, event, true);
                    }
                    continue;
                }
                if (p.rollback_mode == 0 || (p.rollback_mode == 1 && offers_rollback())) found.push_back(&p);
            }
        }
        // No parent visible yet but other seats are in the room: the host may not have started
        // its group yet. Retry the scan instead of delivering empty results so the game's menu
        // stays in "searching" state and frame-counted button presses cannot select "Create".
        if (found.empty() && net.joined()) {
            const uint8_t others = uint8_t(net.seat_mask() & ~(1u << net.seat()));
            if (others && scan_start_ms && t - scan_start_ms < scan_wait_ms) {
                if (!scan_retry_logged) {
                    scan_retry_logged = true;
                    log("scan: no parent visible, %d other seat(s) in room, retrying\n",
                        __builtin_popcount(others));
                }
                scan_timer = 3;
                return;
            }
        }
        if (scan_retry_logged)
            log("scan: delivering results (%zu parent(s), %.1f s elapsed)\n",
                found.size(), scan_start_ms ? double(t - scan_start_ms) / 1000.0 : 0.0);
        scan_timer = -1;
        Callback cb;
        cb.words = {{0, kApiStartScanEx}, {1, 0}};
        uint32_t at = scan_buf;
        int n = 0;
        for (const RemoteParent* p : found) {
            if (n >= 16) break;
            for (size_t i = 0; i < p->bss.size(); i++) wr8(c, at + uint32_t(i), p->bss[i]);
            cb.words.push_back({4 + n, at});
            cb.words.push_back({0x14 + n / 2, 0});  // link levels, filled below
            at += (uint32_t(p->bss.size()) + 3) & ~3u;
            n++;
        }
        cb.words.push_back({2, uint32_t(n ? 5 : 4) | 0x10410000u});
        cb.words.push_back({3, uint32_t(n) << 16});
        for (int i = 0; i < n; i += 2) cb.words.push_back({0x14 + i / 2, 3u | (i + 1 < n ? 3u << 16 : 0)});
        cb.status = {{0x000, kStScan}, {0x0c4, 0x00010000}, {0x184, scan_buf}, {0x190, 0x00001041}};
        cb.status16 = {{0x0e6, 2}};
        push(cb);
    }

    // ---- DataSharing ----
    uint16_t roster_at(uint32_t step) const {
        uint16_t b = 1;
        for (const RosterChange& rc : roster)
            if (int32_t(step - rc.from) >= 0) b = rc.bitmap;
        return b;
    }

    uint16_t my_aid_now() const { return parent ? 0 : my_aid; }

    int seat_of_aid(int aid) {
        if (parent) {
            if (aid == 0) return net.seat();
            for (const Child& ch : children)
                if (ch.aid == aid) return ch.seat;
            return -1;
        }
        RemoteParent* p = my_parent();
        if (!p) return -1;
        if (aid == 0) return p->seat;
        for (const Child& ch : p->children)
            if (ch.aid == aid) return ch.seat;
        return -1;
    }

    std::string missing_names(uint16_t bits) {
        std::string out;
        for (int a = 0; a < kMaxAids; a++)
            if (bits & (1u << a)) out += (out.empty() ? "" : ", ") + seat_name(seat_of_aid(a));
        return out;
    }

    int players() const {
        if (parent) return 1 + int(children.size());
        for (const auto& [seat, p] : parents)
            if (p.mac == target) return 1 + int(p.children.size());
        return connected ? 2 : 0;
    }

    // Payloads that should have come by now: ask their player for them again. Each payload is sent with the next few
    // steps' packets; if all of those were lost (a reconnect) and that player has moved on (rollback lets it run ahead
    // on guesses), it would never come otherwise.
    uint64_t resend_asked_ms = 0;
    void ask_resend(uint32_t waiting_set = UINT32_MAX, uint16_t waiting_mask = 0) {
        const uint64_t t = now_ms();
        if (t - resend_asked_ms < 100) return;
        std::map<int, std::vector<uint32_t>> want;  // by aid
        for (auto& [js, p] : preds)
            if (js + uint32_t(std::min(ds_delay + 6, 16)) + 2 <= ds_step)  // past the sender's own resends (send_steps)
                for (int a = 0; a < kMaxAids; a++)
                    if (p.mask & (1u << a)) want[a].push_back(js);
        for (int a = 0; a < kMaxAids; a++)
            if (waiting_mask & (1u << a)) want[a].push_back(waiting_set);
        if (want.empty()) return;
        resend_asked_ms = t;
        for (auto& [aid, list] : want) {
            if (list.size() > 32) list.resize(32);
            Writer w;
            w.u8(kResend);
            w.u32(parent ? session : target_session);
            w.u8(uint8_t(aid));
            w.u8(uint8_t(list.size()));
            for (uint32_t st : list) w.u32(st);
            net.send(w.b);
            log("asked %s for %zu payloads again (from set %u)\n", missing_names(uint16_t(1u << aid)).c_str(),
                list.size(), list.front());
        }
    }

    void on_resend(Reader& r) {
        const uint32_t sess = r.u32();
        const int aid = r.u8(), n = r.u8();
        if (r.bad || dead || sess != (parent ? session : target_session) || aid != my_aid_now()) return;
        Writer w;
        w.u8(kSteps);
        w.u32(sess);
        w.u8(uint8_t(aid));
        std::vector<uint32_t> list;
        for (int i = 0; i < n; i++) {
            const uint32_t st = r.u32();
            if (r.bad) return;
            auto it = steps.find(st);
            if (it != steps.end() && (it->second.present & (1u << aid)) && list.size() < 32) list.push_back(st);
        }
        if (list.empty()) return;
        w.u8(uint8_t(list.size()));
        for (uint32_t st : list) {
            w.u32(st);
            w.bytes(steps[st].p[size_t(aid)].data(), kPayloadSize);
        }
        net.send(w.b);
    }

    void send_steps() {
        const uint16_t aid = my_aid_now();
        Writer w;
        w.u8(kSteps);
        w.u32(parent ? session : target_session);
        w.u8(uint8_t(aid));
        const int window = std::min(ds_delay + 6, 16);
        std::vector<uint32_t> list;
        for (int i = 1; i <= window; i++) {
            const uint32_t st = ds_step - uint32_t(i);
            auto it = steps.find(st);
            if (it != steps.end() && (it->second.present & (1u << aid))) list.push_back(st);
        }
        w.u8(uint8_t(list.size()));
        for (uint32_t st : list) {
            w.u32(st);
            w.bytes(steps[st].p[aid].data(), kPayloadSize);
        }
        net.send(w.b);
    }

    // Research (KQ9E_NET_BLOCKS=file): hashes of every 256-byte block of main RAM at every 60th step, to find which
    // memory is the same on every console (the game state the desync check hashes).
    void dump_blocks(NtrCpu* c, uint32_t step) {
        static FILE* f = [] {
#if KQ9E_DEV_NET_SWITCHES
            const char* t = std::getenv("KQ9E_NET_BLOCKS");  // a prefix: one file per process
            return t ? std::fopen((std::string(t) + "_" + std::to_string(getpid()) + ".bin").c_str(), "wb") : nullptr;
#else
            return (FILE*)nullptr;
#endif
        }();
        if (!f) return;
        std::fwrite(&step, 4, 1, f);
        for (uint32_t b = 0; b < 16384; b++) {
            const uint32_t a = 0x02000000 + b * 256;
            const uint8_t* page = c->read_pages[a >> 12];
            uint32_t h = 2166136261u;
            if (page) {
                const uint8_t* p = page + (a & 0xFFF);
                for (int i = 0; i < 256; i++) h = (h ^ p[i]) * 16777619u;
            } else {
                h = 0;
            }
            std::fwrite(&h, 4, 1, f);
        }
        std::fflush(f);
    }

    StateHash state_hashes(NtrCpu* c) const {
        StateHash out;
        const int total = static_cast<int>(g_desync_blocks.size());
        for (int i = 0; i < total; ++i) {
            const int region = int(int64_t(i) * kHashRegions / total);
            const uint32_t a = 0x02000000u + uint32_t(g_desync_blocks[size_t(i)]) * 256;
            const uint8_t* page = c->read_pages[a >> 12];
            uint32_t& h = out.regions[size_t(region)];
            if (!h) h = 2166136261u;
            if (!page) continue;
            const uint8_t* p = page + (a & 0xFFF);
            for (int k = 0; k < 256; k++) {
                const uint32_t addr = a + uint32_t(k);
                if (is_hash_masked(addr) || is_per_console_indicator_slot(c, addr)) {
                    out.masked.push_back(p[k]);
                    continue;
                }
                h = (h ^ p[k]) * 16777619u;
            }
        }
        return out;
    }

    // A hash is sent once the state it was taken from is final: every set it ran on is real (no guess still open
    // for it), and kHashSettle steps have gone by (a player may still revise a payload it sent, after its own
    // rollback). A rollback runs the step again and replaces the pending hash.
    static constexpr uint32_t kHashSettle = 30;
    std::map<uint32_t, StateHash> pending_hashes;
    void send_settled_hashes() {
        while (!pending_hashes.empty()) {
            auto it = pending_hashes.begin();
            const uint32_t x = it->first;
            if (uint32_t(ds_step - x) > 300u && uint32_t(ds_step - x) < 0x80000000u) {  // never settled (guessing all along): give up on this one
#if KQ9E_DEV_NET_SWITCHES
                if (static const bool dbg = std::getenv("KQ9E_RB_DEBUG") != nullptr; dbg)
                    log("hash for step %u never settled: oldest guess set %d (mask %x), %zu open, rb_target %d\n", x,
                        preds.empty() ? -1 : int(preds.begin()->first), preds.empty() ? 0 : preds.begin()->second.mask,
                        preds.size(), int(rb_target));
#endif
                pending_hashes.erase(it);
                continue;
            }
            if (int32_t(ds_step - x) < int32_t(kHashSettle) || rb_target != UINT32_MAX) return;
            if (!preds.empty() && preds.begin()->first + uint32_t(ds_delay) <= x) return;
            send_hash(x, it->second);
            pending_hashes.erase(it);
        }
    }

    void desync_check(NtrCpu* c) {
        if (rbdbg_on()) rbdbg_cpu = c;
        if (!preds.empty()) ask_resend();
        send_settled_hashes();
        if (ds_step % hash_every() || ds_step < ds_first_set + uint32_t(ds_delay) + hash_every()) return;
        // Only in play: the regions were picked from play (in menus some of them differ between consoles). Decided
        // from the set this step ran on, which every console has the same.
        {
            auto it = steps.find(ds_step - uint32_t(ds_delay));
            if (it == steps.end() || !it->second.present) return;
            for (int a = 0; a < kMaxAids; a++)
                if ((it->second.present & (1u << a)) &&
                    (!in_play(it->second.p[size_t(a)]) || link_frame(it->second.p[size_t(a)]) == 0))
                    return;
        }
        auto h = state_hashes(c);
        if (rbdbg_on() && c && g_addresses->netplay.rbdbg_swap_slots[0] != 0) {
            auto rd32 = [c](uint32_t a) -> uint32_t {
                const uint8_t* page = c->read_pages[a >> 12];
                if (!page) return 0;
                uint32_t v = 0;
                std::memcpy(&v, page + (a & 0xFFF), 4);
                return v;
            };
            auto rd8 = [c](uint32_t a) -> uint8_t {
                const uint8_t* page = c->read_pages[a >> 12];
                return page ? page[a & 0xFFF] : 0;
            };
            log("swaplog step %u slot0 %08x slot1 %08x ent0 %08x ent1 %08x\n",
                ds_step, rd32(g_addresses->netplay.rbdbg_swap_slots[0]), rd32(g_addresses->netplay.rbdbg_swap_slots[1]),
                rd32(g_addresses->netplay.rbdbg_queue_end + 40u), rd32(g_addresses->netplay.rbdbg_queue_end + 188u));
            uint32_t permhash = 2166136261u;
            for (uint32_t i = 0; i < 64u; i++) {
                permhash = (permhash ^ rd8(g_addresses->netplay.rbdbg_rng_counter + i)) * 16777619u;
            }
            log("rnglog step %u rng %08x permhash %08x idx %02x count %02x\n",
                ds_step, rd32(g_addresses->netplay.rbdbg_frame), permhash,
                unsigned(rd8(g_addresses->netplay.rbdbg_input_base + 75u)), unsigned(rd8(g_addresses->netplay.rbdbg_input_base)));
        }
#if KQ9E_DEV_NET_SWITCHES
        if (static const bool dbg = std::getenv("KQ9E_RB_DEBUG") != nullptr; dbg)
            log("desync hash at step %u (preds %zu, first %d)\n", ds_step, preds.size(),
                preds.empty() ? -1 : int(preds.begin()->first));
#endif
        // Testing: KQ9E_NET_FAKE_DESYNC=step pretends this console's state differs from then on.
#if KQ9E_DEV_NET_SWITCHES
        static const long fake = std::getenv("KQ9E_NET_FAKE_DESYNC") ? std::atol(std::getenv("KQ9E_NET_FAKE_DESYNC")) : -1;
#else
        static const long fake = -1;
#endif
        if (fake >= 0 && ds_step >= uint32_t(fake))
            for (int i = 0; i < 8; i++) h.regions[size_t(i * 8)] ^= 0x5A5A5A5Au;
        pending_hashes[ds_step] = std::move(h);
    }

    void send_hash(uint32_t step, const StateHash& h) {
        my_hashes[step] = h;
        while (my_hashes.size() > 20) my_hashes.erase(my_hashes.begin());
        Writer w;
        w.u8(kHash);
        w.u32(parent ? session : target_session);
        w.u32(step);
        w.u8(kHashRegions);
        for (uint32_t v : h.regions) w.u32(v);
        w.u16(0);  // masked bytes are diagnostics only; sending them pushed kHash past kMaxPacket and the relay dropped every hash

        net.send(w.b);
        for (auto& [seat, m] : their_hashes) compare_hashes(seat);
    }

    void on_hash(int seat, Reader& r) {
        const uint32_t sess = r.u32(), step = r.u32();
        const int n = r.u8();
        if (n != kHashRegions || dead || sess != (parent ? session : target_session)) return;
        StateHash h;
        for (uint32_t& v : h.regions) v = r.u32();
        if (r.bad) return;
        if (r.remaining() >= 2) {
            const uint16_t mlen = r.u16();
            if (mlen > 0) {
                h.masked.resize(mlen);
                r.bytes(h.masked.data(), mlen);
                if (r.bad) return;
            }
        }
        auto& m = their_hashes[seat];
        m[step] = std::move(h);
        while (m.size() > 20) m.erase(m.begin());
        compare_hashes(seat);
    }

    // A real desync spreads (positions, enemies, random numbers): several regions differ, check after check. One or
    // two regions differing now and then is console-local memory the test runs did not catch: logged only.
    void compare_hashes(int seat) {
        auto& theirs = their_hashes[seat];
        for (auto it = theirs.begin(); it != theirs.end();) {
            auto mine = my_hashes.find(it->first);
            if (mine == my_hashes.end()) {
                ++it;
                continue;
            }
            int diff = 0;
            std::string which;
            std::array<bool, kHashRegions> differing{};
            for (int i = 0; i < kHashRegions; i++)
                if (mine->second.regions[size_t(i)] != it->second.regions[size_t(i)]) {
                    diff++;
                    differing[size_t(i)] = true;
                    which += " " + std::to_string(i);
                }
            int masked_diff = 0;
            const size_t mlen = std::min(mine->second.masked.size(), it->second.masked.size());
            for (size_t j = 0; j < mlen; j++)
                if (mine->second.masked[j] != it->second.masked[j]) masked_diff++;
            int& strikes = desync_strikes[seat];
            hash_checks++;
            if (diff) hash_mismatches++;
            if (diff || masked_diff)
                log("desync check: step %u, %d regions differ from %s:%s (masked %d bytes differ)\n", it->first, diff,
                    seat_name(seat).c_str(), which.c_str(), masked_diff);
            if (diff && rbdbg_on() && !rbdbg_first_logged) {
                rbdbg_first_logged = true;
                log("rbdbgfirst step %u seat %d regions %s\n", it->first, seat, which.empty() ? "" : which.c_str() + 1);
            }
            strikes = diff >= 4 ? strikes + 1 : 0;
            if (strikes >= 3 && !desync_warned) {
                desync_warned = true;
                event = "The game has gone out of sync with " + seat_name(seat) +
                        " (what each of you sees may differ). Please send every logs/log-*.txt beside the program from both players to the developer.";
                log_always("DESYNC with %s at step %u (this_seat=%d, %d of %d regions differ:%s, masked %d bytes differ, ds_delay=%d, rollback=%s)\n", seat_name(seat).c_str(), it->first, net.seat(),
                             diff, kHashRegions, which.c_str(), masked_diff, ds_delay, rollback_active() ? "on" : "off");
            }
            // Diagnostic (KQ9E_NET_RBDBG=1): dump the blocks of every differing region, same mapping as state_hashes.
            if (diff) {
                if (rbdbg_on()) {
                    const uint32_t step = it->first;
                    const int total = static_cast<int>(g_desync_blocks.size());
                    int dumped = 0;
                    int undumped = 0;
                    bool truncated = false;
                    int i = 0;
                    for (uint16_t block : g_desync_blocks) {
                        const int region = int(int64_t(i++) * kHashRegions / total);
                        if (!differing[size_t(region)]) continue;
                        const uint32_t a = 0x02000000u + uint32_t(block) * 256;
                        const uint8_t* page = rbdbg_cpu ? rbdbg_cpu->read_pages[a >> 12] : nullptr;
                        if (!page) { undumped++; continue; }
                        if (dumped >= kRbdbgMaxBlocks) { truncated = true; undumped++; continue; }
                        const uint8_t* p = page + (a & 0xFFF);
                        char hex[33];
                        for (int k = 0; k < 16; k++) {
                            const uint8_t byte = p[k];
                            hex[2 * k] = "0123456789abcdef"[byte >> 4];
                            hex[2 * k + 1] = "0123456789abcdef"[byte & 0xF];
                        }
                        hex[32] = '\0';
                        log("rbdbgblk step %u region %d addr 0x%08x : %s\n", step, region, a, hex);
                        dumped++;
                    }
                    if (truncated) log("rbdbgblk step %u truncated %d\n", step, undumped);
                    // Diagnostic (KQ9E_NET_RBDBG=1): dump all present seat payloads for the differing step.
                    auto sit = steps.find(step);
                    if (sit == steps.end()) {
                        log("rbdbgin step %u missing\n", step);
                    } else {
                        for (int s = 0; s < kMaxAids; s++) {
                            if (!(sit->second.present & (1u << s))) continue;
                            char phex[kPayloadSize * 2 + 1];
                            for (int k = 0; k < kPayloadSize; k++) {
                                const uint8_t byte = sit->second.p[size_t(s)][size_t(k)];
                                phex[2 * k] = "0123456789abcdef"[byte >> 4];
                                phex[2 * k + 1] = "0123456789abcdef"[byte & 0xF];
                            }
                            phex[kPayloadSize * 2] = '\0';
                            log("rbdbgin step %u seat %d : %s\n", step, s, phex);
                        }
                    }
                }
            }
            it = theirs.erase(it);
        }
    }

    void write_set(NtrCpu* c, uint32_t set, uint16_t need, const StepData& sd) {
        wr16(c, set, ds_aids);
        wr16(c, set + 2, need);
        uint32_t at = set + 4;
        for (int a = 0; a < kMaxAids; a++) {
            if (!(ds_aids & (1u << a))) continue;
            if (need & (1u << a))
                for (int i = 0; i < kPayloadSize; i++) wr8(c, at + uint32_t(i), sd.p[size_t(a)][size_t(i)]);
            at += kPayloadSize;
        }
    }

    uint32_t ds_step_call(NtrCpu* c, uint32_t send, uint32_t set) {
        if (!ds_running) return 3;  // ILLEGAL_STATE
        if (ds_step_known && ds_step % 60 == 0 && !dead) dump_blocks(c, ds_step);
        if (ds_step_known && !dead && (parent || connected)) desync_check(c);
        if (dead) return kErrNoDataset;  // the game notices within a second and ends its session
        if (!parent && !connected) return kErrNoDataset;
        if (!ds_step_known) {
            ds_step = parent ? 0 : ds_first_set;
            if (parent) ds_first_set = 0;
            ds_step_known = true;
        }
        // Delay is negotiated at admission and frozen for the DataSharing session (no mid-session phase switching).
        const uint16_t aid = my_aid_now();
        StepData& mine = steps[ds_step];
        if ((mine.present & (1u << aid)) && rb_mode()) {
            // Running a step again after a rollback. This console's payload is its buttons (the same: replayed) and,
            // around the start and end of play, state that depends on everyone's buttons: then it comes out
            // differently, and the others get the new one (they roll back to it if they used the old one).
            std::array<uint8_t, kPayloadSize> now{};
            for (int i = 0; i < kPayloadSize; i++) now[size_t(i)] = uint8_t(ntr_rd8(c, send + uint32_t(i)));
            if (now != mine.p[aid]) {
                mine.p[aid] = now;
                note_real_payload(aid, mine.p[aid]);
                rb_revised++;
                send_steps();
            }
        }
        if (!(mine.present & (1u << aid))) {
            for (int i = 0; i < kPayloadSize; i++) mine.p[aid][size_t(i)] = uint8_t(ntr_rd8(c, send + uint32_t(i)));
            mine.present |= uint16_t(1u << aid);
            note_real_payload(aid, mine.p[aid]);
#if KQ9E_DEV_NET_SWITCHES
            // Research (KQ9E_NET_PAYLOADS=file): this console's payload every step, for rollback's prediction.
            static FILE* pf = std::getenv("KQ9E_NET_PAYLOADS") ? std::fopen(std::getenv("KQ9E_NET_PAYLOADS"), "w") : nullptr;
            if (pf) {
                std::fprintf(pf, "%u ", ds_step);
                for (int i = 0; i < kPayloadSize; i++) std::fprintf(pf, "%02x", mine.p[aid][size_t(i)]);
                std::fprintf(pf, "\n");
            }
#endif
            send_steps();
        }
        const int32_t j = int32_t(ds_step) - ds_delay;
        if (j < int32_t(ds_first_set)) {  // filling the pipeline: as the hardware, a set with nobody's data
            wr16(c, set, uint16_t(1u << aid));
            wr16(c, set + 2, 0);
            ds_step++;
            send_steps();
            return 0;
        }
        const uint32_t js = uint32_t(j);
        const uint16_t need = roster_at(js);
        // Rollback: what has not come is guessed (and checked when it comes, see on_steps).
        if (rb_mode()) {
            auto it = steps.find(js);
            const uint16_t have = it != steps.end() ? it->second.present : 0;
            const uint16_t missing = uint16_t(need & ~have);
            Pred g;
            if (!missing) {
                preds.erase(js);
            } else if (!guess_set(js, missing, g)) {
                rb_debug(js, missing);
            } else {
                StepData sd = it != steps.end() ? it->second : StepData{};
                for (int a = 0; a < kMaxAids; a++)
                    if (missing & (1u << a)) sd.p[size_t(a)] = g.p[size_t(a)];
                preds[js] = g;
                rb_guessed++;
#if KQ9E_DEV_NET_SWITCHES
                if (static const bool dbg = std::getenv("KQ9E_RB_DEBUG") != nullptr; dbg && js % 100 >= 60 && js % 100 < 70)
                    log("guess set %u missing %x (have %x need %x) at step %u\n", js, missing, have, need, ds_step);
#endif
                write_set(c, set, need, sd);
                ds_step++;
                send_steps();
                return 0;
            }
        }
        // Wait for it: the game must not see a step without data (it counts those, and after about a second of
        // them ends the session), so a network slower than the delay slows the game down instead. Only a much
        // longer silence returns "no data yet".
        const uint64_t until = now_ms() + 250;
        const uint64_t wait_begin_us = now_us();
        while (true) {
            auto it = steps.find(js);
            const uint16_t have = it != steps.end() ? it->second.present : 0;
            if ((have & need) == need) break;
            if (!wait_since) wait_since = now_ms();
            if (now_ms() - wait_since > 100) ask_resend(js, uint16_t(need & ~have));
            if (now_ms() >= until || dead) {
                step_wait_us += now_us() - wait_begin_us;
                waiting_for = missing_names(uint16_t(need & ~have));
                send_steps();
                return kErrNoDataset;  // not yet: the game calls again next frame (about 60 of these in a row end it)
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            pump(c);
            watch_group();
        }
        step_wait_us += now_us() - wait_begin_us;
        wait_since = 0;
        // As the hardware: aidBitmap is the session's (StartDataSharing), receivedBitmap who sent; each AID's data
        // at its place among aidBitmap's bits (WM_GetSharedDataAddress).
        StepData& sd = steps[js];
        // Record the delay this set is consumed at. A later revision of the same set is then judged
        // against this value instead of whatever ds_delay happens to be by then, so the rollback
        // targeting stays correct even if the session delay ever moves.
        if (!sd.delay) {
            sd.delay = ds_delay;
        } else if (sd.delay != ds_delay) {
            log_always("step %u consumed at delay %d but the session delay is now %d; "
                       "rollback targeting keeps the recorded value\n", js, sd.delay, ds_delay);
        }
        write_set(c, set, need, sd);
        static FILE* trace = [] {
#if KQ9E_DEV_NET_SWITCHES
            const char* t = std::getenv("KQ9E_NET_SETS");
            return t ? std::fopen(t, "w") : nullptr;
#else
            return (FILE*)nullptr;
#endif
        }();
        if (trace) {
            std::fprintf(trace, "%u %04x %04x", js, ds_aids, need);
            for (int a = 0; a < kMaxAids; a++) {
                std::fprintf(trace, " ");
                for (int i = 0; i < 20; i++) std::fprintf(trace, "%02x", sd.p[size_t(a)][size_t(i)]);
            }
            std::fprintf(trace, "\n");
            std::fflush(trace);
        }
        if (js >= 64) {
            const uint32_t cutoff = js - 64;
            steps.erase(steps.begin(), steps.lower_bound(cutoff));
            for (auto it = superseded_rev.begin(); it != superseded_rev.end(); ) {
                const uint32_t st = it->first >> 8;
                if (uint32_t(js - st) > 64u && uint32_t(js - st) < 0x80000000u) it = superseded_rev.erase(it);
                else ++it;
            }
        }
        ds_step++;
        send_steps();
        return 0;
    }

    void frame_tick(NtrCpu* c) {
        // Diagnostic wall-clock frame timing (no behaviour change).
        static uint64_t prev_us = 0;
        static int tcount = 0;
        static double tsum = 0.0;
        static double tmax = 0.0;
        static double wsum = 0.0;
        static double wmax = 0.0;
        const uint64_t now = now_us();
        const uint64_t frame_wait = step_wait_us;
        step_wait_us = 0;
        const uint64_t frame_outer_hold = outer_hold_us;
        outer_hold_us = 0;
        const double frame_ms = (prev_us != 0) ? double(now - prev_us) / 1000.0 : 0.0;
        if (prev_us != 0) {
            // A hold is the lockstep waiting for a peer on purpose, not a slow frame.
            if (frame_ms > 45.0 && ds_step != 0 && hold_kind == HoldKind::None && frame_ms < 1000.0)
                log("slow frame: %.1f ms (step %u) outer_hold %.1f ms frame_wait %.1f ms\n",
                    frame_ms, ds_step, double(frame_outer_hold) / 1000.0, double(frame_wait) / 1000.0);
            tcount++;
            tsum += frame_ms;
            if (frame_ms > tmax) tmax = frame_ms;
            const double wms = double(frame_wait) / 1000.0;
            wsum += wms;
            if (wms > wmax) wmax = wms;
        }
        // Scene transitions observed this frame: emit before the timing counters reset.
        if (wm_online) {
            const double wms = double(frame_wait) / 1000.0;
            const char* rbstr = rb_mode() ? "on" : "off";
            for (const auto& tp : trans_pending) {
                int seat = tp.seat;
                if (trans_win_start[seat] == 0 || now - trans_win_start[seat] > 10000000ULL) {
                    trans_win_start[seat] = now;
                    trans_win_count[seat] = 0;
                    trans_suppressed[seat] = false;
                    trans_suppress_noted[seat] = false;
                }
                if (trans_suppressed[seat]) {
                    if (!trans_suppress_noted[seat]) {
                        log("transition: seat %d suppressed (flood)\n", seat);
                        trans_suppress_noted[seat] = true;
                    }
                    continue;
                }
                trans_win_count[seat]++;
                if (trans_win_count[seat] > 20) {
                    trans_suppressed[seat] = true;
                    if (!trans_suppress_noted[seat]) {
                        log("transition: seat %d suppressed (flood)\n", seat);
                        trans_suppress_noted[seat] = true;
                    }
                    continue;
                }
                const char* kind;
                if (tp.old_ip != tp.new_ip) kind = tp.new_ip ? "enter play" : "leave play";
                else kind = "link reset";
                log("transition: step %u seat %d %s link %u->%u frame %.1f ms wait %.1f ms rb %s\n",
                    ds_step, seat, kind, tp.old_lf, tp.new_lf, frame_ms, wms, rbstr);
            }
        }
        trans_pending.clear();
        prev_us = now;

        frame++;
        cpu = c;
        if (frame % 120 == 0) {
            if (tcount > 0) {
                const double avg = tsum / double(tcount);
                const double wavg = wsum / double(tcount);
                log("timing: last 120 frames avg %.1f ms, max %.1f ms, wait avg %.1f ms, wait max %.1f ms\n", avg, tmax, wavg, wmax);
            }
            tcount = 0;
            tsum = 0.0;
            tmax = 0.0;
            wsum = 0.0;
            wmax = 0.0;
        }
        // [MODS] Clear cached peer mod state when not in a relay room.
        if (!net.joined() && !net.reconnecting()) {
            peer_mods.clear();
            warned_mod_parent.clear();
            warned_mod_child.clear();
        }
        send_paths();
        if (!wm_online) {
            pump(nullptr);  // chat only
            return;
        }
        watch_group();
        if (frame % 120 == 0 && net.seat() == net.host_seat())
            net.set_room_status(ds_running && players() > 1 && !dead ? kRoomPlaying : kRoomLobby);
        if (frame % 120 == 0)
            log("frame %d: state %u queue %zu busy %u ds %u step %u link frame %u\n", frame, state, queue.size(),
                rd16(c, g_addresses->netplay.busy_flag) & 1u, ds_running, ds_step, rd32(c, g_addresses->link_frame));
        pump(c);
        if (parent && (state == kStParent || state == kStMpParent)) {
            if (--beacon_timer <= 0) {
                beacon_timer = 13;
                Callback cb;
                cb.words = {{0, kApiStartParent}, {1, 0x0a}, {2, 2}, {11, sizes()}};
                cb.status = {{0x00c, 1}, {0x088, 1}, {0x0dc, uint32_t(frame % 0x3c)}};
                push(cb);
            }
            if (++state_timer >= 10) {
                state_timer = 0;
                send_parent_state(c);
            }
        }
        if (connecting && ++state_timer >= 10) {
            state_timer = 0;
            send_child_state();
        }
        child_tick();
        if (connected && --beacon_timer <= 0) {
            beacon_timer = 13;
            beacon_recv();
        }
        scan_tick(c);
        deliver(c);
    }
};

Service& svc() {
    static Service* s = new Service();  // lives for the program (the frame hook can run at exit)
    return *s;
}

}  // namespace

NetClient& client() { return svc().net; }
void set_net_log_sink(std::function<void(const std::string&)> sink) { g_net_log_sink = std::move(sink); }
void clear_net_log_sink() { g_net_log_sink = nullptr; }
bool net_log_enabled() {
    const char* v = std::getenv("KQ9E_NET_LOG");
    if (!v) return true;
    std::string s(v);
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return !(s == "0" || s == "false" || s == "off" || s == "no");
}
void log_always(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "net: ");
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    if (g_net_log_sink) {
        try {
            va_list apc;
            va_start(apc, fmt);
            std::string sink_text = format_net_log(fmt, apc);
            va_end(apc);
            g_net_log_sink(sink_text);
        } catch (...) {
            // never let a sink failure propagate into the frame hook
        }
    }
}
const std::string& player_name() { return svc().name; }
void set_player_name(const std::string& name) { svc().name = name.empty() ? "Player" : name.substr(0, kNameLen); }
bool online() { return svc().net.joined() || svc().net.reconnecting(); }
void ui_tick() {
    Service& s = svc();
    if (!s.wm_online) s.pump(nullptr);
}
bool offline_wireless_active() { return svc().wm_offline; }
bool group_active() {
    Service& s = svc();
    return s.wm_online && !s.dead && (s.parent || s.connected);
}
int group_players() { return group_active() ? svc().players() : 0; }
int group_delay() { return group_active() && svc().ds_running ? svc().ds_delay : 0; }
int auto_delay() { return svc().auto_delay(); }
std::string wait_status() {
    Service& s = svc();
    if (!s.wait_since || now_ms() - s.wait_since < 400 || s.waiting_for.empty()) return {};
    return "Waiting for " + s.waiting_for + "...";
}
std::string last_event() {
    std::string e;
    std::swap(e, svc().event);
    return e;
}
// ---- Rollback frame driver ----
namespace {
struct RbSlot {
    bool used = false;
    uint32_t step = 0;  // the step the frame after this state calls
    uint64_t host_frame = 0;
    RbInput in;
    ntr::Runtime::StatePtr st;
    Service::Snap snap;
    std::array<uint32_t, kHashRegions> dbg_hash{};
};
ntr::Runtime* g_rt = nullptr;
std::array<RbSlot, 16> g_ring;
bool g_rerun = false;
uint32_t g_rerun_until = 0;
RbInput g_rerun_input;  // live sample displaced at g_rerun_until, outside the rewound state
uint64_t g_episode_us = 0;  // when the current rollback started
static uint64_t now_us() {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Diagnostic (KQ9E_NET_RBDBG=1): is the rollback save/load round trip lossless?
static bool rbdbg_on() {
#if KQ9E_DEV_NET_SWITCHES
    static const bool on = std::getenv("KQ9E_NET_RBDBG") != nullptr; return on;
#else
    return false;
#endif
}

static std::array<uint32_t, kHashRegions> rbdbg_hash_now(NtrCpu* c) {
    if (!c || !rbdbg_on()) return {};
    return svc().state_hashes(c).regions;
}
}  // namespace

void rollback_attach(ntr::Runtime* rt) {
    g_rt = rt;
    svc().rb_capable = rt && rt->states_supported();
    if (svc().rb_capable) rt->set_state_window(int(g_ring.size()) + 2);
}
double Service::measure_save_ms(int n) {
    if (!g_rt || !g_rt->states_supported() || n <= 0) return 0.0;
    ntr::Runtime::StatePtr st = g_rt->new_state();
    if (!st) return 0.0;
    const uint64_t t0 = now_us();
    for (int i = 0; i < n; i++) {
        g_rt->save_state(*st);
    }
    const uint64_t t1 = now_us();
    return double(t1 - t0) / double(n) / 1000.0;
}
void set_direct(bool on) { svc().net.set_direct(on); }
void set_rollback(bool on) {
    Service& s = svc();
    if (on) {
        s.rb_pref = true;
        s.rb_off_pending = false;
    } else if (s.rb_mode()) {
        s.rb_off_pending = true;  // guesses may be open: stop guessing, switch off once they are settled
    } else {
        s.rb_pref = false;
    }
    s.paths_sent_ms = 0;
}
bool rollback_for_new_group() { return svc().parent || svc().connected ? svc().group_rollback : svc().new_group_rollback(); }
bool rollback_too_slow() { return svc().rb_too_slow; }
bool rollback_available() { return svc().rb_capable; }
bool rollback_active() { return svc().rb_mode(); }
bool rollback_rerunning() { return g_rerun && svc().rb_mode(); }
std::string rollback_stats() {
    const Service& s = svc();
    return std::to_string(s.rb_guessed) + " steps on a guess, " + std::to_string(s.rb_rollbacks) + " rollbacks, " +
           std::to_string(s.rb_frames_rerun) + " frames run again, " + std::to_string(s.rb_revised) + " revised; desync checks " + std::to_string(s.hash_checks) + " (" +
           std::to_string(s.hash_mismatches) + " differ)" + (s.rb_disabled ? " (rollback off)" : "") +
           (s.rb_mode() ? "" : " (not in rollback mode)");
}

static void apply_input(const RbInput& in) {
    g_rt->set_buttons(in.held, in.pressed);
    if (in.tx >= 0) g_rt->touch(in.tx, in.ty);
    else g_rt->release_touch();
}

// Diagnostic (KQ9E_NET_NODRAW_SKIP=1): draw replayed frames too.
static bool noskipdraw() {
#if KQ9E_DEV_NET_SWITCHES
    static const bool on = std::getenv("KQ9E_NET_NODRAW_SKIP") != nullptr; return on;
#else
    return false;
#endif
}

bool rollback_point(const RbInput& live, uint64_t& host_frame) {
    Service& s = svc();
    // B: keep snapshots/correction active when rollback can correct, even if local guessing is off.
    const bool can_correct = s.rb_can_correct();
    const bool can_guess = s.rb_mode();
    if (!g_rt || (!can_correct && !can_guess)) {
        if (g_rt && g_rerun) g_rt->set_skip_draw(false);
        g_rerun = false;
        for (RbSlot& r : g_ring) r.used = false;
        return false;
    }
    // If correction is no longer possible and no guesses are open, stop keeping the ring.
    if (!can_guess && !can_correct) {
        if (g_rt && g_rerun) g_rt->set_skip_draw(false);
        g_rerun = false;
        for (RbSlot& r : g_ring) r.used = false;
        return false;
    }
    const uint32_t next = s.ds_step;  // the step the next frame calls
    RbInput in = live;
    if (g_rerun && next >= g_rerun_until) {
        // The input applied to step N is what a rollback to N replays. The host doesn't
        // sample during catch-up, and this last step didn't reach its ring save yet.
        in = g_rerun_input;
        apply_input(in);
        g_rerun = false;
        s.rb_note_episode(double(now_us() - g_episode_us) / 1000.0);
    }
    if (!g_rerun) s.rb_settle();
    RbSlot& slot = g_ring[next % g_ring.size()];
    if (g_rerun) {  // the input this frame had the first time
        if (slot.used && slot.step == next) in = slot.in;
        apply_input(in);
    }
    // A guess turned out wrong: back to the state before the step that used it, and run forward again.
    if (s.rb_target != UINT32_MAX) {
        const uint32_t k = s.rb_target + uint32_t(s.rb_target_delay);
        RbSlot& back = g_ring[k % g_ring.size()];
        if (back.used && back.step == k && k < next) {
            s.preds.erase(s.preds.lower_bound(s.rb_target), s.preds.end());
            s.rb_target = UINT32_MAX;
            if (!g_rerun) {
                g_rerun_until = next;
                g_rerun_input = in;
                g_episode_us = now_us();
            }
            g_rerun = true;
            s.rb_rollbacks++;
            s.rb_frames_rerun += next - k;
            log("rollback: back to step %u (set %u was guessed wrong), %u frames to run again\n", k, k - uint32_t(s.rb_target_delay),
                next - k);
            g_rt->load_state(*back.st);  // continues in the save_state() below, in the frame `back` was saved in
        }
        // Too old to go back to (should not happen within the window): this group cannot roll back.
        log("rollback: no state for step %u (now %u): rollback off\n", k, next);
        s.rb_disabled = true;
        return false;
    }
    slot.used = true;
    slot.step = next;
    slot.host_frame = host_frame;
    slot.in = in;
    s.rb_save(slot.snap);
    if (!slot.st) slot.st = g_rt->new_state();
    const uint64_t save_us = now_us();
    if (g_rt->save_state(*slot.st)) {  // back here from a rollback
        if (rbdbg_on()) {
            const auto h = rbdbg_hash_now(s.cpu);
            int first = -1, diff = 0;
            for (int i = 0; i < kHashRegions; i++)
                if (slot.dbg_hash[size_t(i)] != h[size_t(i)]) { diff++; if (first < 0) first = i; }
            log("rbdbg rt step %u  %d regions differ%s%d\n", slot.step, diff,
                first >= 0 ? " first " : "", first);
        }
        s.rb_load(slot.snap);
        host_frame = slot.host_frame;
        g_rerun = true;
        g_rt->set_skip_draw(noskipdraw() ? false : true);  // frames run again are not shown: not drawn either
        return true;
    }
    if (rbdbg_on()) slot.dbg_hash = rbdbg_hash_now(s.cpu);
    s.rb_note_save(double(now_us() - save_us) / 1000.0);
    g_rt->set_skip_draw(noskipdraw() ? false : g_rerun);
    return g_rerun;
}

bool holding() {
#if KQ9E_DEV_NET_SWITCHES
    static const bool off = std::getenv("KQ9E_NET_NOHOLD") != nullptr;  // testing: the old in-step wait only
#else
    static const bool off = false;
#endif
    return !off && svc().evaluate_hold();
}
HoldInfo hold_info() {
    Service& s = svc();
    return {s.hold_kind, s.hold_who, std::max(0, s.hold_left)};
}
void idle() { svc().idle(); }
void return_to_lobby() { svc().return_to_lobby(); }
void net_note_outer_hold_us(uint64_t us) { outer_hold_us += us; }
const std::deque<ChatLine>& chat_lines() { return svc().chat; }
void send_chat(const std::string& text) { svc().send_chat(text); }
void add_chat_notice(const std::string& text) { svc().add_chat({}, text, true); }
int chat_unread() { return svc().chat_unread; }
void chat_mark_read() { svc().chat_unread = 0; }

int input_delay() {
    Service& s = svc();
    return s.wm_online && s.ds_running ? s.ds_delay : 2;
}

// [MODS] Public accessors for local & peer mod compatibility in UI and runtime.
void set_game_region(const char* game_code) {
    g_game_region_tag = game_code && std::memcmp(game_code, "KQ9V", 4) == 0 ? 2 : 1;
    g_addresses = &kq9e::game_addresses_for_code(game_code);
    g_desync_blocks = build_desync_blocks(g_addresses == &kq9e::kEuropeGameAddresses);
    Service& s = svc();
    s.local_mod_hash = tagged_mod_hash(s.local_mod_hash);
}
void set_mod_info(uint64_t hash, const std::string& summary) {
    Service& s = svc();
    s.local_mod_hash = tagged_mod_hash(hash);
    s.local_mod_summary = summary.empty() ? (hash ? "modded" : "vanilla") : summary;
    s.paths_sent_ms = 0;
    s.send_paths();
}

uint64_t local_mod_hash() { return svc().local_mod_hash; }
const std::string& local_mod_summary() { return svc().local_mod_summary; }

bool peer_mod_known(int seat) {
    Service& s = svc();
    return s.peer_mods.find(seat) != s.peer_mods.end();
}

uint64_t peer_mod_hash(int seat) {
    Service& s = svc();
    auto it = s.peer_mods.find(seat);
    return it != s.peer_mods.end() ? it->second : 0;
}

bool peer_mod_match(int seat) {
    Service& s = svc();
    auto it = s.peer_mods.find(seat);
    return it == s.peer_mods.end() || it->second == s.local_mod_hash;
}

bool any_mod_mismatch() {
    Service& s = svc();
    const int me = s.net.seat();
    for (int i = 0; i < kMaxSeats; i++) {
        if (i == me || !(s.net.seat_mask() & (1u << i))) continue;
        auto it = s.peer_mods.find(i);
        if (it != s.peer_mods.end() && it->second != s.local_mod_hash) return true;
    }
    return false;
}

#ifndef KQ9E_DEV_NET_SWITCHES
#define KQ9E_DEV_NET_SWITCHES 1
#endif

void init_from_env() {
    static bool done = false;
    if (done) return;
    done = true;
    ntr::nitro::set_frame_hook(&on_frame);
#if KQ9E_DEV_NET_SWITCHES
    // [MODS] Optional env override for automated mod-hash netplay testing.
    if (const char* mh = std::getenv("KQ9E_NET_MOD_HASH"); mh && mh[0]) {
        const uint64_t h = std::strtoull(mh, nullptr, 16);
        set_mod_info(h, h ? ("env [" + std::string(mh) + "]") : "vanilla");
    }
    const char* e = std::getenv("KQ9E_NET");
    if (const char* d = std::getenv("KQ9E_NET_DELAY")) svc().fixed_delay = std::atoi(d);
    if (const char* w = std::getenv("KQ9E_NET_SCAN_WAIT_MS")) {
        const int v = std::atoi(w);
        if (v > 0) svc().scan_wait_ms = uint32_t(v);
    }
    if (!e) return;
    std::string v = e, host = "127.0.0.1", room = "test", name = "Player";
    uint16_t port = 27400;
    const size_t slash = v.find('/');
    std::string hp = v.substr(0, slash);
    if (const size_t colon = hp.rfind(':'); colon != std::string::npos) {
        port = uint16_t(std::atoi(hp.c_str() + colon + 1));
        hp.resize(colon);
    }
    host = hp;
    if (slash != std::string::npos) {
        std::string rest = v.substr(slash + 1);
        const size_t s2 = rest.find('/');
        room = rest.substr(0, s2);
        if (s2 != std::string::npos) name = rest.substr(s2 + 1);
    }
    set_player_name(name);
    if (!svc().net.open(host, port)) log_always("%s\n", svc().net.error().c_str());
    const char* pw = std::getenv("KQ9E_NET_PASS");
    svc().net.join(room, player_name(), pw ? pw : "", true);
#endif
}

bool on_pxi_send(NtrCpu* c) {
    if (c->r[0] != kTagWm) return false;
    Service& s = svc();
    const uint16_t api = uint16_t(ntr_rd16(c, c->r[1]) & 0x7FFF);
    if (!s.wm_online) {
        if (api == kApiEnable && online()) {
            s.wm_online = true;
            s.wm_offline = false;
        } else {
            if (api == kApiEnable) s.wm_offline = true;
            if (api == kApiDisable) s.wm_offline = false;
            return false;  // the emulated hardware answers
        }
    }
    s.command(c, c->r[1]);
    if (api == kApiDisable) s.wm_online = false;
    s.deliver(c);
    c->r[0] = 0;
    return true;
}

bool on_ds_start(NtrCpu* c) {
    Service& s = svc();
    if (!s.wm_online) return false;
    const uint32_t info = c->r[0], aids = c->r[2], len = c->r[3];
    for (uint32_t o = 0; o < 0x820; o += 4) ntr_wr32(c, info + o, 0);
    ntr_wr16(c, info + 0x80e, aids);
    ntr_wr16(c, info + 0x810, len);
    s.ds_running = true;
    s.ds_step_known = false;
    s.ds_aids = uint16_t(aids);
    if (s.parent) {
        if (s.delay_latched) {
            // Latch already taken: keep the negotiated delay for the lifetime of the group.
            s.ds_delay = s.menu_delay;
            log_always("DataSharing start declined to retune delay (latched %d)\n", s.menu_delay);
        } else if (!s.children.empty()) {
            s.menu_delay = s.latch_delay(s.group_rollback);  // children take the parent's (in its announcements)
            s.ds_delay = s.menu_delay;
            s.delay_latched = true;
            log_always("delay latched at DataSharing start: %d\n", s.ds_delay);
        } else {
            // Solo: sample for responsiveness, but do not latch (no peer to negotiate with).
            s.menu_delay = s.auto_delay();
            s.ds_delay = s.menu_delay;
        }
        if (s.roster.empty()) s.roster.push_back({0, 1});
    }
    log_always("DataSharing start (aids %x, %u bytes), %s, delay %d\n", aids, len, s.parent ? "parent" : "child", s.ds_delay);
    c->r[0] = 0;
    return true;
}

bool on_ds_step(NtrCpu* c) {
    Service& s = svc();
    if (!s.wm_online) return false;
    c->r[0] = s.ds_step_call(c, c->r[1], c->r[2]);
    return true;
}

bool on_ds_end(NtrCpu* c) {
    Service& s = svc();
    if (!s.wm_online) return false;
    s.ds_running = false;
    log("DataSharing end\n");
    c->r[0] = 0;
    return true;
}

void on_frame(NtrCpu* c) { svc().frame_tick(c); }

}  // namespace kq9e::net
