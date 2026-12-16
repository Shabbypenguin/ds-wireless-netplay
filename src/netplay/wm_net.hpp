// Four Swords Recomp online play: a native stand-in for the ARM7 wireless service (WM) and for WM DataSharing, over
// the relay connection. See docs/NETPLAY.md, section 4. Everything runs on the emulation thread (the app's UI too).
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <string>

#include "net_client.hpp"
#include "ntr/recomp.h"

namespace kq9e::net {

// The relay connection, shared by the UI (rooms) and the game (groups).
NetClient& client();
const std::string& player_name();
void set_player_name(const std::string& name);

// In a room: the game's wireless goes through the relay instead of the emulated wireless hardware.
bool online();
// Drain relay room/control replies while UI is open and game frames are paused.
// Active groups are pumped only by their game-frame hook.
void ui_tick();
// The game's own (offline) wireless is on: joining a room has to wait until the game leaves its multiplayer menus.
bool offline_wireless_active();
// A game group is running online (from the host's "Create a group" or a join, until it ends).
bool group_active();
int group_players();
int group_delay();       // the running group's delay in frames, 0 when none
int auto_delay();        // the delay a group made now would get, from the relay's pings
std::string wait_status();  // "Waiting for <name>..." while the game waits on the network, else empty
std::string last_event();   // the last thing worth telling the player ("<name> left the group"), clears on read

int input_delay();  // the game's input delay in frames (2 when no group runs online)

// The game is held between frames while the next step waits for a player's data. The app keeps drawing (and calls
// idle()) instead of running frames until holding() is false.
enum class HoldKind { None, Lag, Away, SelfLost };
struct HoldInfo {
    HoldKind kind = HoldKind::None;
    std::string who;     // the missing players (Away, Lag)
    int seconds_left = 0;  // until the group is given up (Away, SelfLost)
};
bool holding();
HoldInfo hold_info();
void idle();
void return_to_lobby();  // give up on the missing players now (ends the game's session, as on the hardware)
void net_note_outer_hold_us(uint64_t us);

// Netplay diagnostics sink. The app installs one so "net:" lines land in log.txt; when none is
// installed (headless, tests) lines go to stderr only. The sink receives the full "net: ..." text
// without a trailing newline; the app adds its timestamp + newline.
void set_net_log_sink(std::function<void(const std::string&)> sink);
void clear_net_log_sink();

// Netplay diagnostic logging. `log_always` emits even when KQ9E_NET_LOG is off (refusals, desyncs,
// state establishment) to stderr and the installed sink; `net_log_enabled()` is the single parse of
// KQ9E_NET_LOG shared by every call site.
void log_always(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
bool net_log_enabled();

// [MODS] Mod compatibility verification across netplay rooms and groups.
void set_game_region(const char* game_code);
void set_mod_info(uint64_t hash, const std::string& summary);
uint64_t local_mod_hash();
const std::string& local_mod_summary();
bool peer_mod_known(int seat);
uint64_t peer_mod_hash(int seat);
bool peer_mod_match(int seat);
bool any_mod_mismatch();

// Rollback (docs/ROLLBACK.md). The frame driver: the host calls rollback_point() at the end of every frame, after
// giving the runtime the next frame's input (not while rollback_rerunning(): then rollback_point() replays the
// recorded input itself). It saves the machine, or loads an earlier state when a guess was wrong: then it returns,
// true, from the save_state() of that earlier frame (host_frame is set back to it) and frames run again, without
// video, audio or pacing, until rollback_rerunning() is false.
}  // namespace kq9e::net
namespace ntr {
class Runtime;
}
namespace kq9e::net {
struct RbInput {
    uint32_t held = 0, pressed = 0;
    int tx = -1, ty = -1;  // touch, -1 = none
};
void rollback_attach(ntr::Runtime* rt);
void set_rollback(bool on);
void set_direct(bool on);  // allow direct connections (shares this player's address with others who allow them)
bool rollback_available();
bool rollback_for_new_group();  // a group made now would use rollback (every player has it on)
bool rollback_too_slow();       // turned off this session: this PC could not keep up
bool rollback_active();
bool rollback_rerunning();
bool rollback_point(const RbInput& live, uint64_t& host_frame);
std::string rollback_stats();

// Room chat (works in the room whether or not a group runs).
struct ChatLine {
    std::string who, text;
    bool system = false;
};
const std::deque<ChatLine>& chat_lines();
void send_chat(const std::string& text);
void add_chat_notice(const std::string& text);
int chat_unread();
void chat_mark_read();

// Testing: KQ9E_NET=host:port/room/name (joins at start), KQ9E_NET_PASS=password (room password), KQ9E_NET_DELAY=frames (fixed delay).
void init_from_env();

// Hooks (kq9e/config/hooks.txt glue): return true when handled natively.
bool on_pxi_send(NtrCpu* c);       // PXI_SendWordByFifo: tag-10 WM commands
bool on_ds_start(NtrCpu* c);       // WM_StartDataSharing
bool on_ds_step(NtrCpu* c);        // WM_StepDataSharing
bool on_ds_end(NtrCpu* c);         // WM_EndDataSharing
void on_frame(NtrCpu* c);          // once per emulated frame

}  // namespace kq9e::net
