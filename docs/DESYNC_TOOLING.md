# Netplay Desync Diagnostics

Quick reference for the desync and write-trace diagnostics in `kq9e/netplay/wm_net.cpp` and `runtime/src/runtime.cpp`.

All `net:` diagnostics are **on by default**: they are written to `stderr` and into the game's `logs/log-<pid>.txt` (in the `logs/` folder beside the program, which keeps the last 10 `log-<pid>.txt` files, each capped at 2 MiB, plus `ntr-fatal.log`, truncated at start when oversized; credential-style values and absolute paths in both logs are redacted). Set `KQ9E_NET_LOG=0` (also `false`, `off` or `no`, case-insensitive) to disable the chatty per-frame lines; reportable events (desync, relay refusals, mod mismatch, admitted delay, DataSharing start) are always logged regardless. `wrtrace` logs directly to `stderr` whenever enabled.

---

## 1. Enabling each diagnostic

### `KQ9E_NET_HASH_EVERY=<N>`
- **Where:** `kq9e/netplay/wm_net.cpp` (`hash_every()`)
- **Default:** `60` steps (`kHashEvery`).
- **Usage:** Set `KQ9E_NET_HASH_EVERY=1` to hash and compare all 64 memory regions (`kDesyncBlocks`) at **every** `ds_step` instead of every 60 steps (net diagnostics are on by default; `KQ9E_NET_LOG=0` silences the chatty ones).
- **Related:** `KQ9E_RB_DEBUG=1` adds `desync hash at step <S> (preds <N>, first <M>)` and `hash for step <S> never settled` lines.

### `KQ9E_NET_RBDBG=1`
- **Where:** `kq9e/netplay/wm_net.cpp` (`rbdbg_on()`)
- **Usage:** Set `KQ9E_NET_RBDBG=1` to dump memory blocks, per-seat inputs, RNG/entity snapshots, and rollback round-trip checks (net diagnostics are on by default; `KQ9E_NET_LOG=0` silences the chatty ones):
  - Dumps up to `kRbdbgMaxBlocks = 64` 256-byte blocks per desync event for every differing region.
  - Logs `swaplog` and `rnglog` at each `desync_check` step.
  - Logs `rbdbg rt` on every rollback `load_state` to verify the savestate round-trip is lossless.

### `KQ9E_NET_WRTRACE=<spec>` and filters
- **Where:** `runtime/src/runtime.cpp` (`init_wrtrace()`, `maybe_wrtrace()`)
- **Usage:** Unmaps the 4 KiB (`0x1000`) fast-write page(s) in `write_pages_` so writes go through `ntr_write{8,16,32}_slow` and print `wrtrace` lines.
  - `<spec>` accepts a hex address, a hex range `start-end`, or a comma-separated list of addresses/ranges (capped at `kWrtraceMaxPages = 32` 4 KiB pages):
    - `KQ9E_NET_WRTRACE=0212e230`
    - `KQ9E_NET_WRTRACE=0212e200-0212e2ff`
    - `KQ9E_NET_WRTRACE=0212e230,021349c8-02134a08`
- **Frame window:**
  - `KQ9E_NET_WRTRACE_FROM=<frame>`: suppress `wrtrace` output while `g_wrtrace_frame < N` (decimal).
  - `KQ9E_NET_WRTRACE_TO=<frame>`: suppress `wrtrace` output once `g_wrtrace_frame > N` (decimal).
- **Noise reduction:**
  - `KQ9E_NET_WRTRACE_EXACT=1`: only log writes whose `[addr, addr + sz - 1]` overlaps the exact `<spec>` addresses/ranges (instead of every write on the watched 4 KiB page).
  - `KQ9E_NET_WRTRACE_CHANGES=1`: only log writes where the new value differs from the existing bytes in `read_pages_` before the write.
- **Function names (`fn=`):** Recompiled code does not maintain `r[15]`, so `fn=` is `00000000` unless the game module is built with `-DKQ9E_TRACE_ENTRY=ON` (which enables `NTR_ENTER` into the 64-entry ring buffer `g_entries`).

---

## 2. Line formats

### Step & hash diagnostics (`wm_net.cpp`)
- `net: frame <F>: state <st> queue <q> busy <b> ds <ds> step <S> link frame <lf>`  
  Periodic 120-frame heartbeat; maps local host `frame` to shared `ds_step`.
- `net: desync check: step <S>, <D> regions differ from <seat>:<regions> (masked <M> bytes differ)`  
  Emitted when >= 1 of the 64 regions differs from `<seat>` at `ds_step` `<S>`. The `masked <M> bytes differ` count is now always `0`: hash packets no longer carry the masked bytes (they pushed packets over the relay's size limit and silently disabled desync checks), so it carries no diagnostic value.
- `net: DESYNC with <seat> at step <S> (this_seat=<N>, <D> of 64 regions differ:<regions>, masked <M> bytes differ, ds_delay=<delay>, rollback=<on|off>)`  
  Emitted once 3 consecutive checks (`desync_strikes >= 3`) have `diff >= 4`.
- `net: rbdbgfirst step <S> seat <seat> regions <r0 r1 ...>`  
  First step where any region differed (logged once per session).
- `net: rbdbgblk step <S> region <R> addr 0x<addr> : <32 hex chars>`  
  First 16 bytes (little-endian byte order) of the 256-byte block at `0x<addr>` in differing region `<R>` at step `<S>`. If more than 64 blocks differ, followed by `net: rbdbgblk step <S> truncated <N>`.  
  **Trap (`wm_net.cpp:1830-1841`):** hashes are settled and compared >= `kHashSettle` (30) steps *after* step `<S>`, and `rbdbgblk` reads **live RAM** (`rbdbg_cpu->read_pages`) at `compare_hashes` time while labeling it with the earlier step `<S>`. As a result, `rbdbgblk` shows downstream state >= 30 steps later and cannot reliably identify the first differing byte at step `<S>`.
- `net: rbdbgin step <S> seat <seat> : <112 hex chars>` (or `net: rbdbgin step <S> missing`)  
  The 56-byte `StepData` input payload used for `<seat>` at step `<S>`.
- `net: swaplog step <S> slot0 <8hex> slot1 <8hex> ent0 <8hex> ent1 <8hex>`  
  32-bit reads of `0x0212E578`, `0x0212E608`, `0x0212CE90+40`, `0x0212CE90+188`.
- `net: rnglog step <S> rng <8hex> permhash <8hex> idx <2hex> count <2hex>`  
  32-bit RNG word at `0x0212C530`, 64-byte FNV-1a hash of `0x021349C8..+64`, and bytes at `0x0212C7A8+75` / `+0`.
- `net: rbdbg rt step <S> <D> regions differ[ first <R>]`  
  Compares `state_hashes` before and immediately after `load_state` on rollback; `0 regions differ` confirms lossless savestate round-trip.

### Write trace (`runtime.cpp`)
- `wrtrace frame=<F> fn=<8hex> lr=<8hex> addr=<8hex> val=<8hex> sz=<1|2|4>`  
  - `frame`: local `RuntimeImpl::frames_` (restored on `load_state`).
  - `fn`: most recent `NTR_ENTER` address (`00000000` without `-DKQ9E_TRACE_ENTRY=ON`).
  - `lr`: `c->r[14]` at the slow write call.
  - `addr`: guest write address.
  - `val`: value passed to `ntr_write{8,16,32}_slow`.
  - `sz`: write width in bytes (`1`, `2`, or `4`).

---

## 3. The frame-vs-step alignment trap

**Never align P1 and P2 logs by `frame`.**

- `frame` (`RuntimeImpl::frames_`, printed in `wrtrace frame=<F>` and `net: frame <F>`) is **local to each instance**. Staggered launches (`StaggerSeconds`), lobby wait times, network stalls, and rollback rewinds cause P1 and P2 to reach the same simulation point at different `frame` numbers.
- `ds_step` (printed as `step <S>` in `net:` lines) is the **shared deterministic timeline** across all consoles.
- Always compare `desync check`, `rbdbg*`, `swaplog`, and `rnglog` by `ds_step`.
- Because `KQ9E_NET_WRTRACE_FROM` and `KQ9E_NET_WRTRACE_TO` gate on local `frame`, use each console's `net: frame <F>: ... step <S>` heartbeat lines to find the local `frame` window corresponding to your target `ds_step` (with a +/-200 frame margin).

---

## 4. Log-size warnings

- **`KQ9E_NET_WRTRACE` without `_FROM`/`_EXACT` produces 156 MB+ logs:** Unmapping a 4 KiB page traps *every* write on that page from frame 0 onward. On hot RAM pages (e.g., `0x0212E000`), this logs thousands of lines per frame, blows up stderr logs to 156 MB+, and slows execution.
  - Always combine `KQ9E_NET_WRTRACE` with `KQ9E_NET_WRTRACE_FROM=<frame>` (and `_TO=<frame>` when known).
  - Add `KQ9E_NET_WRTRACE_EXACT=1` once you have a specific address or narrow range.
  - Add `KQ9E_NET_WRTRACE_CHANGES=1` to skip redundant writes that write the same value already in RAM.
- **`KQ9E_NET_HASH_EVERY=1` + `KQ9E_NET_RBDBG=1`:** Once a desync starts, every subsequent step logs up to 64 `rbdbgblk` lines plus `rbdbgin` lines. Keep test runs short (e.g., `Frames` just past the first divergence) when both are enabled.

---

## 5. Comparing logs with `tools/desync_diff.py`

`tools/desync_diff.py` streams P1 and P2 stderr logs line-by-line (safe on 156 MB+ files), aligns all `net:` diagnostics by `ds_step`, and reports the first divergence for `desync check`, `rbdbgin` (inputs), `swaplog`, `rnglog`, and `rbdbgblk` (optionally filtered to a single address via `--addr 0x...`). Passing `--wrtrace` also diffs `wrtrace` `(addr, val)` sequences between P1 and P2 and annotates each event with an approximate `~step` interpolated from each console's `net: frame ... step ...` heartbeats:

```powershell
python tools/desync_diff.py p1.err p2.err --addr 0x0212e230
python tools/desync_diff.py p1.err p2.err --wrtrace --addr 0x0212e230 --context 5
```
