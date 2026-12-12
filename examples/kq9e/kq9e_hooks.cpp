// Four Swords Anniversary Edition (KQ9E): the game's hooks (kq9e/config/hooks.txt), looked up by name when the
// recompiled game module is loaded.
#include "kq9e_hooks.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "netplay/wm_net.hpp"
#include "ntr/nitro.h"
#include "ntr/recomp.h"

namespace {

// TWL SDK addresses (KQ9E, USA).
constexpr uint32_t kOsIrqTable = 0x02FE0020;              // OS_IRQTable (the game's DTCM is at 0x02FE0000)
constexpr uint32_t kOsIrqHandlerThreadSwitch = 0x01FF8148;  // OS_IrqHandler_ThreadSwitch (ITCM)

}  // namespace

extern "C" void kq9e_os_irq_handler(NtrCpu* c) { ntr::nitro::irq_handler(c, kOsIrqTable, kOsIrqHandlerThreadSwitch); }
// The ARM7's OS_IrqHandler (0x037C3DD0): IRQ tables 0x037E4F84 (IE/IF) and 0x037E4F48 (IE2/IF2), registers saved at
// 0x037FC4C8, OS_IrqHandler_ThreadSwitch at 0x037C3E90 (the addresses in its literal pool).
extern "C" void kq9e_arm7_irq_handler(NtrCpu* c) { ntr::arm7::irq_dispatch(c, 0x037E4F84, 0x037E4F48, 0x037FC4C8, 0x037C3E90); }

// ---- Netplay research: the game's input delay ----
// The link code keeps a 16-frame ring of every player's buttons (0x02134C90, 0x20 bytes per player; 0xC000 = none
// yet). Each frame it checks that every player's entry for frame-2 is there (0x02028944) and uses the entries for
// frame-3 (0x02029650): an input delay of 2 frames, matching the hardware's DataSharing latency. KQ9E_INPUT_DELAY=D
// moves both by D-2 frames.
namespace {
constexpr uint32_t kLinkFrame = 0x0212C518;   // u32: link frame number
constexpr uint32_t kLinkState = 0x0212C988;   // +3: player bitmap, +8: link mode
constexpr uint32_t kInputRing = 0x02134C90;   // u16[4][16]
constexpr uint32_t kPadNow = 0x0212C564;      // u16[4]: buttons held this frame (0x02029650 stores r7 here)
constexpr uint32_t kPadTrig = 0x0212C56C;     // u16[4]: newly pressed this frame (r8)
int input_delay() {
    if (const int nd = fsr::net::input_delay(); nd != 2) return nd;
    static const int d = [] {
        const char* e = std::getenv("KQ9E_INPUT_DELAY");
        int v = e ? std::atoi(e) : 2;
        if (v < 2) v = 2;
        if (v > 12) v = 12;
        if (v != 2) std::fprintf(stderr, "link: input delay %d frames\n", v);
        return v;
    }();
    return d;
}
void guest_call(NtrCpu* c, uint32_t fn) { ntr_call(c, fn); }
}  // namespace

// 0x02028944: are every player's buttons for frame-D in? If not, link mode 2 (wait); else take the frame's data.
extern "C" int kq9e_link_inputs_ready(NtrCpu* c) {
    const int d = input_delay();
    if (d == 2) return 0;
    const uint32_t r4 = c->r[4], r5 = c->r[5];
    guest_call(c, 0x020909A8);
    const uint32_t obj = c->r[0];
    guest_call(c, 0x0208DA2C);
    const uint32_t frame = ntr_rd32(c, kLinkFrame);
    const uint32_t players = ntr_rd8(c, kLinkState + 3);
    const uint32_t idx = (frame - uint32_t(d)) & 0xF;
    // Frames before the session's first count as "no buttons, ready": the game's own init (0x0202877C) marks only
    // the 2 frames before it so, enough for its delay of 2; with more delay the older slots stay "none yet".
    bool ready = true;
    if (int32_t(frame) - d >= 0)
        for (int p = 0; p < 4; p++)
            if ((players & (1u << p)) && ntr_rd16(c, kInputRing + p * 0x20 + idx * 2) == 0xC000) ready = false;
    // As the original (0x020289E0..): mode 2 when everyone's buttons for the frame are in (or, in the other branch,
    // when 0x02092190 says 0); otherwise the 0x34-byte copy.
    guest_call(c, 0x0208DE34);
    bool go;
    if (c->r[0] == 0) {
        go = ready;
    } else {
        c->r[0] = obj;
        guest_call(c, 0x02092190);
        go = c->r[0] == 0;
    }
    if (go) {
        ntr_wr32(c, kLinkState + 8, 2);
    } else {
        c->r[0] = 0x0212C9CC;
        c->r[1] = 0x0212C998;
        c->r[2] = 0x34;
        guest_call(c, 0x02015AC8);
    }
    c->r[4] = r4;
    c->r[5] = r5;
    return 1;
}

// 0x02029650: every player's buttons for this frame (frame-D-1 in the ring), and which are newly pressed.
extern "C" int kq9e_link_take_inputs(NtrCpu* c) {
    const int d = input_delay();
    if (d == 2) return 0;
    guest_call(c, 0x020909A8);
    const uint32_t frame = ntr_rd32(c, kLinkFrame);
    const int32_t cur_frame = int32_t(frame) - d - 1;
    const uint32_t idx = uint32_t(cur_frame) & 0xF;
    // F4: a delay increase re-reads an older ring slot. Suppress edge synthesis on that frame so a
    // one-frame tap is not doubled (it may still be lost if it falls entirely in the re-read window).
    static int32_t last_frame = -1;
    const bool reconsume = (last_frame >= 0 && cur_frame < last_frame);
    last_frame = cur_frame;
    static FILE* log = [] {
        const char* t = std::getenv("KQ9E_LINK_LOG");
        return t ? std::fopen(t, "w") : nullptr;
    }();
    if (log) {
        std::fprintf(log, "%u", frame);
        for (uint32_t p = 0; p < 4; p++)
            std::fprintf(log, " %04x", int32_t(frame) - d - 1 < 0 ? 0 : ntr_rd16(c, kInputRing + p * 0x20 + idx * 2) & 0x1FFF);
        std::fprintf(log, "\n");
        std::fflush(log);
    }
    for (uint32_t p = 0; p < 4; p++) {
        // Frames before the session's first are "no buttons" (with delay 2 the first packets' history fills
        // those slots with 0xC000; with more delay they would hold leftovers that differ between consoles).
        const bool before_start = int32_t(frame) - d - 1 < 0;
        const uint32_t now = before_start ? 0 : ntr_rd16(c, kInputRing + p * 0x20 + idx * 2) & 0x1FFF;
        const uint32_t trig = (reconsume || int32_t(frame) < 8) ? 0 : (now & ~ntr_rd16(c, kPadNow + p * 2)) & 0xFFFF;
        ntr_wr16(c, kPadTrig + p * 2, trig);
        ntr_wr16(c, kPadNow + p * 2, now);
    }
    return 1;
}

// ---- Netplay research: WM commands and callbacks (KQ9E_WM_TRACE=file) ----
// ARM9 -> ARM7: PXI_SendWordByFifo(10, command block, 0) (0x0201A1DC); ARM7 -> ARM9: WmReceiveFifo(10, callback
// block, err) (0x0201EEDC), registered for PXI tag 10.
namespace {
FILE* wm_trace() {
    static FILE* f = [] {
        const char* t = std::getenv("KQ9E_WM_TRACE");
        return t ? std::fopen(t, "w") : nullptr;
    }();
    return f;
}
uint64_t g_wm_seq = 0;
void wm_dump(NtrCpu* c, const char* what, uint32_t word, uint32_t block) {
    FILE* f = wm_trace();
    std::fprintf(f, "%llu %s %08x %08x", (unsigned long long)g_wm_seq++, what, word, block);
    for (int i = 0; i < 48; i++) std::fprintf(f, " %08x", ntr_rd32(c, block + i * 4));
    std::fprintf(f, "\n");
    std::fflush(f);
}
}  // namespace

extern "C" int kq9e_pxi_send_word(NtrCpu* c) {
    if (c->r[0] == 10 && wm_trace()) wm_dump(c, "cmd", c->r[1], c->r[1]);
    return fsr::net::on_pxi_send(c) ? 1 : 0;
}

extern "C" int kq9e_wm_start_datasharing(NtrCpu* c) { return fsr::net::on_ds_start(c) ? 1 : 0; }
extern "C" int kq9e_wm_end_datasharing(NtrCpu* c) { return fsr::net::on_ds_end(c) ? 1 : 0; }

extern "C" void kq9e_wm_receive(NtrCpu* c) {
    if (c->r[0] == 10 && c->r[2] == 0 && wm_trace()) {
        wm_dump(c, "cb", c->r[1], c->r[1]);
        if ((ntr_rd32(c, c->r[1]) & 0xFFFF) == 0x26 && ntr_rd16(c, c->r[1] + 8) == 5)
            wm_dump(c, "bss", 0, ntr_rd32(c, c->r[1] + 0x10));
        // WMStatus (address given in the ENABLE command): the words that changed since the last callback.
        static uint32_t prev[0x900 / 4];
        constexpr uint32_t kStatus = 0x021CC860;
        FILE* f = wm_trace();
        std::fprintf(f, "  status");
        for (uint32_t i = 0; i < 0x900 / 4; i++) {
            const uint32_t v = ntr_rd32(c, kStatus + i * 4);
            if (v != prev[i]) std::fprintf(f, " %03x=%08x", i * 4, v);
            prev[i] = v;
        }
        std::fprintf(f, "\n");
    }
}

// ---- Netplay research: WM_StepDataSharing with extra latency ----
// KQ9E_DS_EXTRA=L delays every data set the game receives by L more steps (on top of the hardware's 2), the same
// on every console, to test how the game copes with a longer DataSharing latency.
namespace {
constexpr uint32_t kWmStepDataSharing = 0x02020564;
constexpr uint32_t kWmDataSetSize = 512;  // WMDataSet: aidBitmap, receivedBitmap, 508 bytes of data
constexpr uint32_t kWmErrNoDataset = 5;
bool g_in_step = false;
int g_extra = -1;
std::deque<std::vector<uint32_t>> g_sets;
uint64_t g_steps = 0;
}  // namespace

extern "C" int kq9e_wm_step_datasharing(NtrCpu* c) {
    if (fsr::net::on_ds_step(c)) return 1;
    if (g_in_step) return 0;  // the original, called from below
    if (g_extra < 0) {
        const char* e = std::getenv("KQ9E_DS_EXTRA");
        g_extra = e ? std::atoi(e) : 0;
        if (g_extra) std::fprintf(stderr, "datasharing: %d extra steps of latency\n", g_extra);
    }
    const uint32_t set = c->r[2], send = c->r[1];
    static FILE* trace = [] {
        const char* t = std::getenv("KQ9E_DS_TRACE");
        return t ? std::fopen(t, "w") : nullptr;
    }();
    uint8_t sent[56];
    for (int i = 0; i < 56; i++) sent[i] = uint8_t(ntr_rd8(c, send + i));
    g_in_step = true;
    ntr_call(c, kWmStepDataSharing);
    g_in_step = false;
    uint32_t res = c->r[0];
    if (trace) {
        std::fprintf(trace, "%llu frame %u ret %u send ", (unsigned long long)g_steps, ntr_rd32(c, 0x027FFC3C), res);
        for (uint8_t b : sent) std::fprintf(trace, "%02x", b);
    }
    if (!g_extra) {
        if (trace) {
            std::fprintf(trace, " set %04x %04x ", ntr_rd16(c, set), ntr_rd16(c, set + 2));
            for (uint32_t i = 0; i < 4 * 56 && res == 0; i++) std::fprintf(trace, "%02x", ntr_rd8(c, set + 4 + i));
            std::fprintf(trace, "\n");
        }
        g_steps++;
        return 1;
    }
    if (res == 0) {
        std::vector<uint32_t> d(kWmDataSetSize / 4);
        for (uint32_t i = 0; i < d.size(); i++) d[i] = ntr_rd32(c, set + i * 4);
        g_sets.push_back(std::move(d));
        if (g_sets.size() > size_t(g_extra)) {
            const std::vector<uint32_t>& out = g_sets.front();
            for (uint32_t i = 0; i < out.size(); i++) ntr_wr32(c, set + i * 4, out[i]);
            g_sets.pop_front();
        } else {
            res = kWmErrNoDataset;
        }
    }
    if (trace) {
        std::fprintf(trace, " out %u set %04x %04x ", res, ntr_rd16(c, set), ntr_rd16(c, set + 2));
        for (uint32_t i = 0; i < 4 * 56 && res == 0; i++) std::fprintf(trace, "%02x", ntr_rd8(c, set + 4 + i));
        std::fprintf(trace, "\n");
    }
    if (++g_steps % 600 == 0) std::fprintf(stderr, "datasharing: %llu steps, %zu queued\n", (unsigned long long)g_steps, g_sets.size());
    c->r[0] = res;
    return 1;
}


// BIOS call wrappers in the encrypted secure area (hooks.txt): svc N, then return.
extern "C" void kq9e_svc_BitUnPack(NtrCpu* c) { ntr_swi(c, 0x10, 0x0200406eu); }
extern "C" void kq9e_svc_Div(NtrCpu* c) { ntr_swi(c, 0x09, 0x020040d8u); }
extern "C" void kq9e_svc_WaitByLoop(NtrCpu* c) { ntr_swi(c, 0x03, 0x02004146u); }
extern "C" void kq9e_svc_RLUnCompReadByCallbackWrite16bit(NtrCpu* c) { ntr_swi(c, 0x15, 0x020041a6u); }
extern "C" void kq9e_svc_CpuSet(NtrCpu* c) { ntr_swi(c, 0x0b, 0x02004224u); }
extern "C" void kq9e_svc_CpuFastSet(NtrCpu* c) { ntr_swi(c, 0x0c, 0x020042a4u); }
extern "C" void kq9e_svc_HuffUnCompReadByCallback(NtrCpu* c) { ntr_swi(c, 0x13, 0x02004302u); }
extern "C" void kq9e_svc_RLUnCompReadNormalWrite8bit(NtrCpu* c) { ntr_swi(c, 0x14, 0x0200437au); }
extern "C" void kq9e_svc_LZ77UnCompReadByCallbackWrite16bit(NtrCpu* c) { ntr_swi(c, 0x12, 0x020043d4u); }
extern "C" void kq9e_svc_SoftReset(NtrCpu* c) { ntr_swi(c, 0x00, 0x0200443cu); }
extern "C" void kq9e_svc_GetCRC16(NtrCpu* c) { ntr_swi(c, 0x0e, 0x020044aau); }
extern "C" void kq9e_svc_Mod(NtrCpu* c) { ntr_swi(c, 0x09, 0x020044fcu); c->r[0] = c->r[1]; }
extern "C" void kq9e_svc_IntrWait(NtrCpu* c) { ntr_swi(c, 0x04, 0x02004558u); }
extern "C" void kq9e_svc_IsDebugger(NtrCpu* c) { ntr_swi(c, 0x0f, 0x020045c6u); }
extern "C" void kq9e_svc_Halt(NtrCpu* c) { ntr_swi(c, 0x06, 0x02004640u); }
extern "C" void kq9e_svc_VBlankIntrWait(NtrCpu* c) { c->r[2] = 0; ntr_swi(c, 0x05, 0x020046bcu); }
extern "C" void kq9e_svc_Sqrt(NtrCpu* c) { ntr_swi(c, 0x0d, 0x02004728u); }
extern "C" void kq9e_svc_LZ77UnCompReadNormalWrite8bit(NtrCpu* c) { ntr_swi(c, 0x11, 0x02004798u); }

namespace kq9e {

void* find_hook(const char* name) {
    fsr::net::init_from_env();  // online play's frame clock; KQ9E_NET joins a room for testing
    struct Hook {
        const char* name;
        void* fn;
    };
    static const Hook hooks[] = {
        {"kq9e_os_irq_handler", reinterpret_cast<void*>(&kq9e_os_irq_handler)},
        {"kq9e_wm_step_datasharing", reinterpret_cast<void*>(&kq9e_wm_step_datasharing)},
        {"kq9e_link_inputs_ready", reinterpret_cast<void*>(&kq9e_link_inputs_ready)},
        {"kq9e_link_take_inputs", reinterpret_cast<void*>(&kq9e_link_take_inputs)},
        {"kq9e_pxi_send_word", reinterpret_cast<void*>(&kq9e_pxi_send_word)},
        {"kq9e_wm_start_datasharing", reinterpret_cast<void*>(&kq9e_wm_start_datasharing)},
        {"kq9e_wm_end_datasharing", reinterpret_cast<void*>(&kq9e_wm_end_datasharing)},
        {"kq9e_wm_receive", reinterpret_cast<void*>(&kq9e_wm_receive)},
        {"ntr_nitro_save_context", reinterpret_cast<void*>(&ntr_nitro_save_context)},
        {"ntr_arm7_save_context", reinterpret_cast<void*>(&ntr_arm7_save_context)},
        {"ntr_arm7_load_context", reinterpret_cast<void*>(&ntr_arm7_load_context)},
        {"ntr_arm7_init_context", reinterpret_cast<void*>(&ntr_arm7_init_context)},
        {"kq9e_arm7_irq_handler", reinterpret_cast<void*>(&kq9e_arm7_irq_handler)},
        {"ntr_nitro_load_context", reinterpret_cast<void*>(&ntr_nitro_load_context)},
        {"ntr_nitro_init_context", reinterpret_cast<void*>(&ntr_nitro_init_context)},
        {"kq9e_svc_BitUnPack", reinterpret_cast<void*>(&kq9e_svc_BitUnPack)},
        {"kq9e_svc_Div", reinterpret_cast<void*>(&kq9e_svc_Div)},
        {"kq9e_svc_WaitByLoop", reinterpret_cast<void*>(&kq9e_svc_WaitByLoop)},
        {"kq9e_svc_RLUnCompReadByCallbackWrite16bit", reinterpret_cast<void*>(&kq9e_svc_RLUnCompReadByCallbackWrite16bit)},
        {"kq9e_svc_CpuSet", reinterpret_cast<void*>(&kq9e_svc_CpuSet)},
        {"kq9e_svc_CpuFastSet", reinterpret_cast<void*>(&kq9e_svc_CpuFastSet)},
        {"kq9e_svc_HuffUnCompReadByCallback", reinterpret_cast<void*>(&kq9e_svc_HuffUnCompReadByCallback)},
        {"kq9e_svc_RLUnCompReadNormalWrite8bit", reinterpret_cast<void*>(&kq9e_svc_RLUnCompReadNormalWrite8bit)},
        {"kq9e_svc_LZ77UnCompReadByCallbackWrite16bit", reinterpret_cast<void*>(&kq9e_svc_LZ77UnCompReadByCallbackWrite16bit)},
        {"kq9e_svc_SoftReset", reinterpret_cast<void*>(&kq9e_svc_SoftReset)},
        {"kq9e_svc_GetCRC16", reinterpret_cast<void*>(&kq9e_svc_GetCRC16)},
        {"kq9e_svc_Mod", reinterpret_cast<void*>(&kq9e_svc_Mod)},
        {"kq9e_svc_IntrWait", reinterpret_cast<void*>(&kq9e_svc_IntrWait)},
        {"kq9e_svc_IsDebugger", reinterpret_cast<void*>(&kq9e_svc_IsDebugger)},
        {"kq9e_svc_Halt", reinterpret_cast<void*>(&kq9e_svc_Halt)},
        {"kq9e_svc_VBlankIntrWait", reinterpret_cast<void*>(&kq9e_svc_VBlankIntrWait)},
        {"kq9e_svc_Sqrt", reinterpret_cast<void*>(&kq9e_svc_Sqrt)},
        {"kq9e_svc_LZ77UnCompReadNormalWrite8bit", reinterpret_cast<void*>(&kq9e_svc_LZ77UnCompReadNormalWrite8bit)},
    };
    for (const Hook& h : hooks)
        if (!std::strcmp(h.name, name)) return h.fn;
    return nullptr;
}

}  // namespace kq9e
