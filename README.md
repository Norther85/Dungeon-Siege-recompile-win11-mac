# Dungeon Siege — static recompilation

Dungeon Siege (Gas Powered Games / Microsoft, 2002; GOG 1.11.1, build 52932)
**statically recompiled to C**, built as a native 32-bit Windows 11 program,
with a Mac port planned. Same toolkit and layout as the Desperados and Jagged
Alliance 2 recompilations ([pcrecomp](https://github.com/sp00nznet/pcrecomp),
MIT, kept in `pcrecomp/`).

> No game files are included. The C is generated on your machine from your
> own copy and stays there (gitignored).

Status: boots and draws the front end through the lifted code; input on the
front end is being worked on. Details in `docs/plan.md`.

## Build

```powershell
.\build.ps1 -NoInstall
```

or by hand, from `ds-recomp\`:

```powershell
py -3 tools\rebase.py; py -3 tools\catalog.py; py -3 run_lift.py; .\build.cmd
```

## Run (development)

From `ds-recomp\` (`game` is a junction to `extract\gog`):

```powershell
.\build\DungeonSiege.exe --run --game game -- fullscreen=false nointro=true
```

Arguments after `--` go to the game. Diagnostics: `--watchdog S`,
`--shot S FILE.bmp`, `--click S X Y`, `--mclick S X Y` (real mouse),
`--type S TEXT`, `--native-trace`, `--profile S N`; a trace build
(`BUILD_DIR=build-trace`, `CMAKE_ARGS=-DDS_TRACE=ON`) adds `--calltrace FILE`.
A crash writes `DungeonSiege_crash.log` next to the exe.

## Layout

```
build.ps1, build.cmd   one-step build / install / restore (from the JA2 project)
pcrecomp/              recompiler toolkit and native32 runtime
ds-recomp/             this game: tools/, run_lift.py, src/runtime/host.c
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
