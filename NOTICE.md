# Notices

This kit is released under the GNU General Public License, version 3 or later (see `LICENSE`). It contains no
game code, no game data and no console keys.

## Where the code comes from

| Part | Origin |
|---|---|
| Host engine files under `host/` (base versions) | [FFCCEOT-Recomp](https://github.com/JonathanDC64/FFCCEOT-Recomp) by JonathanDC64, commit 934c743 (GPL-3.0) |
| Netplay design and first implementation (Dec 4-6, 2026) | Four Swords Recomp, written in Claude sessions |
| Changes Dec 6-8, 2026 | Antigravity and the first OpenCode sessions (no separate history; one commit) |
| Changes from Dec 9, 2026 | FSAE-Recomp, written by the OpenCode agents under the repository owner's name |

Each commit's `Origin:` line names the exact source commit.

## The game

*The Legend of Zelda: Four Swords Anniversary Edition* is (c) Nintendo. The examples under `examples/kq9e/`
hold only addresses and memory ranges, no game code or data. This project is not affiliated with, sponsored or
endorsed by Nintendo.

## Third-party components the host build uses

melonDS (GPL-3.0) for the DS hardware model, SDL3 (zlib) and Dear ImGui (MIT) for the window and the Online
window. None of them are included here.
