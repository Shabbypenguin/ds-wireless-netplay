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

Plus `on_frame()` once per emulated frame (installed with the runtime's `set_frame_hook`). Four Swords' lines are in `examples/kq9e/hooks.txt` (the "Netplay"
block at the end) and the glue functions in `examples/kq9e/kq9e_hooks.cpp`. The two `kq9e_link_*` hooks there
are Four Swords' own input-delay points; another game needs its own (or none, if it reads input through
DataSharing only).

**Scope today.** Four Swords uses WM **DataSharing**. Games that use the lower-level WM **MP** mode
(`WM_StartMP` / `WM_SetMPData`) need that path added to the stand-in. Single-card Download Play is out of scope:
every player runs their own copy, so use the game's multi-card mode.

## 2. Host engine changes

Apply the patches in `integration/patches/` in order (they are against the Four Swords tree of the time, so
expect to adapt them rather than `git am` them as-is). By topic:

| Topic | Patches | What it adds to the host |
|---|---|---|
| Runtime services for a native WM | 0002 | `ipc_send_from_arm7` (send PXI words to the ARM9 as if from the ARM7) and `set_frame_hook` (a per-frame clock), in `nitro.h`/`nitro.cpp`/`runtime.cpp` |
| App glue | 0003, 0006, 0008, 0013, 0014 | Online window, settings (rollback Auto/Off, direct connections), Hold Start = return to lobby |
| Rollback | 0009-0012, 0015 | whole-machine save/load at a frame boundary (runtime + melonDS savestate additions), fiber state, the frame driver |
| Diagnostics and logs | 0017, 0018, 0020, 0021 | desync write tracing, per-process `log-<pid>.txt`, net log sink |
| Headless test runner | 0010, 0019, 0022, 0023 | `--fps`, `--input-file`, `--input-after` used by the test scripts |
| Build | 0004 | static relay link on MinGW |

## 3. Game-specific data

- **Desync check exclusions** (`examples/kq9e/desync_blocks.inc` and the masked ranges in `wm_net.cpp`): the
  check hashes guest RAM in 64 regions and compares players. Memory that is meant to differ per console (HUD,
  local sound, per-player screen buffers) has to be excluded or every session reports a desync.
  `docs/DESYNC_TOOLING.md` and `tools/desync_diff.py` are how those ranges were found.
- **Delay**: the lockstep delay is negotiated from the measured round trip when a player joins and stays fixed
  for the session (see the README's stutter section). Games that chain DataSharing payloads differently may need
  a different formula.

## 4. Relay

`src/relay/relay_main.cpp` builds as a standalone program (`fsr-relay`). It is not tied to a game, but the room
handshake has no game ID yet: add one before two different games share a relay.

## 5. Test

`tools/netplay-test.ps1` starts a local relay and 2-4 headless players (`-Fps 60` for timing results);
`tools/netplay-live.ps1` lets a person drive players live. `docs/NETPLAY_TESTING.md` has the details and
`tools/NETPLAY-DIAGNOSTICS.md` explains the logs players can send in.
