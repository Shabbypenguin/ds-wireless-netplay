// Four Swords Recomp online play: a native stand-in for the ARM7 wireless service (WM) and for WM DataSharing, over
// the relay connection. See docs/NETPLAY.md, section 4.
#pragma once

#include <cstdint>
#include <string>

#include "ntr/recomp.h"

namespace fsr::net {

struct NetConfig {
    std::string relay_host = "127.0.0.1";
    uint16_t relay_port = 27400;
    std::string room = "test";
    std::string name = "Player";
    int delay = 4;  // lockstep latency in steps = the game's input delay (2..12)
};

// Turns online play on (before the game starts). The game's wireless then goes through the relay instead of the
// emulated wireless hardware.
void enable(const NetConfig& cfg);
bool enabled();
int input_delay();  // the game's input delay in frames (2 when online play is off)

// Hooks (kq9e/config/hooks.txt glue): return true when handled natively.
bool on_pxi_send(NtrCpu* c);       // PXI_SendWordByFifo: tag-10 WM commands
bool on_ds_start(NtrCpu* c);       // WM_StartDataSharing
bool on_ds_step(NtrCpu* c);        // WM_StepDataSharing
bool on_ds_end(NtrCpu* c);         // WM_EndDataSharing
void on_frame(NtrCpu* c);          // once per emulated frame

}  // namespace fsr::net
