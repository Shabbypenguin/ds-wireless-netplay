# ds-wireless-netplay

**Online play for Nintendo DS games that only ever had local wireless.**

Lots of DS games let you play together with friends in the same room: a few DS systems, close together, talking
over the console's built-in short-range wireless. Most of them never got online play, and the ones that did lost it
when Nintendo shut down its Wi-Fi Connection service in 2014. If your friends live in other cities, those modes have
been out of reach for nearly twenty years.

This repository is a way to bring them back for games that have been turned into native PC programs by **static
recompilation**. It lets two to four players, each on their own PC with their own copy of the game, play the game's
own local multiplayer mode over the internet, as if their DSes were sitting next to each other.

It was built for **Four Swords Recomp**, a PC port of *The Legend of Zelda: Four Swords Anniversary Edition*
(DSiWare, game code `KQ9E`), and pulled out of that project so other DS recompilations can use it too.

> **About this code: it was written with AI.** Nearly all of it was written by AI coding agents (Anthropic's
> Claude in chat sessions, Google's Antigravity, and agents run through OpenCode), directed, reviewed and
> play-tested by the project owner. Some projects do not accept AI-written code, so check a project's policy
> before offering this code to it. melonDS, for example, does not accept AI contributions.

---

## Contents

- [Why this exists](#why-this-exists)
- [How it works](#how-it-works)
- [What you get](#what-you-get)
- [Status](#status)
- [Who it's for](#who-its-for)
- [The relay server](#the-relay-server)
- [Repository layout](#repository-layout)
- [Where things came from (history)](#where-things-came-from-history)
- [Using it in another game](#using-it-in-another-game)
- [Testing tools](#testing-tools)
- [Known limits](#known-limits)
- [FAQ](#faq)
- [Credits and licence](#credits-and-licence)

---

## Why this exists

A static recompilation (a "recomp") translates a game's original machine code into C, then compiles it into a
normal PC program. The game's logic runs natively instead of inside an emulator, which makes it fast and makes it
possible to change how the game talks to the outside world.

Forwarding the DS radio over the internet does not work: the DS wireless protocol expects replies within a
fraction of a millisecond, and internet round trips are tens of milliseconds. Emulators with "local wireless over
the internet" usually struggle for exactly this reason.

A recomp can take a different route. Nearly every DS game talks to its wireless hardware through the same Nintendo
library, **WM**. The game asks WM to host a group, scan for groups, join one, and exchange a small packet of data
every frame. Because the game's code is recompiled, those calls can be intercepted and answered by our own code,
which sends the data over the internet instead. The game never notices: it believes it is in a room with three
other DSes.

## How it works

```
 Player 1's PC                                                  Player 2's PC
 +-------------------------------+                              +-------------------------------+
 | Recompiled game               |                              | Recompiled game               |
 |   calls WM: host / scan /     |                              |   calls WM: host / scan /     |
 |   join / exchange data        |                              |   join / exchange data        |
 |            |                  |                              |            |                  |
 |   WM stand-in (this kit)      |       +---------------+      |   WM stand-in (this kit)      |
 |   lockstep, input delay,      | <---> |  fsr-relay    | <--> |   lockstep, input delay,      |
 |   rollback, desync check      |  UDP  |  (rooms,      | UDP  |   rollback, desync check      |
 |            |                  |       |   forwarding) |      |            |                  |
 |   relay client + Online window|       +---------------+      |   relay client + Online window|
 +-------------------------------+     optional direct link     +-------------------------------+
                                  <-------------------------->
```

- **WM stand-in** (`src/netplay/wm_net.cpp`). Answers the game's WM commands (host, scan, connect, end) itself
  rather than passing them to the emulated wireless chip, and reports other players' groups using what the relay
  says about the room.
- **Lockstep DataSharing.** Many DS games, Four Swords included, use WM's *DataSharing* mode: every frame, every
  console contributes a small block of data (56 bytes in Four Swords) and receives everyone's blocks. The stand-in
  turns that into a network lockstep. Each step waits until every player's data for that step has arrived, so all
  copies of the game stay in exact sync.
- **Input delay.** To hide network latency, each player's data is sent a few frames ahead. The delay is worked out
  from the measured round trip when a player joins and is kept for the whole session.
- **Rollback (optional).** Instead of waiting for late data, the game can guess, keep running, and rewind and replay
  the frames if the guess was wrong. This needs whole-machine save states every frame; the host engine changes for
  that are in `integration/patches/`.
- **Desync check.** Every so often each copy hashes its game memory in 64 regions and compares with the others, so
  a divergence is caught and reported instead of silently ruining the session. Memory that is meant to differ per
  player (each player's own HUD, local sound) is excluded per game.
- **Relay** (`src/relay/relay_main.cpp`). A small UDP server. Players join a named room, optionally with a
  password, and the relay passes each player's packets to the others. It never runs the game and stores nothing.
- **Direct connections (opt-in).** If both players allow it, they also talk directly, with the relay as the
  fallback. It is off by default because a direct connection reveals each player's IP address to the other.
- **Online window** (`src/ui/online_ui.cpp`). Join a room, see who's there and their ping, chat, and see the
  delay, rollback and connection status. It is a Dear ImGui window on SDL3; it includes the host app's
  `ui_theme.hpp` for colours and fonts, so supply your own or drop that include.

Players never share ROMs, saves or game data. Each player sets the game up from their own copy.

## What you get

- 2 to 4 players over the internet, through a relay, in the game's own multiplayer mode.
- Rooms with names and optional passwords; room chat.
- Automatic input delay from measured latency; optional rollback that turns itself off on a PC that can't keep up.
- Drops handled: a player who drops is held for a countdown and can rejoin; others can return to the lobby.
- Desync detection with a report saying which memory regions differ.
- A mod-compatibility check: players with different mod sets can chat but cannot join the same game.
- Mixed regions and languages: in Four Swords, USA and European copies, set to different languages, can share a
  room. Each region gets its own game addresses and desync exclusions.
- Sessions survive a relay restart, and a direct connection is confirmed before it's used.
- Direct peer-to-peer connections when both players opt in.
- A relay server you can run yourself, with rate limits, a ban list and an optional status page.
- Test tooling to run several headless copies of the game against a relay and compare their logs.

## Status

**Working in Four Swords Recomp:** 2-player sessions through a real relay on the internet, with rollback, through
the lobby, room transitions and gameplay, with no desyncs after the known per-player memory was excluded; a
2-player, 9,000-frame regression gate with rollback passes on the current code. 4-player sessions join and link
reliably (3 of 3 measured runs on a deployed relay). An earlier "join race" turned out to be test-harness save
hygiene, not a netplay bug. Still open: a 4-player scripted route through a warp, and a test between two separate
machines.

**As a reusable kit: not yet a library.** The code is organised and its history kept, but `src/netplay` and
`src/ui` still build inside a Four Swords Recomp style tree (an ntr-recomp engine plus melonDS). The relay and the
protocol test build on their own (see below). Turning the rest into a library a second game links against, and
proving it with a second game, is the next step.

## Who it's for

- **People making a static recompilation of a DS game** with a local multiplayer mode, especially on the
  ntr-recomp engine from [FFCCEOT-Recomp](https://github.com/JonathanDC64/FFCCEOT-Recomp), which this kit was
  built on.
- **People who want to run a relay** so their friends can play Four Swords Recomp, or a future game that uses
  this kit.
- **Anyone curious** how DS local wireless can be carried over the internet in a recomp. `docs/NETPLAY.md` is the
  full design write-up.

Games that look like good candidates: DS games whose multiplayer is local wireless only, played with one copy of
the game per player. Spirit Tracks' 4-player Battle mode and Final Fantasy Crystal Chronicles: Ring of Fates' 4-player
co-op are two examples.

## The relay server

The relay is the one part of this repository that builds and runs on its own. It is a single C++ file with no
dependencies beyond the standard library and sockets.

**Prebuilt** (once the first release is tagged):

- **Linux** (x64 and arm64, fully static, runs on any distribution) and **Windows** (x64): download
  `fsr-relay-linux-x64`, `fsr-relay-linux-arm64` or `fsr-relay-windows-x64.exe` from the
  [Releases page](https://github.com/Shabbypenguin/ds-wireless-netplay/releases). `SHA256SUMS.txt` lists the
  checksums.
- **Docker** (amd64 and arm64): `ghcr.io/shabbypenguin/fsr-relay:latest`

```
docker run -d --name fsr-relay --restart unless-stopped -p 27400:27400/udp ghcr.io/shabbypenguin/fsr-relay:latest
```

`compose.example.yml` is a Compose version with the status page published on `127.0.0.1` only. The image is an empty
container holding just the static relay, running as an unprivileged user.

**Build it yourself** (any of these):

```
cmake -S . -B build && cmake --build build              # builds fsr-relay and the protocol test
g++ -std=c++20 -O2 -Isrc/netplay src/relay/relay_main.cpp -o fsr-relay                                   # Linux
x86_64-w64-mingw32-g++ -std=c++20 -O2 -Isrc/netplay src/relay/relay_main.cpp -o fsr-relay.exe -lws2_32 -static  # Windows
docker build -t fsr-relay .                                                                               # Docker
```

All three come from the same single source file; `.github/workflows/relay.yml` builds them on every change to the
relay and publishes them when a version tag (`v*`) is pushed.

**Run:**

```
fsr-relay [--port N] [--status ADDR:PORT] [--bans FILE] [--max-rooms N]
          [--max-seats-per-ip N] [--max-new-rooms N] [--max-pps N]
```

| Option | Default | What it does |
|---|---|---|
| `--port` | 27400 | The UDP port players connect to |
| `--status ADDR:PORT` | off | An HTTP status page (rooms and players). Bind it to `127.0.0.1` and reach it through an SSH tunnel rather than exposing it |
| `--bans FILE` | none | Addresses to refuse, one per line (IPv4, IPv6, CIDR ranges, `#` comments); re-read when the file changes |
| `--max-rooms` | 500 | Rooms at once |
| `--max-seats-per-ip` | 8 | Seats one address may hold across rooms |
| `--max-new-rooms` | 10 | Rooms one address may create per minute |
| `--max-pps` | 1500 | Packets per second per address; more are dropped |

Open the UDP port on the server's firewall and give players the server's address and port. A small VPS is plenty.

**The relay and the game must speak the same protocol version** (currently 5). Update both together.

## Repository layout

| Path | What it is |
|---|---|
| `src/netplay/wm_net.*` | The WM stand-in, lockstep, input delay, rollback, desync check, drop handling |
| `src/netplay/net_client.*` | The relay client: rooms, seats, passwords, pings, chat, direct connections |
| `src/netplay/protocol.hpp` | The wire format (program to relay, and program to program) |
| `src/netplay/desync_blocks.hpp`, `region_compat.hpp` | Per-region desync exclusions and region tagging. Their tables and region codes are Four Swords' (USA `KQ9E`, Europe `KQ9V`); the mechanism is general |
| `src/relay/relay_main.cpp` | `fsr-relay`, the relay server |
| `src/ui/online_ui.*` | The Online window (Dear ImGui) |
| `host/runtime/src/local_wireless.*`, `instance_lan.*` | The engine's local-wireless transports (copies on one PC or a LAN), as changed for netplay |
| `integration/patches/` | The netplay changes to the host engine (runtime, fibers, melonDS savestates, headless runner), one patch per original commit |
| `examples/kq9e/` | Four Swords' game-specific pieces: the netplay hook lines, their glue, its per-region address table, desync-check exclusions |
| `tools/` | Multi-copy test harness, live-input launcher, desync log comparison, log capture, scripted routes |
| `tests/test_protocol.cpp` | Wire-format test |
| `docs/` | Design (`NETPLAY.md`), rollback (`ROLLBACK.md`), desync tooling, testing, `INTEGRATION.md`, and `WIFI.md` (why the emulated radio isn't needed once WM is replaced) |
| `CMakeLists.txt` | Builds the relay and the protocol test |
| `Dockerfile`, `compose.example.yml` | The relay as a container image, and an example Compose service |
| `.github/workflows/relay.yml` | Builds the relay for Linux, Windows and Docker; publishes on version tags |

**Paths in the older docs.** `docs/NETPLAY.md`, `docs/ROLLBACK.md`, `docs/DESYNC_TOOLING.md` and
`docs/NETPLAY_TESTING.md` were written inside Four Swords Recomp and use its paths:

| Path in the docs | Path here |
|---|---|
| `kq9e/netplay/wm_net.cpp`, `net_client.cpp`, `protocol.hpp` | `src/netplay/` |
| `kq9e/netplay/relay_main.cpp` | `src/relay/relay_main.cpp` |
| `kq9e/netplay/desync_blocks.inc` | `examples/kq9e/desync_blocks.inc` |
| `kq9e/netplay/desync_blocks.hpp`, `region_compat.hpp` | `src/netplay/` |
| `docs/testing/netplay.md`, `docs/testing/desync-tooling.md`, `docs/research/WIFI.md` | `docs/NETPLAY_TESTING.md`, `docs/DESYNC_TOOLING.md`, `docs/WIFI.md` |
| `kq9e-relay` (the relay's name in Four Swords Recomp, also in its usage text) | `fsr-relay` |
| `kq9e/kq9e_hooks.cpp`, `kq9e_hooks.hpp`, `kq9e/config/hooks.txt` | `examples/kq9e/` (netplay parts only) |
| `runtime/src/local_wireless.cpp`, `instance_lan.cpp` | `host/runtime/src/` |
| `runtime/src/runtime.cpp`, `kq9e/headless.cpp` | not copied; their netplay changes are in `integration/patches/` |
| `kq9e/online_ui.cpp` | `src/ui/online_ui.cpp` |
| `kq9e/app.cpp`, settings, `ui_theme.hpp` | not included (Four Swords Recomp's own app) |
| `tools/...` | `tools/...` (same) |

## Where things came from (history)

`git log` is the real history of this code, filtered down to the files above. Every commit ends with an `Origin:`
line naming the repository and commit it came from.

- **Root commit (2026-10-17, JonathanDC64).** The upstream engine files this kit changes, exactly as
  FFCCEOT-Recomp had them, so every later diff under `host/` is a netplay change.
- **2026-12-04 to 12-05 (Claude chat sessions).** The original build-out: input delay, the WM stand-in and relay,
  the Online window, reconnects, the desync check, chat, relay hardening, direct connections, rollback.
- **2026-12-09, one commit: "Work between the Dec 6 handoff and the FSAE-Recomp baseline".** Work done with
  Antigravity and in the first OpenCode sessions had no commit history, so it arrives as one commit: the mod
  hash, group-latched rollback, desync exclusions, the test harness.
- **2026-12-09 onwards (FSAE-Recomp, OpenCode agents).** Commit by commit, including branches and merges
  (`git log --graph`).
- **Up to 2026-12-16.** On 2026-12-15 FSAE-Recomp restarted its main branch from one squashed 0.5.2 commit; this
  history follows its full history branch instead, so nothing is lost. Later changes are added here by hand when
  they are useful outside Four Swords, rather than imported wholesale.

Patches in `integration/patches/` appear in the commit where each change was made, so `git log -p integration/`
shows what was added to the engine and when.

**What was left out.** Only the reusable parts were extracted. Four Swords Recomp's app and settings, its build
files, and its game-specific fixes (its loading-screen and warp timing work, for example) stay in that project. `examples/kq9e/` keeps just enough of the game side to show how the hooks are wired.

## Using it in another game

Read `docs/INTEGRATION.md`. In short, a game needs:

1. **Hooks** on five WM functions in its own binary (`PXI_SendWordByFifo`, `WmReceiveFifo`, and
   Start/Step/EndDataSharing), plus a per-frame call.
2. **Engine support**: a way to send messages to the game as if from the wireless chip, a per-frame hook, and
   whole-machine save states if you want rollback (all in `integration/patches/`).
3. **Game-specific data**: which memory to exclude from the desync check, and any input-delay hooks the game needs.
4. **A relay** for players to meet on.

Four Swords is the worked example for every step.

## Testing tools

- `tools/netplay-test.ps1` starts a local relay and 2 to 4 headless copies of the game and drives them through a
  scripted session. Use `-Fps 60` for anything timing-related.
- `tools/netplay-live.ps1` starts headless players that a person can drive live.
- `tools/desync_diff.py` lines up two players' desync logs step by step to find the first difference.
- `docs/NETPLAY_DIAGNOSTICS.md` explains the log files players can send in when something goes wrong.

## Known limits

- **DataSharing only.** Four Swords uses WM's DataSharing mode. Games using WM's lower-level MP mode need that path
  added to the stand-in.
- **No single-card Download Play.** Every player runs their own copy, so games use their multi-card mode.
- **No game ID in the relay handshake yet.** Add one before two different games share a relay.
- **Hook addresses are per game** and currently found by hand.
- **Not a library yet** (see Status).

## FAQ

**Do players need to open ports?** No. Everyone connects out to the relay. Only the relay's host opens a port.

**Does the relay see or store game data?** It forwards packets between players in a room and keeps nothing.

**Can I play with real DS consoles?** No. This replaces the wireless layer inside the PC program; it does not talk
to real hardware.

**Does it work with emulators?** No. It depends on the game's code being recompiled so its WM calls can be
intercepted.

**Is my IP shared with other players?** Only if both of you turn on direct connections. Otherwise everything goes
through the relay.

## Credits and licence

- Engine base: [FFCCEOT-Recomp](https://github.com/JonathanDC64/FFCCEOT-Recomp) by JonathanDC64 (GPL-3.0).
- Hardware model in the host build: [melonDS](https://github.com/melonDS-emu/melonDS) (GPL-3.0). Not included
  here, and this repository is not part of melonDS.
- Written with AI agents (see the note at the top); directed and tested by the project owner.

Released under the **GNU General Public License v3.0 or later** (`LICENSE`). See `NOTICE.md` for details. No game
code, game data or console keys are included. *The Legend of Zelda: Four Swords Anniversary Edition* is © Nintendo;
this project is not affiliated with or endorsed by Nintendo.
