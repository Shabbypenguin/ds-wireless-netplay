# Capturing a netplay slowdown

Symptoms we are chasing: after character select the game slows down, audio gets
choppy, it recovers after 15-30 seconds, and it stutters again when a new area loads.

Both players need to do this, on their own PC, in the same session.

## What to do

1. Copy `netplay-log.bat` into the folder that holds `FourSwordsRecomp.exe`.
2. Start the game by **double-clicking the .bat**, not the exe.
   A black window opens and stays open for as long as the game runs.
3. Play exactly as you normally would: relay, rollback on, two players.
4. When the slowdown happens, keep playing a little longer, then close the game
   normally. The black window prints where the log went and closes after you press a key.
5. Send that `netlog-<your-pc-name>.txt` file.

## What it records

The game writes what the online layer is doing to stderr: every relay step, hold,
rollback decision and ping measurement. The `.bat` captures that into the text file.

It does **not** record personal data, chat contents, your ROM, your save, or your
whole desktop. It is network timing and game-session events only. If you open it and
see something you would rather not share, delete those lines - the timings are what
matter.

## Notes

- `FSR_NET_LOG` writes to stderr, which is why the `.bat` is needed: double-clicking
  the exe throws that output away.
- The game's own `log.txt` is separate and is worth sending too, if it exists.
- Rollback must be ON in Preferences for the run to be useful.
