# Four Swords Recomp: online play design

Status: design, not started. Covers 2–4 players over the internet, each running their own copy of the game,
connected through a small relay server. Nothing here needs players to share ROMs, saves or game data.

## 1. Goal

- Up to 4 players, each on their own PC with their own setup (own ROM, own save).
- Players find each other with a short **join code**. Nobody opens ports.
- The game's own multiplayer runs unchanged: Create a group / Select group, colour select, stage select, play.
- Bad network = the game slows down or waits; it never desyncs silently and never corrupts a save.
- Windows first; the client code stays portable (Linux builds already work).

Out of scope: play with real DS/DSi consoles, Download Play, rollback, spectators, matchmaking with strangers.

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
- **Rollback.** Needs save states of the whole emulated machine every frame and re-simulation. Large effort and
  unnecessary for a co-op game that already tolerates waiting.
- **Every PC runs all four copies, only buttons are sent.** Every machine must then produce bit-identical results
  for the whole system, including things like the real-time clock; one difference breaks it with no way back.

## 3. What is already known about the game

Addresses are ARM9, KQ9E. They come from tracing two emulated consoles playing together and are the same in the
recompiled build (same code).

| Thing | Address / value |
|---|---|
| WM_Enable … WM_SetEntry | 0x0201F838 … 0x02020F68 (full table in `docs/netplay/wm_flow.md` on the project drive) |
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

### The 2-step rule (main risk)

The game assumes DataSharing data arrives **exactly 2 steps** after it was sent (the real hardware's "double mode"
latency). The stage-start handshake aligns a 48-frame phase counter on that assumption; with 3 or 4 steps the joiner
falls behind, sees the host leave the phase early, aborts, and the link check ends the session.

So the lockstep must show the game a 2-step latency. When the network is slower, the game has to wait:

- Waiting budget: 2 steps ≈ 33 ms one-way between the two slowest players (through the relay).
- Beyond that every step waits, and the game slows to about `2 / one-way latency` steps per second.
  60 ms one-way → ~33 steps/s (about half speed).

Friends spread across the country are often 30–80 ms apart through a central server, so **this rule decides whether
online play is fun**. Phase 1 is a spike on it (section 7): find where the game builds in the 2-step assumption and
make it follow the real delay. If that works, the delay can be picked from the measured ping (for example 4–6
steps) and the game runs at full speed with ~100 ms of input delay, which is fine for this game. If it does not,
the fallback is full speed for close players and slowdown for far ones.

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
  step *k − 2* (see 3), laid out the way `WM_GetSharedDataAddress` expects.
- Roster changes are part of the step stream: the host declares "seat N in from step K / out from step K", so all
  copies agree on who was present in every step. A departed seat's data is filled the same way on every copy.
- If a step's set is not complete, Step waits (the emulator pauses) up to 250 ms, then returns "no data yet" and
  the game retries next frame. The app shows "Waiting for P2…" when that lasts.
- **Desync check**: every 60 steps each copy sends a hash of a few game-state values (scene, player positions,
  rupees, RNG). A mismatch is logged and shown; it should never happen, so this exists to catch bugs.

### 4.3 Network client (app)

- One UDP socket to the relay (the relay address is a setting; the default is the project's public relay).
- Packets: HELLO (protocol version, game build id, name), ROOM (create / join by code / seat list), STEP
  (seat, step, 56 bytes; each packet also repeats the last 8 steps, so one lost packet costs nothing), ROSTER,
  PING/PONG, CHAT, BYE.
- Steps are zero-run encoded (most of the 56 bytes are usually zero).
- Players must run the same build: the game module's manifest hash is part of HELLO; mismatches are refused with
  a clear message ("P2 has a different version").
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

### 4.5 App UI

- **Multiplayer → Host online**: creates a room, shows the code (copy button).
- **Multiplayer → Join online**: enter a code.
- Room panel (side panel or window, toggled by a hotkey): seats P1–P4, names, ping, status (in menus /
  recruiting / in a group / playing), chat.
- In game, the host uses Create a group as usual; joiners use Select group and see only their room's group.

### 4.6 Planned later: room browser, passwords, saved relays

- **Room browser** (side window): the relay lists its rooms with name, host, players (n/4), open or locked, and
  status (in lobby / playing). Same UDP port and protocol as the game traffic.
- **Password-protected rooms**: the client sends a salted hash, never the password; the relay checks it before
  seating. A lock for friends, not strong security (UDP is unencrypted).
- **Saved relays**: a relay list in `settings.ini` (name + address), the project's public relay as the default
  entry, the last one used remembered. Anyone can run a relay; the program is published with the project.
- **Room chat**, with basic moderation for public relays (host can kick; relay operator can ban an address).
- Relays carry no game data, ROMs or saves, and use no Nintendo names or logos.

## 5. Failure behaviour

| Situation | Result |
|---|---|
| Packet loss | Covered by the 8-step redundancy; long loss → waiting |
| One player slow | Everyone waits for that player (lockstep) |
| Player quits or drops | Others see "communication error" or return to group select, as on hardware |
| Host drops | Room ends for everyone; the relay keeps the room so the host can recreate the group |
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
| 1. Spike | Pick the WM hook point in the recompiled build; find the 2-step assumption in the handshake and test larger delays | We know if delay > 2 is possible |
| 2. Lockstep + WM service, local | WM service, DataSharing lockstep, in-process loopback transport | Two copies on one PC reach a stage together |
| 3. Relay + client | Relay server, UDP client, rooms, codes, version check | Two copies through a relay on the same machine |
| 4. UI | Host/Join, room panel, waiting indicator, chat | Playable without command-line flags |
| 5. Internet | Deploy relay, netem tests, Windows tests with a friend | A full stage with a remote player |
| 6. Polish | Auto delay (if phase 1 allows), reconnect to room, desync check tuning | — |

## 8. Open questions

- Whether delay > 2 is possible (phase 1). Everything else is known work.
- Join codes vs also allowing direct IP / LAN without the relay (easy to add later on the same protocol).
- Chat: text only, or skip at first.
