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

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <thread>
#include <vector>

#include "net_client.hpp"
#include "ntr/nitro.h"
#include "protocol.hpp"

namespace fsr::net {

namespace {

// ---- constants ----
constexpr uint32_t kBusyFlag = 0x02FFFF96;  // bit 0: a callback is in the buffer (ARM9 clears it)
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
    0x00000026, 0x00010001, 0x00401345, 0x01160014, 0x003800e4,
};

// ---- helpers ----
uint32_t rd32(NtrCpu* c, uint32_t a) { return ntr_rd32(c, a); }
uint16_t rd16(NtrCpu* c, uint32_t a) { return uint16_t(ntr_rd16(c, a)); }
void wr32(NtrCpu* c, uint32_t a, uint32_t v) { ntr_wr32(c, a, v); }
void wr16(NtrCpu* c, uint32_t a, uint32_t v) { ntr_wr16(c, a, v); }
void wr8(NtrCpu* c, uint32_t a, uint32_t v) { ntr_wr8(c, a, v); }

void log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void log(const char* fmt, ...) {
    static const bool on = std::getenv("FSR_NET_LOG") != nullptr;
    if (!on) return;
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "net: ");
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
}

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
    int delay = 2;
    std::vector<uint8_t> bss;
    std::vector<Child> children;
    std::vector<RosterChange> roster;
    uint64_t last_ms = 0;
};

class Service {
public:
    NetConfig cfg;
    NetClient net;
    std::array<uint8_t, 6> mac{};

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
    std::vector<Child> children;

    // child
    uint32_t scan_buf = 0;
    int scan_timer = -1;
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
    uint16_t ds_aids = 0xF;
    std::vector<RosterChange> roster;
    struct StepData {
        std::array<std::array<uint8_t, kPayloadSize>, kMaxAids> p{};
        uint16_t present = 0;
    };
    std::map<uint32_t, StepData> steps;
    int state_timer = 0;

    // ---------------------------------------------------------------------------------------------------------
    void start() {
        std::random_device rd;
        std::mt19937 rng(rd());
        mac = {0x00, 0x09, 0xBF, uint8_t(rng()), uint8_t(rng()), uint8_t(rng())};
        session = uint32_t(rng()) | 1;
        ds_delay = std::clamp(cfg.delay, 2, 12);
        if (!net.start(cfg.relay_host, cfg.relay_port, cfg.room, cfg.name))
            std::fprintf(stderr, "net: %s\n", net.error().c_str());
        log("mac %02x:%02x:%02x:%02x:%02x:%02x, delay %d\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], ds_delay);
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
        if (rd16(c, kBusyFlag) & 1) return;
        Callback& cb = queue.front();
        for (auto& [off, v] : cb.status) wr32(c, status + off, v);
        for (auto& [off, v] : cb.status16) wr16(c, status + off, v);
        for (auto& [i, v] : cb.words) wr32(c, cb_buf + uint32_t(i) * 4, v);
        wr16(c, kBusyFlag, rd16(c, kBusyFlag) | 1);
        if (!ntr::nitro::ipc_send_from_arm7(c, kTagWm | (cb_buf << 6))) {
            wr16(c, kBusyFlag, rd16(c, kBusyFlag) & ~1u);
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
            parent = true;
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
            return;
        }
        case kApiEndScan: {
            scan_timer = -1;
            state = kStIdle;
            Callback cb;
            cb.words = {{0, api}, {1, 0}};
            cb.status = {{0x000, kStIdle}};
            push(cb);
            return;
        }
        case kApiStartConnect: {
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
            log("entry %s\n", entry_open ? "open" : "closed");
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
        case kApiEndMp:
            state = parent ? kStParent : kStChild;
            push(simple(api));
            return;
        case kApiEndParent:
            parent = false;
            state = kStIdle;
            children.clear();
            push(simple(api));
            send_bye();
            return;
        case kApiDisconnect:
            connected = connecting = false;
            state = kStIdle;
            push(simple(api));
            send_bye();
            return;
        case kApiReset:
            parent = connected = connecting = false;
            children.clear();
            state = kStIdle;
            send_bye();
            push(simple(api));
            return;
        case kApiPowerOff:
            state = kStReady;
            push(simple(api));
            return;
        case kApiDisable:
            state = 0;
            push(simple(api));
            return;
        default:
            push(simple(api));
            return;
        }
    }

    // ---- the lobby over the relay ----
    std::vector<uint8_t> bss_desc(NtrCpu* c) {
        std::vector<uint8_t> b(kBssDescSize, 0);
        for (size_t i = 0; i < std::size(kBssTemplate); i++) std::memcpy(&b[i * 4], &kBssTemplate[i], 4);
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
        w.u8(entry_open && children.size() < 3 ? 1 : 0);
        w.u8(uint8_t(ds_delay));
        const auto b = bss_desc(c);
        w.u16(uint16_t(b.size()));
        w.bytes(b.data(), b.size());
        w.u8(uint8_t(children.size()));
        for (const Child& ch : children) {
            w.bytes(ch.mac.data(), 6);
            w.u8(uint8_t(ch.aid));
            w.u32(ch.from_step);
        }
        const size_t n = std::min<size_t>(roster.size(), 8);
        w.u8(uint8_t(n));
        for (size_t i = roster.size() - n; i < roster.size(); i++) {
            w.u32(roster[i].from);
            w.u16(roster[i].bitmap);
        }
        net.send(w.b);
    }

    void send_child_state() {
        Writer w;
        w.u8(kChildState);
        w.u32(target_session);
        w.bytes(mac.data(), 6);
        w.bytes(target.data(), 6);
        net.send(w.b);
    }

    void send_bye() {
        Writer w;
        w.u8(kBye);
        w.u32(parent ? session : target_session);
        w.bytes(mac.data(), 6);
        net.send(w.b);
    }

    void on_parent_state(int seat, Reader& r) {
        RemoteParent p;
        p.seat = seat;
        p.session = r.u32();
        r.bytes(p.mac.data(), 6);
        p.open = r.u8() != 0;
        p.delay = r.u8();
        const uint16_t bl = r.u16();
        if (bl > 256) return;
        p.bss.resize(bl);
        r.bytes(p.bss.data(), bl);
        const int nc = r.u8();
        for (int i = 0; i < nc && i < 3; i++) {
            Child ch;
            r.bytes(ch.mac.data(), 6);
            ch.aid = r.u8();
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
        if (r.bad) return;
        p.last_ms = now_ms();
        parents[seat] = p;
    }

    void on_child_state(NtrCpu* c, int seat, Reader& r) {
        const uint32_t want = r.u32();
        std::array<uint8_t, 6> cm{}, pm{};
        r.bytes(cm.data(), 6);
        r.bytes(pm.data(), 6);
        if (r.bad || !parent || pm != mac || (want && want != session)) return;
        for (Child& ch : children)
            if (ch.mac == cm) {
                ch.last_ms = now_ms();
                return;
            }
        if (children.size() >= 3 || !entry_open) return;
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
        if (aid >= kMaxAids || sess != (parent ? session : target_session)) return;
        for (int i = 0; i < n; i++) {
            const uint32_t st = r.u32();
            std::array<uint8_t, kPayloadSize> pl{};
            r.bytes(pl.data(), kPayloadSize);
            if (r.bad) return;
            if (ds_running && int32_t(st - ds_step) < -64) continue;  // long used
            StepData& sd = steps[st];
            if (!(sd.present & (1u << aid))) {
                sd.p[aid] = pl;
                sd.present |= uint16_t(1u << aid);
            }
        }
    }

    void pump(NtrCpu* c) {
        int seat;
        std::vector<uint8_t> msg;
        while (net.poll(seat, msg)) {
            if (msg.empty()) continue;
            Reader r(msg.data() + 1, msg.size() - 1);
            switch (msg[0]) {
            case kParentState: on_parent_state(seat, r); break;
            case kChildState: on_child_state(c, seat, r); break;
            case kSteps: on_steps(seat, r); break;
            default: break;
            }
        }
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
        target_session = p->session;
        for (const Child& ch : p->children)
            if (ch.mac == mac) {
                if (!connected) {
                    connected = true;
                    my_aid = ch.aid;
                    ds_first_set = ch.from_step;
                    ds_delay = p->delay;
                    roster = p->roster;
                    state = kStChild;
                    log("connected as aid %d, first step %u, delay %d\n", my_aid, ds_first_set, ds_delay);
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
        if (scan_timer < 0 || --scan_timer > 0) return;
        scan_timer = -1;
        // Parents heard in the last 2 seconds that take players.
        std::vector<const RemoteParent*> found;
        const uint64_t t = now_ms();
        for (auto& [seat, p] : parents)
            if (t - p.last_ms < 2000 && p.open && !p.bss.empty()) found.push_back(&p);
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

    uint32_t ds_step_call(NtrCpu* c, uint32_t send, uint32_t set) {
        if (!ds_running) return 3;  // ILLEGAL_STATE
        if (!parent && !connected) return kErrNoDataset;
        if (!ds_step_known) {
            ds_step = parent ? 0 : ds_first_set;
            if (parent) ds_first_set = 0;
            ds_step_known = true;
        }
        const uint16_t aid = my_aid_now();
        StepData& mine = steps[ds_step];
        if (!(mine.present & (1u << aid))) {
            for (int i = 0; i < kPayloadSize; i++) mine.p[aid][size_t(i)] = uint8_t(ntr_rd8(c, send + uint32_t(i)));
            mine.present |= uint16_t(1u << aid);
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
        // Wait for it: the game must not see a step without data (it counts those, and after about a second of
        // them ends the session), so a network slower than the delay slows the game down instead. Only a much
        // longer silence returns "no data yet".
        const uint64_t until = now_ms() + 1000;
        while (true) {
            auto it = steps.find(js);
            if (it != steps.end() && (it->second.present & need) == need) break;
            if (now_ms() >= until) {
                send_steps();
                return kErrNoDataset;  // not yet: the game calls again next frame
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            pump(c);
        }
        // As the hardware: aidBitmap is the session's (StartDataSharing), receivedBitmap who sent; each AID's data
        // at its place among aidBitmap's bits (WM_GetSharedDataAddress).
        const StepData& sd = steps[js];
        wr16(c, set, ds_aids);
        wr16(c, set + 2, need);
        uint32_t at = set + 4;
        for (int a = 0; a < kMaxAids; a++) {
            if (!(ds_aids & (1u << a))) continue;
            if (need & (1u << a))
                for (int i = 0; i < kPayloadSize; i++) wr8(c, at + uint32_t(i), sd.p[size_t(a)][size_t(i)]);
            at += kPayloadSize;
        }
        static FILE* trace = [] {
            const char* t = std::getenv("FSR_NET_SETS");
            return t ? std::fopen(t, "w") : nullptr;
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
        if (js >= 64) steps.erase(steps.begin(), steps.lower_bound(js - 64));
        ds_step++;
        send_steps();
        return 0;
    }

    void frame_tick(NtrCpu* c) {
        frame++;
        if (frame % 120 == 0)
            log("frame %d: state %u queue %zu busy %u ds %u step %u\n", frame, state, queue.size(),
                rd16(c, kBusyFlag) & 1u, ds_running, ds_step);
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

std::unique_ptr<Service> g;

}  // namespace

void enable(const NetConfig& cfg) {
    g = std::make_unique<Service>();
    g->cfg = cfg;
    g->start();
    ntr::nitro::set_frame_hook(&on_frame);
}

bool enabled() { return g != nullptr; }
int input_delay() { return g ? g->ds_delay : 2; }

bool on_pxi_send(NtrCpu* c) {
    if (!g || c->r[0] != kTagWm) return false;
    g->command(c, c->r[1]);
    g->deliver(c);
    c->r[0] = 0;
    return true;
}

bool on_ds_start(NtrCpu* c) {
    if (!g) return false;
    const uint32_t info = c->r[0], aids = c->r[2], len = c->r[3];
    for (uint32_t o = 0; o < 0x820; o += 4) ntr_wr32(c, info + o, 0);
    ntr_wr16(c, info + 0x80e, aids);
    ntr_wr16(c, info + 0x810, len);
    g->ds_running = true;
    g->ds_aids = uint16_t(aids);
    g->ds_step_known = false;
    if (g->parent && g->roster.empty()) g->roster.push_back({0, 1});
    log("DataSharing start (aids %x, %u bytes), %s\n", aids, len, g->parent ? "parent" : "child");
    c->r[0] = 0;
    return true;
}

bool on_ds_step(NtrCpu* c) {
    if (!g) return false;
    c->r[0] = g->ds_step_call(c, c->r[1], c->r[2]);
    static int n = 0;
    if (n++ < 12) log("step call -> %u (step %u, frame %d)\n", c->r[0], g->ds_step, g->frame);
    return true;
}

bool on_ds_end(NtrCpu* c) {
    if (!g) return false;
    g->ds_running = false;
    log("DataSharing end\n");
    c->r[0] = 0;
    return true;
}

void on_frame(NtrCpu* c) {
    if (g) g->frame_tick(c);
}

}  // namespace fsr::net
