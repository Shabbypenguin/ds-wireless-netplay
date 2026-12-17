# Wiring the netplay kit into a DS recomp

This is what a host game (an ntr-recomp port of a DS game with local wireless) needs. Four Swords Recomp is the
worked example throughout: its pieces are in `examples/kq9e/` and `integration/patches/`.

## 1. Hook the game's WM calls

The game's own SDK code stays recompiled; five of its functions are taken over through the recompiler's hook list
(`hooks.txt`, format `<module> <address> replace|before|instead <c_function>`). The addresses are per game: find
them in that game's ARM9 binary (they are NitroSDK/TWL SDK functions, so a signature search over the binary
finds them).

| SDK function | Hook | Kit entry point (`src/netplay/wm_net.hpp`) |
|---|---|---|
| `PXI_SendWordByFifo` | `instead` | `on_pxi_send`: WM commands (PXI tag 10) go to the stand-in instead of the ARM7 |
| `WmReceiveFifo` | `before` | delivers the stand-in's WM callbacks to the game |
| `WM_StartDataSharing` | `instead` | `on_ds_start` |
| `WM_StepDataSharing` | `instead` | `on_ds_step`: the lockstep exchange, one step per frame |
| `WM_EndDataSharing` | `instead` | `on_ds_end` |

Plus `on_frame()` once per emulated frame (installed with the runtime's `set_frame_hook`). Four Swords' lines are
in `examples/kq9e/hooks.txt` and the glue functions in `examples/kq9e/kq9e_hooks.cpp`, with its per-region
addresses in `examples/kq9e/kq9e_hooks.hpp`. The two `kq9e_link_*` hooks there are Four Swords' own input-delay
points; another game needs its own (or none, if it reads input through DataSharing only).

**No radio emulation needed.** Once WM is answered above the radio, the emulated Wi-Fi hardware does no real work
for the game: `docs/WIFI.md` has the measurements from Four Swords. A host can keep only the Wi-Fi registers and
power surface, with a no-op transmit.

**Scope today.** Four Swords uses WM **DataSharing**. Games that use the lower-level WM **MP** mode
(`WM_StartMP` / `WM_SetMPData`) need that path added to the stand-in. Single-card Download Play is out of scope:
every player runs their own copy, so use the game's multi-card mode.

## 2. Host engine changes

Apply the patches in `integration/patches/` in order. They are against the Four Swords tree of the time and
cover only the engine side (runtime, fibers, melonDS savestates, the headless runner, the hook glue), so expect to
adapt them rather than `git am` them as-is. The game's app and settings are not included. The Online window
(`src/ui/online_ui.*`, Dear ImGui) is: draw it from your app's frame loop, and give it your own `ui_theme.hpp`
(colours and fonts) or remove that include.

| Topic | Patches | What it adds to the host |
|---|---|---|
| Input delay and local wireless | 0001, 0003 | the input-delay hooks and the local-wireless transports on Linux |
| Runtime services for a native WM | 0002 | `ipc_send_from_arm7` (send PXI words to the ARM9 as if from the ARM7) and `set_frame_hook` (a per-frame clock), in `nitro.h`/`nitro.cpp`/`runtime.cpp` |
| Latency | 0004 | the ping answered at once by the runtime |
| Rollback | 0005-0009 | whole-machine save/load at a frame boundary (runtime + melonDS savestate additions), the headless and frame drivers, fiber state, a faster load |
| Diagnostics | 0010, 0011 | desync write tracing with filters and call chains |
| Headless test runner | 0006, 0012-0014 | `--fps`, `--input-file`, `--input-after`, used by the test scripts |
| Test isolation | 0015 | `NTR_NO_LOCAL_WIRELESS` keeps test instances from pairing with each other through the local-wireless registry |
| Regions | 0016 | every game address the netplay code uses chosen per region |
| Rollback fixes | 0017, 0018 | no suppressed buttons on replay; snapshot invalidation after a rollback |

## 3. Game-specific data

- **Desync check exclusions** (`examples/kq9e/desync_blocks.inc` and the masked ranges in `wm_net.cpp`): the
  check hashes guest RAM in 64 regions and compares players. Memory that is meant to differ per console (HUD,
  local sound, per-player screen buffers) has to be excluded or every session reports a desync.
  `docs/DESYNC_TOOLING.md` and `tools/desync_diff.py` are how those ranges were found.
- **Regions**: if the game shipped in several regions, every address the stand-in and the desync check use
  differs per region. Four Swords keys them on the game code (`region_compat.hpp`, `desync_blocks.hpp`,
  `examples/kq9e/kq9e_hooks.hpp`).
- **Delay**: the lockstep delay is negotiated from the measured round trip when a player joins and stays fixed
  for the session. Games that chain DataSharing payloads differently may need a different formula.

## 4. Relay

`src/relay/relay_main.cpp` builds as a standalone program (`fsr-relay`). It is not tied to a game, but the room
handshake has no game ID yet: add one before two different games share a relay.

## 5. Test

`tools/netplay-test.ps1` starts a local relay and 2-4 headless players (`-Fps 60` for timing results);
`tools/netplay-live.ps1` lets a person drive players live. Both were written for Four Swords Recomp's headless
runner, so adapt the paths and scripts for another game. `docs/NETPLAY_TESTING.md` has the details and
`docs/NETPLAY_DIAGNOSTICS.md` explains the logs players can send in.
