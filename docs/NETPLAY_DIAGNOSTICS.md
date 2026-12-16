# Capturing a netplay slowdown

If the game slows down after character select, audio gets choppy, or it stutters when a new area loads,
this is how to capture a log worth attaching to a bug report.

Both players need to do this, on their own PC, in the same session.

## What to do

1. Copy `netplay-log.bat` into the folder that holds `FourSwordsRecomp.exe`.
2. Start the game by **double-clicking the .bat**, not the exe.
   A black window opens and stays open for as long as the game runs.
3. Play exactly as you normally would: relay, two players.
4. When the slowdown happens, keep playing a little longer, then close the game
   normally. The black window prints where the log went and closes after you press a key.
5. Send that `netlog-<your-pc-name>.txt` file (the `.bat`'s own capture, written beside
   the exe), and the game's own logs from the `logs/` folder beside the exe too
   (send every `logs/log-*.txt` if several instances ran).

## What it records

The game writes what the online layer is doing to stderr **and** into its own
`logs/log-<pid>.txt` (in the `logs/` folder beside the executable): every relay step,
hold, netplay mode decision and ping measurement, plus admitted delay, relay refusals,
transitions and the desync report. `logs/` keeps the last 10 `log-<pid>.txt` files
(each capped at 2 MiB; the current run's file is never pruned) and `ntr-fatal.log`
(truncated at start when oversized). Credential-style values and absolute paths in
both logs are redacted (`<redacted>` / `<path>`). The `.bat` captures
stderr into the `netlog-*.txt` text file beside the exe; the same netplay lines are
also in `logs/log-<pid>.txt`, which is now the simplest file to send.

It does **not** record personal data, your ROM, your save, or your whole desktop, and
both of the game's logs redact credential-style values and absolute paths as
described above.
**Chat is never written to the game's `logs/log-<pid>.txt`** - it goes to stderr only,
by construction. The `.bat` captures stderr but filters out chat lines
(`net: chat from ...`), so the `netlog-*.txt` it produces should not contain chat.
`logs/log-<pid>.txt` never does.

## Notes

- Netplay diagnostics are **on by default** - `KQ9E_NET_LOG` needs no setting. They
  are written to stderr and into the game's own `logs/log-<pid>.txt` beside the program
  (one file per running instance, truncated at start, each capped at 2 MiB; `logs/`
  keeps the last 10). Set `KQ9E_NET_LOG=0` (also
  `false`, `off` or `no`, case-insensitive) to disable the chatty per-frame lines;
  reportable events (desync, relay refusals, mod mismatch, admitted delay,
  DataSharing start) are always logged regardless.
- The game's own `logs/log-<pid>.txt` now contains the netplay lines, and is worth
  sending too - send every `logs/log-*.txt` if several instances ran. The `.bat`
  captures stderr, which double-clicking the exe throws away, and filters chat
  lines out of that capture; `logs/log-<pid>.txt` never contains chat.
- Rollback is disabled in this release (there is no Preferences control): capture the run on
  the delay-based path, exactly as you would normally play. Rollback itself is exercised only
  by headless tests (`KQ9E_NET_ROLLBACK=1`, `tools/netplay-test.ps1 -Rollback`).
