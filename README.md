# ds-wireless-netplay

Online play for Nintendo DS games that use **local wireless** (the SDK's WM library), built for static
recompilations on the ntr-recomp engine from
[FFCCEOT-Recomp](https://github.com/JonathanDC64/FFCCEOT-Recomp). The game keeps calling WM as if
it were talking to other DSes over the radio. This kit answers those calls itself and carries the traffic
over the internet through a small relay, so up to four players each run their own copy of the game, from
their own ROM.

It was built for **Four Swords Recomp** (The Legend of Zelda: Four Swords Anniversary Edition, `KQ9E`) and
extracted from that project so other DS recomps with local wireless can reuse it.

> **Status: source kit, not a standalone library yet.** The code is organised and its full history kept, but
> it still builds inside a Four Swords Recomp style tree (ntr-recomp + melonDS). `docs/INTEGRATION.md` lists
> everything a host game has to wire up. Making it a library a second game can link against is the next step.

## What's in it

| Path | What it is |
|---|---|
| `src/netplay/wm_net.*` | The WM stand-in: host/scan/connect and WM DataSharing, run as lockstep over the network; input delay; rollback; desync check; drops, reconnect and return to lobby |
| `src/netplay/net_client.*` | Relay client: rooms, seats, passwords, pings, chat, optional direct (peer-to-peer) connections |
| `src/netplay/protocol.hpp` | Wire format between program and relay, and between programs (protocol 5) |
| `src/relay/relay_main.cpp` | `fsr-relay`, the relay server: game-agnostic, one UDP port (27400 by default) |
| `src/ui/online_ui.*` | The Online window (Dear ImGui): rooms, players, chat, delay and rollback status |
| `host/runtime/src/local_wireless.*`, `instance_lan.*` | ntr-recomp's local-wireless transports (copies of two programs on one PC or a LAN), as changed for netplay |
| `integration/patches/` | Every change made to the host engine and game app for netplay, one patch per original commit (see below) |
| `examples/kq9e/` | Four Swords' game-specific pieces: its hook addresses, hook glue and the desync-check exclusions |
| `tools/` | Multi-instance test harness (`netplay-test.ps1`, `netplay-live.ps1`), desync analysis (`desync_diff.py`), log capture, scripted warp routes |
| `tests/test_protocol.cpp` | Wire-format unit test |
| `docs/` | Design (`NETPLAY.md`), rollback (`ROLLBACK.md`), desync tooling, how to test |

## How the history is laid out

`git log` reads as the real history of this code, filtered to the files above:

- **Root commit (2026-10-17, JonathanDC64):** the upstream ntr-recomp files this kit modifies, exactly as
  upstream had them. Every later diff under `host/` is a netplay change.
- **2026-12-04 to 12-05, Claude:** the original netplay build-out: input delay, the WM stand-in and relay
  (`c2bf093`), the online window, reconnect/desync check/chat, relay hardening and direct connections
  (`04e19cc`), rollback (`c388095` onwards).
- **2026-12-09, "Work between the Dec 6 handoff and the FSAE-Recomp baseline" (`62e0084`):** Antigravity's and
  the first OpenCode sessions had no commit history, so their changes arrive as one commit (mod hash in the
  protocol, group-latched rollback, desync masks, the test harness).
- **2026-12-09 onwards, FSAE-Recomp (OpenCode agents):** commit by commit, including their branches and merges
  (`git log --graph`).

Every commit ends with an `Origin:` line naming the repository and commit it came from. Patches in
`integration/patches/` appear in the commit where the change was made. Each holds that commit's changes to the
host files (runtime, app, hooks, CMake), so `git log -p integration/` shows what was added to the engine and
when.

## The lobby/warp stutter fix

Players saw the game hitch in the lobby and on every room change (warps, entering new areas). The OpenCode
agents traced it and fixed it on 2026-12-09:

- **Cause.** In menus and transitions the game chains its DataSharing payloads `2 x delay` steps apart, so the
  game stalls exactly when `2 x delay x 16.7 ms` is shorter than the round trip between players. Earlier
  stutter measurements were also misleading: the headless test runner ran uncapped (1.5-3.5 ms a frame), so it
  finished the menu pipeline faster than the network and idled, hiding the effect.
- **`93146ad` recompute the delay from peer RTT at admission.** The delay is worked out from the real
  player-to-player round trip when someone joins.
- **`89885bb` phase-dependent delay (tried, then removed).** Long delay in menus, delay 2 in gameplay. It looked
  right under simulated latency but **desynced over the real relay** (step 1260, regions 0-3), so it was taken
  out. Removing it was a correctness fix.
- **`26f44c3` freeze the session delay at admission.** One delay, negotiated once, for the whole DataSharing
  session.
- **`13871d3` latch the first negotiated delay for the group's lifetime.** Closes the two paths (a parent
  restarting DataSharing, an admission with an empty child list) that could re-pick the delay after a child had
  already adopted one. Only `reset_group` clears it.
- **`5ba8f20`, `3280b97` 60 fps pacing for the test harness** (`--fps 60`, `-Fps 60`), so timing results mean
  something.

Measured at 60 fps through a real relay (2 players, rollback, 9000 frames): with the frozen delay of 7, one
player had 0 slow frames and the other 1 (waiting for its first data on join); forcing delay 2 gave about 690
slow lobby frames each. Protocol stays at 5; nothing on the wire changed.

Other fixes worth knowing about: `2fbc1e1` (desync-check packets had grown past the relay's 1200-byte limit and
were silently dropped, so the check went quiet after a warp), `ad45fcc` (4-player join race),
`f0222f1`/`478187d` (no joining a game that has started).

## Building and running the relay

Inside a Four Swords Recomp tree the relay is the `fsr-relay` target (`add_executable(fsr-relay
netplay/relay_main.cpp)`, plus `ws2_32` on Windows). It has no dependencies beyond the C++ standard library and
sockets. Run it on any host with a reachable UDP port; players enter its address in the Online window.

The relay and the program must speak the same protocol version (currently 5): update both together.

## Licence

GPL-3.0, as the project it comes from (see `LICENSE` and `NOTICE.md`).
