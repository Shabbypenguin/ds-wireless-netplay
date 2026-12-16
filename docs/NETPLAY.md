# Four Swords Recomp: online play design

Status: phase 1 (research) and phase 2 (WM stand-in, lockstep, relay) working in tests; the app UI is built (Multiplayer menu, `kq9e/online_ui.cpp`). Covers 2–4 players over the internet, each running their own copy of the game,
connected through a small relay server. Nothing here needs players to share ROMs, saves or game data.

## 1. Goal

- Up to 4 players, each on their own PC with their own setup (own ROM, own save).
- Players find each other with a short **join code**. Nobody opens ports.
- The game's own multiplayer runs unchanged: Create a group / Select group, colour select, stage select, play.
- Bad network = the game slows down or waits; it never desyncs silently and never corrupts a save.
- Windows first; the client code stays portable (Linux builds are supported in the code but are not verified here — see the README).

Out of scope: play with real DS/DSi consoles, Download Play, spectators, matchmaking with strangers.

## 2. Approach

The game talks to the wireless hardware through Nintendo's WM library. The game's multiplayer code (Grezzo's
`DatalinkReader` / `DataManager` wrapper, 0x02090EAC–0x020939B4) only uses a small part of WM:

- **Lobby**: WM_Enable/PowerOn, MeasureChannel, SetParentParameter, StartParent, SetGameInfo (host);
  StartScanEx, EndScan, StartConnect (joiner); StartMP; Disconnect/EndParent/Reset on the way out.
- **Gameplay and the lobby screens**: WM DataSharing. Port 12, AID bitmap 0xF, **56 bytes per player per step**,
  `WM_StepDataSharing` called once per frame. Each step returns every player's 56 bytes.

Each copy of the game simulates the whole game from those shared bytes, like four real DSi consoles do. So we
replace the wireless layer, not the game:

| Layer | What we do |
|---|---|
| WM lobby commands | A native **WM service** answers the game's WM commands instead of the emulated ARM7 wireless firmware, using the network to learn about other players. |
| DataSharing | `WM_StepDataSharing` (and Start/End) are replaced by a **lockstep**: every copy sends its 56 bytes for step *k* and gets back the full set for step *k*. |
| Network | A UDP client in the app talks to a **relay** on a server; the relay forwards packets inside a room. |

### Rejected alternatives

- **Forward the wireless radio frames (MP frames) over the internet.** The framework already does this between
  copies on one PC (`runtime/src/local_wireless.cpp`). The DS protocol expects a reply inside the same frame
  (well under a millisecond), so it cannot survive internet latency. Fine on one PC, not online.
- **Every PC runs all four copies, only buttons are sent.** Every machine must then produce bit-identical results
  for the whole system, including things like the real-time clock; one difference breaks it with no way back.

(Rollback, rejected above, was later implemented in the engine after all: a group-latched mode built on
savestates and re-simulation. It is disabled in this release — there is no Preferences control — and is
enabled only for headless tests (`KQ9E_NET_ROLLBACK=1`; `tools/netplay-test.ps1 -Rollback`). See
[ROLLBACK.md](ROLLBACK.md).)

## 3. What is already known about the game

Addresses are ARM9, KQ9E. They come from tracing two emulated consoles playing together and are the same in the
recompiled build (same code).

| Thing | Address / value |
|---|---|
| WM_Enable … WM_SetEntry | 0x0201F838 … 0x02020F68 (full table recorded during development, kept outside this repository) |
| WM_StartDataSharing / WM_StepDataSharing / WM_EndDataSharing | 0x020202D8 / 0x02020564 / 0x02020518 |
| WM_GetSharedDataAddress (set layout: aidBitmap, receivedBitmap, data packed by AID) | 0x02020DA4 |
| WM command blocks: 10 in a ring; a block is reused only once bit 15 of its first halfword is set | release check at 0x0201EC9C |
| ARM9 ↔ ARM7 WM messages | PXI FIFO tag 10, value>>6 = pointer to a 0x100-byte block (word 0 = API id) |
| Callback hand-off | driver sets bit 0 of halfword 0x02FFFF96, ARM9 handler (0x0201F2C4) clears it |
| Game link check | 0x02029968: every frame all players must be present and on the same scene; > 60 bad frames → "communication error" |
| GameInfo the joiner's group list reads | ggid 0x00401345, user data "KNF" + host name (UTF-16) |

Sequences recorded from a real two-console session:

- Host: Enable → PowerOn → MeasureChannel ×3 → SetParentParameter → StartParent (beacons) → StartMP →
  SetGameInfo (repeated) → StartParent "child connected" → DataSharing every frame.
- Joiner: Enable → PowerOn → StartScanEx (repeated until the parent is found) → EndScan → StartConnect → StartMP →
  DataSharing every frame.
- DataSharing starts right after the host's StartMP, **before anyone joins**: the Recruit Friends screen itself
  runs on it. So the lockstep must handle players joining and leaving mid-stream.

### The input delay (phase 1 result: solved)

The game is an input lockstep. Each 56-byte DataSharing payload carries the sender's buttons for the current frame
and the 4 before it, plus the scene code and the link frame number. Every console keeps a 16-frame ring of every
player's buttons (0x02134C90, 0x20 bytes per player, 0xC000 = "none yet"), and:

- 0x02028944 checks that every player's entry for frame − 2 is in (else link mode 2 = wait);
- 0x02029650 uses the entries for frame − 3 (buttons held / newly pressed, 0x0212C56C / 0x0212C564);
- 0x0202903c writes the local player's buttons into its own ring and the payload; 0x02028894 stores received ones.

That is an input delay of 2 frames, equal to the hardware's DataSharing latency. With more latency, the check at
0x02028944 only notices 0xC000 (the start of a session), not old entries from 16 frames earlier, so consoles use
different buttons and drift apart; at the stage-start handshake that ends in "communication error". This was
reproduced with two copies on one PC (local wireless) and 2 extra steps of DataSharing latency.

Fix (hooks `kq9e_link_inputs_ready` / `kq9e_link_take_inputs`, `KQ9E_INPUT_DELAY=D`): check frame − D and use
frame − D − 1, and treat frames before the session's first as "no buttons". Results, two copies, scripted play:

| DataSharing latency | Input delay | Result |
|---|---|---|
| 2 (hardware) | 2 (original) | stage reached, in sync |
| 4 | 2 (original) | "communication error" at stage start |
| 4 | 4 | stage reached |
| 8 (~133 ms one way) | 8 | stage reached; 3,016 link frames, 2,457 with movement, **identical buttons used on both consoles every frame**; link frame advanced every step (full speed, no waiting) |

So the delay can follow the measured ping: the lockstep delivers step *k*'s set at step *k + N* on every console
(waiting when the network is late, so the game never sees a missing set), and the game's input delay is set to
*N*. Up to 12 frames (200 ms one way) fits the 16-frame ring. The cost is input lag of N frames for everyone,
which this game tolerates well; N is fixed for a session.

Not yet tested: 3–4 players, and joining/leaving at higher delays beyond the one join in these runs.

## 4. Components

### 4.1 WM service (runtime, native)

- Intercepts the game's tag-10 WM messages before they reach the emulated ARM7, and answers them itself. The
  emulated ARM7 wireless firmware is never used in online mode (offline/single-player is unchanged).
- Hook point, to be settled in phase 1: either the ARM9 function that sends PXI words (replace it for tag 10,
  pass the rest through), or the IPC FIFO write in the runtime's I/O path.
- Answers follow the recorded sequences: state changes, callback blocks shaped like the real ones, command blocks
  released (bit 15), the busy-flag handshake for delivery.
- Scan results are built from the room: the host's published GameInfo (name, group) becomes a `WMBssDesc` in the
  joiner's scan buffer. StartConnect gives the joiner its AID = its seat in the room.
- Disconnects: a player who leaves or goes silent for 8 s → BEACON_LOST / DISCONNECTED to the others, the way a
  console out of range would look. The game returns to group select.

### 4.2 DataSharing lockstep (runtime, native)

- Replaces `WM_StartDataSharing`, `WM_StepDataSharing`, `WM_EndDataSharing` via `kq9e/config/hooks.txt`.
- Step numbers are set by the host. Each player sends its 56 bytes for step *k*; Step returns the full set for
  step *k − N* (see 3), laid out the way `WM_GetSharedDataAddress` expects.
- Roster changes are part of the step stream: the host declares "seat N in from step K / out from step K", so all
  copies agree on who was present in every step. A departed seat's data is filled the same way on every copy.
- The latency in steps, N, is chosen when the session starts from the measured ping (max one-way between any two
  players through the relay, in frames, plus a margin), 2 ≤ N ≤ 12, and the game's input delay is set to N.
- If a step's set is not complete, Step waits (the emulator pauses) instead of returning without data, so the game
  always sees exactly N steps of latency. The app shows "Waiting for P2…" when that lasts.
- **Desync check**: every 60 steps each copy sends a hash of a few game-state values (scene, player positions,
  rupees, RNG). A mismatch is logged and shown; it should never happen, so this exists to catch bugs.

### 4.3 Network client (app)

- One UDP socket to the relay (the relay address is a setting; the default entry is a relay on this PC — see 4.5).
- Packets: HELLO (protocol version, game build id, name), ROOM (create / join by code / seat list), STEP
  (seat, step, 56 bytes; each packet also repeats the last 8 steps, so one lost packet costs nothing), ROSTER,
  PING/PONG, CHAT, BYE.
- Steps are zero-run encoded (most of the 56 bytes are usually zero).
- Players must run the same build: the game module's manifest hash is part of HELLO; mismatches are refused with
  a clear message ("P2 has a different version").
- Group compatibility includes the game region. USA (`KQ9E`) and Europe (`KQ9V`) clients cannot share a
  room: the game's own wireless layer filters by a game ID that differs between regions, so
  cross-region play is impossible for now. The client reports: "Rooms are per game region
  (USA/Europe)."
- Mixed-language rooms are allowed. Desync checks ignore the language-text blocks — the 15 localized
  text/UI blocks identified for USA and 14 for Europe, plus shared block 8489 — and the sprite-attribute
  (OAM) shadow tail. Verified over the public relay with USA/Europe pairs and an EU four-player
  en/fr/de/it session (0 differing desync regions).
- Online mode turns off "pause while menus are open" (one paused player would stall everyone).

### 4.4 Relay server (separate program)

- Rooms keyed by a short random code (for example 6 letters/digits), 4 seats, room closes when empty.
- Forwards STEP / ROSTER / CHAT between the seats of a room. It never runs the game and stores nothing.
- Measures each seat's ping and reports it to the room.
- Limits: packet size, packets per second per address, rooms per address, idle timeout.
- Small standalone C++ (or Go) program, one UDP port, no dependencies; Docker image for amd64 and arm64.
- Deploy details (host, port, firewall) live outside this repository.

Bandwidth, worst case (4 players, 60 packets/s each, ~150 bytes per packet with the 8-step redundancy): about
36 KB/s into the relay and 110 KB/s out (each packet goes to 3 others), under 1 Mbit/s, about 0.4 GB per hour of
play. CPU use is negligible.

### 4.5 App UI (built)

**Multiplayer → Online play...** opens a side window:

- **Your name** and **Relay**: a saved list of relays (name, host, port) with Add / Edit / Remove, stored in the
  `[online]` section of `settings.ini` with the last one used. Default entry: a relay on this PC.
- **Rooms on this relay**: name, host, players (n/4), open or locked, refreshed every 3 s. Join (or double-click)
  asks for the password when the room is locked; **Create room...** takes a name and an optional password.
- **In a room**: seats with names, the room host and each player's ping as the relay measures it, the input delay
  (for the group playing, or the one a new group would get), and **Leave room** (asks first if a group is playing).
- The game's own menus do the rest: one player chooses Create a group, the others Join a group, and only see
  groups in their room. Pausing is off while online.
- Room chat is built, as is removing a player (the room host can kick a seat; the relay keeps its own
  address ban list).

Passwords go to the relay as a hash, never in clear. It keeps friends out of each other's rooms; it is not strong
security (UDP is unencrypted). Relays carry no game data, ROMs or saves, and use no Nintendo names or logos.

### 4.6 Input delay (automatic)

The relay pings every seat once a second and reports each seat's ping (worst of the last 10) to the room. When the
host's game starts a group, the delay is worked out from the two highest pings and fixed for that group; the other
consoles take the host's value:

    delay = clamp(ceil((p1 + p2) / 2 * 60 / 1000) + 1, 2, 12) frames

Each seat's ping is the 8th lowest of its last 10 answers (one spike does not raise the delay), and clients answer
the relay's pings from a receive thread, at once. There is no manual setting. If the network gets slower than the delay during play, the game slows down instead of
breaking.

### 4.7 Drops, reconnecting, desync check, chat (added in protocol 3)

- **Held, not broken:** when the next step needs a player's data that has not come, the app stops running frames
  (the game never sees a gap) and keeps drawing. A slow player shows "Waiting for <name>..."; one the relay has not
  heard from for 3 s shows a popup with a 60-second countdown and **Return to lobby**. A console that lost the relay
  shows "Reconnecting..." with the same countdown.
- **Reconnect:** after 2.5 s of silence the client opens a fresh socket and rejoins with its seat token; the relay
  gives the same seat back (from any address) and keeps a silent seat for 65 s. Play resumes where it stopped.
- **Giving up** (60 s, or Return to lobby): the host drops the player from the group, which the game handles as a
  DS going out of range (its own "communication error" / "connection lost"). A dropped player who comes back is
  told and its game ends the group too. Leave room still ends things at once.
- **Desync check:** every 60 steps each console hashes 523 blocks of main RAM known (from 2-, 3- and 4-player
  test runs) to hold shared game state, in 64 regions, and sends them; 4 or more regions differing on 3 checks in a
  row warns the players and logs the step. Fewer differences are only logged (console-local memory the tests missed).
- **Room chat** in the Online play window (relayed as program messages; no relay change), with join / leave notices
  and chat shown as messages when the window is closed.


### 4.8 Direct connections (opt-in)

Off by default: every packet goes through the relay, and no player learns another's IP address.

- "Allow direct connections" (Preferences, General; settings.ini `direct = on|off`). The client tells the relay
  (`kDirect`); the relay shares a player's public and local addresses (`kPeers`) only between players who both allow
  it. A player who leaves it off is never sent anyone's address, and nobody is sent theirs. Old clients never send
  `kDirect`, so they count as off.
- Between two players who allow it, each probes the other's addresses (`kP2PProbe`/`kP2PAck`, with the room key) and
  game data goes straight between them where the routers allow it (`kP2PData`; the rest through the relay with
  `kDataTo`). Chat, leaving and drop notices always go through the relay.
- Turning it off mid-game: the client forgets the addresses and paths, stops answering probes, tells the relay (which
  re-announces, so the others drop the path at once); game data already in flight is still taken. Tested: off at
  frame 2200 of a game, play continued on the relay without a hold, in sync.
- On reclaiming a seat after a drop, the relay forgets the setting until the client says it again.
## 5. Failure behaviour

| Situation | Result |
|---|---|
| Packet loss | Covered by the 8-step redundancy; long loss → waiting |
| One player slow | Everyone waits for that player (lockstep) |
| Player leaves the room, or is gone 60 s / "Return to lobby" | Their data stops, as when a DS goes out of range; the game ends the session for everyone with "Connection to the group has been lost" and returns to Create / Join. The room stays, so a new group can be made |
| Host drops | Same; the relay hands "room host" to the next seat |
| Version mismatch | Refused at join with a message |
| Desync (should not happen) | Logged with the step number; session continues, players warned |

Saves are never touched by netplay beyond what the game itself writes.

## 6. Testing

- Unit: lockstep with a simulated network (latency, jitter, loss, join/leave at random steps), 4 seats.
- Two and four copies on one Linux machine through a local relay, scripted inputs, desync check on.
- Artificial latency (`tc netem`) at 20/40/80 ms one-way and 5% loss: measure steps/s and check the stage-start
  handshake.
- Windows: two copies on one PC, then two PCs, then a real friend through the public relay.

## 7. Phases

| Phase | Work | Done when |
|---|---|---|
| 1. Spike (done) | Local wireless on Linux; DataSharing hook; input delay found and made configurable | Delay > 2 works: tested to 8 |
| 2. Lockstep + WM service, local | WM service, DataSharing lockstep, in-process loopback transport | Two copies on one PC reach a stage together |
| 3. Relay + client | Relay server, UDP client, rooms, codes, version check | Two copies through a relay on the same machine |
| 4. UI | Host/Join, room panel, waiting indicator, chat | Playable without command-line flags |
| 5. Internet | Deploy relay, netem tests, Windows tests with a friend | A full stage with a remote player |
| 6. Polish | Auto delay (if phase 1 allows), reconnect to room, desync check tuning | — |

## 8. Open questions

- Join codes vs also allowing direct IP / LAN without the relay (easy to add later on the same protocol).
- Chat: text only, or skip at first.

## 9. Phase 2 results: the WM stand-in and the relay

Built (`kq9e/netplay/`):

- `wm_net.cpp`: answers the game's tag-10 WM commands instead of the emulated ARM7 (hook on PXI_SendWordByFifo,
  0x0201A1DC), delivering callbacks through the ARM7's IPC FIFO with the busy-flag handshake
  (`ntr::nitro::ipc_send_from_arm7`), and keeps the WM status block the way a recorded real session does. Lobby:
  parents announce themselves (and their game info) through the relay; a scan lists them; connect is answered by
  the parent, which gives the child its AID and the step its data counts from. Children get BEACON_RECV
  indications with the parent's current game info every ~200 ms (the game keeps its group state there; without
  them a third player never leaves the joining scene). WM_SetEntry closes the group to new players.
- DataSharing (Start/Step/End) is the lockstep: sets carry aidBitmap = the session's (0xF) and receivedBitmap =
  who was in the group at that step, laid out as WM_GetSharedDataAddress expects. A missing set is waited for (up
  to a second per call) instead of skipped: the game ends a session after about a second of steps without data.
- `net_client.cpp`: UDP to the relay, rooms, rejoin after 8 s of silence. Test-only `KQ9E_NET_LAG_MS=a,j`.
- `relay_main.cpp` (`kq9e-relay`): rooms of up to 4 seats, forwards packets, IPv6 dual-stack or IPv4.
- Enabled for testing with `KQ9E_NET=host:port/room/name` and `KQ9E_NET_DELAY=N`.

Tests (headless copies on one Linux machine, scripted buttons, emulated wireless link off):

| Players | Delay | Added lag | Result |
|---|---|---|---|
| 2 | 2 | none | Lobby, colors, stage select, Chambers of Insight |
| 2 | 8 | none | Same, plus 3,333 link frames (2,519 with both moving): **identical buttons on both consoles every frame**, full speed |
| 2 | 8 | 50 ms ±15 ms per packet | Identical every frame (3,128 frames), full speed |
| 2 | 2 | 50 ms ±15 ms | No disconnect: the game slows down (each step waits) and keeps going |
| 3 | 6 | none | Chambers of Insight; identical buttons on all three consoles for 3,702 link frames (949 with all three moving) |
| 4 | 6 | none | Chambers of Insight; identical buttons on all four consoles for 3,507 link frames (530 with all four moving) |

Found on the way: a group closed with WM_SetEntry must stop taking players (a third player who joined after the
host pressed Begin was stuck in the joining scene), and children need the parent's beacons (above).

Later additions (first added in protocol 2): room names, password hashes, a room list, relay-measured ping, automatic delay, the
Online play window (4.5, 4.6), and leaving: a player who leaves is dropped from the sets from the next unused step,
and both consoles return cleanly to Create / Join (the WM status block must also be updated for END_MP,
END_PARENT and RESET, or the game loops on RESET). Retested after these changes:

| Players | Delay | Added lag | Result |
|---|---|---|---|
| 2 | auto (6) | 50 ms ±15 ms | Identical every frame, full speed |
| 3 | 6 | none | Identical on all three consoles (1,047 full sets) |
| 2 | auto | none, via the window | Create locked room, wrong and right password, group to color select, leave mid-session: both back at Create / Join |

Done since: real internet play through the project's public relay (protocol 5) and room chat. Still
unsupported: joining a group that is already playing — join from a fresh lobby.
