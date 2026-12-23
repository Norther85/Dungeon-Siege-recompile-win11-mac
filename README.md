# Dungeon Siege — static recompilation

Dungeon Siege (Gas Powered Games / Microsoft, 2002; GOG 1.11.1, build 52932)
**statically recompiled to C**, built as a native 32-bit Windows 11 program and
as an arm64 macOS one. Same toolkit and layout as the Desperados and Jagged
Alliance 2 recompilations ([pcrecomp](https://github.com/sp00nznet/pcrecomp),
MIT, kept in `pcrecomp/`).

> No game files are included. The C is generated on your machine from your
> own copy and stays there (gitignored).

Status: plays on Windows 11 and on Apple silicon Macs, and Macs play with
Windows PCs over the local network ([Multiplayer](#multiplayer) says what has
been tried). Findings along the way are in `docs/plan.md`.

## Build on Windows

```powershell
.\build.ps1 -NoInstall
```

or by hand, from `ds-recomp\`:

```powershell
py -3 tools\rebase.py; py -3 tools\catalog.py; py -3 run_lift.py; .\build.cmd
```

## Run on Windows (development)

From `ds-recomp\` (`game` is a junction to `extract\gog`):

```powershell
.\build\DungeonSiege.exe --run --game game -- fullscreen=false nointro=true
```

Arguments after `--` go to the game. Diagnostics: `--watchdog S`,
`--shot S FILE.bmp`, `--click S X Y`, `--mclick S X Y` (real mouse),
`--type S TEXT`, `--native-trace`, `--profile S N`; a trace build
(`BUILD_DIR=build-trace`, `CMAKE_ARGS=-DDS_TRACE=ON`) adds `--calltrace FILE`.
A crash writes `DungeonSiege_crash.log` next to the exe.

## macOS (Apple silicon)

The same recompiled C, built for arm64: pcrecomp's `win32hle` answers the
game's Windows imports on SDL2, Metal, ffmpeg and the Mac's own libc. It needs
the Xcode command line tools (`xcode-select --install`), Python 3.10+ and
[Homebrew](https://brew.sh); without ffmpeg the game has no music, voices or
videos. From this folder, with the GOG game's files in `extract/gog`:

```bash
brew install cmake ninja pkgconf sdl2 sdl2_ttf ffmpeg
python3 -m venv pcrecomp/.venv && pcrecomp/.venv/bin/pip install pefile capstone
cd ds-recomp && ln -s ../extract/gog game
PY=../pcrecomp/.venv/bin/python
$PY tools/rebase.py && $PY tools/catalog.py && $PY run_lift.py && ./build_mac.sh
build-mac/DungeonSiege --game game -- fullscreen=false width=1024 height=768 nointro=true zonematch=true
```

Saves and settings are in `~/Library/Application Support/Dungeon Siege
Recompiled`. For tests, `DS_CTL_PORT=N` opens a remote control on this machine
only (`src/mac/ctl_mac.c`) and `HLE_DPLOG=1` logs the network.

## Multiplayer

The Mac build speaks Microsoft's DirectPlay 8 protocol itself
(`pcrecomp/runtime/win32hle/dpnet`), so Macs and PCs join each other's games.
Start every copy with `zonematch=true` (without it the menu says multiplayer is
disabled) and choose the local network.

| Host | Joining | State |
| --- | --- | --- |
| Mac | Mac | works |
| Mac | Windows, the original GOG game | works in CrossOver; not yet tried on a PC |
| Windows, the original GOG game | Mac | works in CrossOver; not yet tried on a PC |
| either | with this repository's Windows build | not tried; it needs a rebuild with the x87 rounding fix |

To join a game that is already being played, its host must allow players to
join in progress. If a PC's game is not listed, let `DungeonSiege.exe` and
`dpnsvr.exe` through its firewall on private networks.

## Layout

```
build.ps1, build.cmd   one-step build / install / restore (from the JA2 project)
pcrecomp/              recompiler toolkit and native32 runtime
ds-recomp/             this game: tools/, run_lift.py, src/runtime/host.c (Windows), src/mac/
docs/plan.md           findings and status
cd/, extract/          your installer and its unpacked copy (gitignored)
```

## Running against the installed game

```powershell
.\ds-recomp\build\DungeonSiege.exe --run --game "C:\GOG Games\Dungeon Siege" -- fullscreen=false
```

Display (the game draws at its own resolution; the picture is scaled to the
window with the same shaders as the Desperados port):

| Key | Does |
| --- | --- |
| **F11** or **Alt+Enter** | borderless fullscreen and back to a framed, resizable window |
| **F12** | scaling: sharp, smooth, crt, nearest, integer |
| **F9** | color: natural or vivid |

The choices are kept in `DungeonSiege_recomp.ini` beside the program
(`[display]` scale, vivid, fullscreen; `presenter=0` leaves the picture to GOG's
wrapper). On the command line: `--scale crt`, `--look vivid`, `--windowed`,
`--fullscreen`, `--no-presenter`. The host writes GOG's `dxcfg.ini` beside
itself (the wrapper reads it from the program's folder) so the wrapper renders
in a window at the game's resolution.

Debugging: **Ctrl+F11** writes where the game is to the log (useful when it
hangs), **Ctrl+F12** kills it at once.
