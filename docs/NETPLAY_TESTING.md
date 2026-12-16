# Automated netplay testing

`tools/netplay-test.ps1` drives one host and up to three joiners from boot into
gameplay, through a relay, and reports pass or fail. It exists because netplay bugs
(joins, desyncs, stalls) do not show up in unit tests.

## Relay and client versions must match

- **Same version required:** the relay and every client must be the same build /
  protocol version. A protocol mismatch is refused, not downgraded.
- **Redeploy the relay on every bump:** the relay must be redeployed whenever the
  protocol is bumped. The current value is **5**.
- **The symptom is silent:** the game appears to start but never joins a room, with
  no error message. If joining fails with no explanation, check versions first.
- **Check the version:** `kProtocol` in `kq9e/netplay/protocol.hpp`.

## What it needs

- A built tree: `build\release\kq9e\kq9e-headless.exe` and `kq9e-relay.exe`.
- Your own ROM and a 16 KB save (both are game data and are never committed).
- A relay: either a local one (`-LocalRelay`) or a reachable host.

It is **not** part of `ctest`, because it requires game data. `ctest` must keep working
on a machine with no ROM.

## Always copy the seed save fresh

**Never reuse a previous run's output save.** Copy the pristine seed
(`build/release/netplay-seed/save_P1.sav`) fresh for every run. Measured: with that seed, five
consecutive 60 fps / 9,000-frame warp runs with rollback enabled in the test harness
(`-Rollback`, i.e. `KQ9E_NET_ROLLBACK=1`; rollback is disabled in the desktop app) all join and
warp (PASS 5/5).

- **Do not run another diagnostic against the same save first.** A long render/state run
  against the save you are about to test will itself advance it and produce this exact failure.
  That is how it was just hit.
- **Why it fails:** an advanced save shifts in-game menu timing, so both players select
  **Create Group** before either issues a scan. `StartParent` and `StartScanEx` are separate
  ROM commands, and the existing retry never runs because no scan was ever attempted.
- **How to recognise it:** `P2 scan count=0` in the joiner log, both sides parent
  (`DataSharing start ..., parent, delay 2`), `link frame 0` for the whole run, `joins=0`.
- **Correct response:** re-run with a fresh seed copy. Do **not** widen a timeout — no retry,
  timeout or protocol change can fix a scan that never started; the scan must actually start.

## Running it

Two players against a local relay:

```
powershell -ExecutionPolicy Bypass -File tools\netplay-test.ps1 `
  -Relay 127.0.0.1:17919 -Room mytest -Password somepassword `
  -Players 2 -LocalRelay -Save "path\to\your\save.sav"
```

Four players against a remote relay (the release gate):

```
powershell -ExecutionPolicy Bypass -File tools\netplay-test.ps1 `
  -Relay <relay-host>:<port> -Room <room> -Password <password> `
  -Players 4 -Save "path\to\your\save.sav"
```

The relay address, room and password are deliberately not stored in this repository.
Pass them on the command line.

## What it checks

| Check | Meaning |
|---|---|
| host has `child ` line | a player joined the host's group |
| each joiner has `connected as aid` | each joiner entered the shared session |
| every instance has `link frame > 100` | the game actually started playing |
| no `fatal:` | no crash in any instance |
| no real desync (engine verdict) | the engine never declared a desync |

A single region differing in a desync check is **not** a failure. The engine treats
one or two differing regions as console-local memory and only declares a desync when
four or more regions differ across three consecutive checks.

## Timings

The script prints the worst frame time per instance, measured only while every player
is present. Timings from a four-player run on one PC measure the test rig, not the
netcode: four emulations share one machine. Use the two-player run for anything about
performance.

## Known limitations

- The host presses Begin at `-HostBeginFrame` (default 4200). Joiners are launched
  `-StaggerSeconds` apart (default 3), so a four-player run needs the host to wait for
  the last joiner. `-Frames` defaults to `HostBeginFrame + 2000` and the script refuses
  a frame count that leaves too little time after Begin.
- A player who disappears freezes the others for the hold timeout (60 s) by design:
  lockstep cannot advance a frame without that player's step. This is not a
  performance problem.
