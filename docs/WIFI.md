# Wi-Fi (melonDS radio model) — census and design note

Measurement only. No code changes.

## 1. Registers actually read and written

Source: `NTR_BUS_CENSUS` over 9,000 frames of `warp2p-green.txt` (this worktree,
`feature/wifi-census`). Tap added to `Wifi::Read`/`Wifi::Write` in
`third_party/melonDS/src/Wifi.cpp`, inert when unset.

Two register groups are touched:

- `0x04804000-0x048043xx` (I/O port block, 256 16-bit words): every word read
  **3 times** per run (256 reads x 3). This is a bulk poll of the command/status
  registers, not a targeted status check.
- `0x04808000-0x048082xx` (baseband / RAM window): a handful of reads each
  (2-27), plus three hot addresses:
  - `0x04808158`: 2,277 reads
  - `0x0480815a`: 1,254 reads
  - `0x0480817c` / `0x0480817e`: 254 reads each

Writes are concentrated in the same two blocks (init sequence), with `0x04808158`
and friends written a few times. Total MMIO: 45,350 reads / 17,308 writes over
9,000 frames, matching the prior census. FireTX runs 19 times, all synchronously
from register writes (call sites `Wifi.cpp:1088, 1115, 1125, 1184, 1201, 2345,
2378, 2439`); 18 power transitions (`SetPowerCnt` at `NDS.cpp:443/804`).

## 2. What FireTX does

`Wifi::FireTX()` (`Wifi.cpp:761`) checks `W_RXCnt & 0x8000`; if the receiver is
disabled it returns immediately. Otherwise it computes which TX slots are pending
(`W_TXSlotLoc* & 0x8000`), masks against `W_TXReqRead` and `~W_TXBusy`, marks them
busy, and calls `StartTX_LocN` / `StartTX_Cmd`. Nothing in those 19 calls produces
an observable reply to the game: `SendMPDefaultReply` only fires when `CurChannel != 0`,
and Four Swords never sets a non-zero channel in this scene. The 18 power
transitions (`SetPowerCnt`) turn the radio on/off during init; after init the radio
stays in whatever state init left it and `FireTX` returns early on every subsequent
call because `W_RXCnt & 0x8000` is clear.

## 3. Is Wi-Fi load-bearing for gameplay state?

No. The Wi-Fi registers live at ARM7 MMIO `0x0480xxxx`, outside the hashed
main-RAM region (the state hash covers main RAM). Nothing in the game's logic
reads a Wi-Fi value and stores it into main RAM in this scene. Netplay here runs
over the WM (local wireless) layer, not melonDS's internet-radio model, so the
radio's transmit results are never observed by the game. melonDS's radio model is
tolerated, not load-bearing: the game configures it during init and then ignores it.

## 4. What a native model would have to cover

- Power on/off (`SetPowerCnt`, `UpdatePowerOn`): 18 transitions, all during init.
- Register read/write surface: the `0x04804xxx` I/O block and `0x04808xxx`
  baseband window, polled in bulk (3 reads per word per run).
- `FireTX` entry point: 19 calls, all returning early after init (receiver
  disabled). A stub that no-ops `FireTX` and returns 0 for reads would reproduce
  the observed behaviour.
- `SetIRQ`/`CheckIRQ`: IRQ 9 on RX buffer empty; never raised in this scene
  (counter 0 in the census).

Unexercised: MP reply generation (`SendMPDefaultReply`), the TX slot state machine
beyond `StartTX_*`, the baseband register programming, and the IRQ path. These are
guarded only by unit tests, not by this game.

## Recommendation

**Minimal stub.** The radio model is not load-bearing for gameplay: a native
implementation needs only the register/power surface plus a `FireTX` that returns
early (as it already does after init) and reads that return 0/`0xFFFF` per the
existing code. No radio, no packet model, no IRQ. This is a small slice, not the
"Wi-Fi needs a model" item it appears to be — that item should be re-scoped to
"Wi-Fi register/power stub" and scheduled after the bus work.
