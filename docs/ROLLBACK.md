# Rollback netcode: plan

Status: implemented in the engine and verified in headless tests. In this release rollback
is **disabled**: delay-based lockstep (NETPLAY.md) is the shipped path, the Preferences
control has been removed, and rollback is enabled only for tests via the headless environment
variable `KQ9E_NET_ROLLBACK=1` (`tools/netplay-test.ps1 -Rollback`). Existing `settings.ini`
values (`rollback = auto`) are ignored. The design and measurements below are the record of
the engine feature.

## Goal

Your own button presses show up on your screen after the game's own 2-frame delay, whatever the network latency.
Other players' inputs are guessed until they arrive; when a guess was wrong the game is put back to the last frame
everyone agreed on and run forward again with the real inputs, within one displayed frame.

## What the measurements say

- **Prediction works for this game.** Each player's per-step DataSharing payload (56 bytes) is: a 4-byte header,
  the game's link state byte, the current buttons, the 4 previous frames' buttons, the link frame counter, six
  constant halfwords and a per-console constant (`0x0217D194[1]`, low 2 bits of +0x24). Guessing "same buttons as
  last time, frame + 1, history shifted" is exactly right, during play, 97.6 % of the time one step ahead, 91 %
  four steps ahead, 84 % eight steps ahead (scripted test inputs, which change more often than a person's). Every
  miss is a button change; nothing else in the payload is unpredictable.
- **In menus the link frame counter does not advance**, so the guess is wrong in a different way. Menus do not need
  low latency: rollback only runs while the frame counter advances (gameplay); menus keep the hold-and-wait lockstep.
- **The machine can be saved.** melonDS saves the whole DSi (`NDS::DoSavestate` + `DSi::DoSavestateExtra`).
  What melonDS does not see is ours: the recompiled ARM9's registers (`NtrCpu`, banked registers), the runtime's
  bookkeeping (input latch, frame counter, guest threads), and **the host stacks of suspended guest threads**:
  every NitroSDK thread runs on its own fiber, so at a frame boundary guest code is suspended in the middle of
  recompiled functions on several host stacks.

## Design

### R1. Save and load the whole machine at a frame boundary (runtime)

- `Runtime::save_state(State&)` / `load_state(const State&)`, callable only from `Host::on_frame`.
  `save_state` works like `setjmp`: it returns false when it saved, and true again later when `load_state`
  brought the machine back to that point.
- A helper fiber does the copying, so that every guest fiber (including the one that called) is suspended with its
  context saved: switch to the helper, copy, switch back. Loading: switch to the helper, restore all memory, switch
  to the fiber that was current when the state was saved; it resumes inside its own earlier `save_state`.
- A state holds: the melonDS savestate (in memory), `NtrCpu` and the banked registers, the runtime fields that
  change while playing, and for every live guest fiber its saved context and the used part of its stack (from its
  saved stack pointer to the top: a few KB). Restored to the same addresses, so pointers into the stacks stay valid.
- Fibers that ended inside the rollback window are not freed until they are older than the window (a fiber in a
  state must still exist when that state is loaded); fibers created after a state are freed when it is loaded.
- Host-side render caches (gx_stream, gl_between) are reset after a load; at worst a frame of interpolation is lost.
- **Windows**: OS fibers keep their context out of reach. The runtime gets its own context switch (x86-64, both the
  System V and Microsoft ABIs; it also updates the TIB stack fields on Windows), used on every platform when
  rollback is available, so that the context and stack bounds of every fiber are ours to copy.
- Test: save at frame N, run to N+M recording a hash of RAM and the screen every frame, load, run again: the hashes
  must match frame for frame. Measure the time of save and load (budget: well under 2 ms together).

### R2. The netplay layer (wm_net)

- During play, DataSharing `Step` no longer waits for the others: a step whose set is incomplete is completed with
  guessed payloads (last real payload of that player, advanced as above), and the machine is saved before that
  frame runs (ring of states, one per frame, as deep as the rollback window: 8 frames, 133 ms of latency hidden
  on top of the input delay).
- When real data arrives for a step that ran on a guess and differs from it: load the state saved before that
  step and run the frames again up to the present with the real data (and new guesses for what is still missing),
  without presenting video or audio for the frames run again; the local player's buttons are replayed from a
  per-frame record so the re-run is identical for them.
- Data older than the window that is still missing: hold (as now).
- The game's input delay goes back to its own 2 frames during rollback play; the automatic delay is no longer
  needed for latency (only as the fallback).
- The desync check keeps running (hashes only for steps that ran on real data).
- WM events (a player joining or leaving, group end) are never rolled back: they clear the state ring first.

### R3. The frame driver (app and headless)

- `on_frame` decides per frame: run normally, or load and re-run k frames (silently) before this one.
- Audio of re-run frames is dropped; video is presented only for the final frame.
- If re-running cannot keep up (a slow PC), rollback turns itself off for the group (back to delay-based), with a
  message.

### R4. Tests

- R1 determinism test (headless, Linux and Windows under Wine).
- 2, 3 and 4 players with 50 to 150 ms of added latency and jitter: inputs and desync hashes identical on every
  console, no holds while latency is within the window; drops and Return to lobby still work.
- CPU cost per frame with rollbacks happening.

### R5. Settings

- **Current release:** there is no Preferences control. The desktop app forces rollback off,
  the `settings.ini` loader ignores any legacy `rollback` key (`rollback = auto` included),
  and the saver writes `rollback = off`. Rollback is enabled only in headless tests, via
  `KQ9E_NET_ROLLBACK=1` (`tools/netplay-test.ps1 -Rollback` sets it for each instance).
- **When enabled (tests):** a group uses rollback only if every player has it on. A PC that
  cannot keep up (saving over half a frame on average, or 3 rollbacks over 4 frames long in
  10 s) stops guessing, settles the open guesses, turns rollback off for the session and says
  so in chat; the next group uses the normal delay. The lobby only shows which mode is in use.

## Results so far (headless tests, Linux; rollback remains test-only in this release)

| Test | Guessed steps | Rollbacks | Desync checks | Differ |
|---|---|---|---|---|
| R1 replay, 720 frames | – | – | – | identical |
| 2 players, 50 ±15 ms | ~1,400 | 27 | 27 | 0 |
| 3 players, 60 ±20 ms (3 runs) | 48–243 per console | 1–8 | 77–80 | 0 |
| 3 players, 90 ±30 ms | 48–196 | 2–4 | 79–80 | 0 |
| 2 players, 50 ±15 ms, 5 s and 8 s blackout | 636–717 | 8–9 | 26–27 | 0 |

- Guessing only happens in play (link state 0x50). Menus carry state-dependent data and run on real data only.
- Save about 3.7 ms, load about 4.2 ms per rollback (sandbox CPU; was 18 ms). The load used to rebuild the ARM9's
  1M-entry timing table up to four times and the runtime's page tables once; now they are only rebuilt when what they
  come from changed (replays still identical). What is left is mostly copying the 16 MB of main RAM each way;
  dirty-page tracking would be the next step.
- Desync checks during rollback play: a hash is held until the state it came from is final (no open guess for it, and
  30 steps for revisions), then sent; checks run only in play (the hashed memory was picked from play).
- Lost payloads (e.g. while a player reconnects) are asked for again (`kResend`) once the sender's own resends are
  past: with rollback the sender may have run ahead, and the payload would otherwise never come (the guess for it
  would stay unchecked).
- Windows uses a custom fiber switch for state saves (default since it passed `fiber-test` on real hardware;
  `NTR_FIBERS=os` goes back to the OS fibers, without rollback).
- Testing note: leftover headless processes from an earlier run join the next run's room and cause false
  mismatches; the test scripts now kill them first.
