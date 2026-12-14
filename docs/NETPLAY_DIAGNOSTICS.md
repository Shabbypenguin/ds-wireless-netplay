# Capturing a netplay slowdown

If the game slows down after character select, audio gets choppy, or it stutters when a new area loads,
this is how to capture a log worth attaching to a bug report.

Both players need to do this, on their own PC, in the same session.

## What to do

1. Copy `netplay-log.bat` into the folder that holds `FourSwordsRecomp.exe`.
2. Start the game by **double-clicking the .bat**, not the exe.
   A black window opens and stays open for as long as the game runs.
3. Play exactly as you normally would: relay, rollback on, two players.
4. When the slowdown happens, keep playing a little longer, then close the game
   normally. The black window prints where the log went and closes after you press a key.
5. Send that `netlog-<your-pc-name>.txt` file, and the game's own `log-<pid>.txt`
   beside the exe too (send every `log-*.txt` if several instances ran).

## What it records

The game writes what the online layer is doing to stderr **and** into its own
`log-<pid>.txt` beside the executable: every relay step, hold, rollback decision
and ping measurement, plus admitted delay, relay refusals, transitions and the
desync report. The `.bat` captures stderr into the `netlog-*.txt` text file; the
same netplay lines are also in `log-<pid>.txt`, which is now the simplest file
to send.

It does **not** record personal data, your ROM, your save, or your whole desktop.
**Chat is never written to the game's `log-<pid>.txt`** - it goes to stderr only,
by construction. The `.bat` captures stderr but filters out chat lines
(`net: chat from ...`), so the `netlog-*.txt` it produces should not contain chat.
`log-<pid>.txt` never does.

## Notes

- Netplay diagnostics are **on by default** - `FSR_NET_LOG` needs no setting. They
  are written to stderr and into the game's own `log-<pid>.txt` beside the program
  (one file per running instance, truncated at start). Set `FSR_NET_LOG=0` (also
  `false`, `off` or `no`, case-insensitive) to disable the chatty per-frame lines;
  reportable events (desync, relay refusals, mod mismatch, admitted delay,
  DataSharing start) are always logged regardless.
- The game's own `log-<pid>.txt` now contains the netplay lines, and is worth
  sending too - send every `log-*.txt` if several instances ran. The `.bat`
  captures stderr, which double-clicking the exe throws away, and filters chat
  lines out of that capture; `log-<pid>.txt` never contains chat.
- Rollback must be ON in Preferences for the run to be useful.
