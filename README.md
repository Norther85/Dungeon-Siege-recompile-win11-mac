# Dungeon Siege — static recompilation

Dungeon Siege (Gas Powered Games, 2002; the GOG release 1.11.1) **statically
recompiled to C**, so that it runs as native code: a Windows 11 program, and
an Apple silicon app on a Mac, without an emulator or Wine. One script per
system gets the tools, finds your copy of the game and builds it.

**A Mac can play together with the original Windows game** on a local network:
the Mac version speaks the game's own network protocol, Microsoft's DirectPlay
8. See [Multiplayer](#multiplayer) and [how that works](docs/directplay.md).

> **No game files are included.** You need your own copy from GOG. The C is
> made on your machine from that copy and stays there: it is gitignored, like
> the game itself.

## Screenshots

<p align="center">
  <img src="screenshots/main-menu.jpg" width="49%" alt="The main menu, on the Mac">
  <img src="screenshots/stonebridge.jpg" width="49%" alt="The start of the game at Stonebridge, on the Mac">
</p>
<p align="center">
  <img src="screenshots/match-on-mac.jpg" width="49%" alt="A multiplayer match, seen from the Mac that hosts it">
  <img src="screenshots/match-on-windows.jpg" width="49%" alt="The same match, seen from the Windows game that joined it">
</p>

Top: the Mac app. Bottom: one match at the same moment, on the Mac that hosts
it (left) and in the original Windows game that joined it (right).

## Play it on a Mac

You need a Mac with Apple silicon, 4 GB of free space, and the game's offline
installer for Windows from your GOG library: both files,
`setup_dungeon_siege_….exe` and its `-1.bin`. They can stay in Downloads.

1. Download this project (the green **Code** button, **Download ZIP**) and
   unpack it.
2. Open **Terminal**, type `bash` and a space, drag `build-mac.sh` from the
   project's folder into the window, and press Return.
3. When it is done, Finder shows **Dungeon Siege.app**. Double-click it to
   play.

The script gets the build tools itself. If [Homebrew](https://brew.sh) is
missing it asks first, and Homebrew's own installer then asks for your Mac's
password. The build takes about five minutes on an M4, plus the downloads the
first time.

| Option | |
|---|---|
| `--check` | only say what is there and what is missing |
| `--game DIR` | use an installed copy: the folder with `DungeonSiege.exe` |
| `--install` | also copy the app into Applications |
| `--link` | a small app that uses the game's folder where it is |
| `--run` | start the game when it is built |
| `--force` | redo every step; otherwise finished ones are skipped |

`bash build-mac.sh --help` lists the rest. The app is for the Mac that built
it: it is not signed for others, and it uses Homebrew's libraries.

### Run it on the Mac

The app has the game inside it and stays in the project's folder. It is **not**
copied into Applications by itself.

These commands are for Terminal, in the project's folder: type `cd` and a
space, drag the folder into the window, and press Return. To start the app
where it is:

```bash
open "ds-recomp/build-mac/Dungeon Siege.app"
```

To have it in Applications, drag it there, or let the script copy it and start
it from there:

```bash
bash build-mac.sh --install --run
```

After that it starts like any other app, or with:

```bash
open "/Applications/Dungeon Siege.app"
```

The game's own options go behind `--args`. This one skips the intro videos:

```bash
open "/Applications/Dungeon Siege.app" --args nointro=true
```

## Play it on Windows

You need Windows 10 or 11 (64-bit), 4 GB of free space, and the game installed
from GOG.

1. Download this project (the green **Code** button, **Download ZIP**) and
   unpack it.
2. Double-click `build.cmd`. (Windows may ask first whether to run a downloaded
   file.) It lists what is missing and asks before it gets it: Python, and
   Microsoft's C++ build tools (several GB).
3. When it is done, start the game as always, from GOG Galaxy or its shortcut.

If the game is in `Program Files`, right-click `build.cmd` and choose **Run as
administrator**.

| Option | |
|---|---|
| `-CheckOnly` | only say what is there and what is missing |
| `-InstallMissing` | get what is missing without asking |
| `-GameDir DIR` | the folder with `DungeonSiege.exe`, if it is not found |
| `-NoInstall` | build only, and leave the game's folder alone; it prints how to start it |
| `-Restore` | put the original program back |
| `-Force` | redo every step; otherwise finished ones are skipped |

### Run it on Windows

Nothing has to be copied: the script has put the new program into the game's
folder, in the place of `DungeonSiege.exe`. GOG Galaxy and the shortcut start
it as before. In PowerShell, use the folder where your game is:

```powershell
cd "C:\GOG Games\Dungeon Siege"
.\DungeonSiege.exe
```

The game's own options go behind the name: `.\DungeonSiege.exe fullscreen=false`
plays in a window.

The original program stays beside it as `DungeonSiege.original.exe`. To put it
back, open the project's folder in Explorer, type `powershell` in the address
bar, press Enter, and run:

```powershell
.\build.cmd -Restore
```

Without an installed game the script unpacks GOG's offline installer from
Downloads. The game is then in the project's folder, in `extract\gog`.

## Multiplayer

All computers must be on the same network.

1. One player chooses **Multiplayer**, **Network**, **Host Game**.
2. The others choose **Multiplayer**, **Network**, the game in the list, and
   **Join**.
3. Everyone picks a hero, the guests tick **I'm Ready to Begin**, and the host
   presses **Start Game**.

| Host | Joining | State |
|---|---|---|
| Mac | Mac | works |
| Mac | Windows, GOG's original game | works in CrossOver; still to be tried on a real PC |
| Windows, GOG's original game | Mac | works in CrossOver; still to be tried on a real PC |
| any | Windows, built from this project | not tried yet |

- **The network question.** macOS asks once whether the game may use the local
  network, and Windows' firewall asks about private networks. Allow both.
- **Nothing has to be built on Windows** to play with a Mac: GOG's original
  game can do it. But its Multiplayer button says "disabled" unless it is
  started like this, or with `zonematch=true` at the end of its shortcut's
  target:

  ```powershell
  cd "C:\GOG Games\Dungeon Siege"
  .\DungeonSiege.exe zonematch=true
  ```

  The builds from this project do not need that. The ZoneMatch button itself
  stays disabled: Microsoft closed that service long ago.
- **The game is not in the list.** Choose **Internet** instead of Network and
  type the host's address.
- **Joining a match that is already running** works if its host allows it in
  the game settings.

## Keys, settings and saves

| | Mac | Windows |
|---|---|---|
| full screen and back | F11 or Option+Return | F11 or Alt+Enter |
| scaling: sharp, smooth, CRT, nearest, integer | F12 | F12 |
| color: natural or vivid | | F9 |
| let go of the mouse | Ctrl+Cmd | |

On a Mac keyboard the F keys may need fn.

Saves and settings:

- Mac:
  `~/Library/Application Support/Dungeon Siege Recompiled/Documents/Dungeon Siege`
- Windows: `Documents\Dungeon Siege`, the same as the original game. The
  picture settings are in `DungeonSiege_recomp.ini` beside the program.

The Mac app starts in a window at 1024x768. For another size, write two lines
at the very top of `DungeonSiege.ini` in that folder, for example
`width = 1600` and `height = 1200`.

## If something goes wrong

- **The script stops.** It says what is missing and how to get it. Run it
  again afterwards: finished steps are skipped. Logs are in
  `ds-recomp/work/logs`.
- **The Mac app stops starting** after Homebrew has updated its libraries: run
  `build-mac.sh` again and use the new app.
- **Windows says it needs DirectPlay** (multiplayer): let it, or switch it on
  in *Turn Windows features on or off*, *Legacy Components*.
- **"Missing resources" when joining**: that Windows copy was built from an
  older version of this project. Build it again.
- **The Windows game crashes**: `DungeonSiege_crash.log` beside the program
  names the place.

## State

| | |
|---|---|
| Recompiled to C | 39,678 functions, 0 errors |
| Windows 11 | playable: videos, menus, new game, save and load |
| Mac | playable: videos, music, menus, fights, save and load |
| Not checked yet | a whole playthrough; a match with a real Windows PC |

## How it works

1. `rebase` copies `DungeonSiege.exe` and checks that it is the known version.
2. `catalog` finds every function in it.
3. `lift` turns each of them into C.
4. The C is compiled for your machine and runs on the game's own data.

On Windows that C uses Windows itself. On the Mac, pcrecomp's `win32hle`
answers the 381 Windows functions the game calls: Direct3D 7 becomes Metal,
sound and videos go through ffmpeg, and DirectPlay 8 is
[its own implementation](docs/directplay.md). The findings along the way are
in [docs/plan.md](docs/plan.md).

For development, in `ds-recomp`:

```powershell
.\build\DungeonSiege.exe --run --game "C:\GOG Games\Dungeon Siege" -- fullscreen=false nointro=true
```

```bash
build-mac/DungeonSiege --game ../extract/gog -- nointro=true
```

What follows `--` goes to the game. The Windows program also takes `--scale
crt`, `--look vivid`, `--watchdog S`, `--shot S FILE.bmp` and `--click S X Y`,
and in the game Ctrl+F11 logs where it is and Ctrl+F12 ends it at once. On the
Mac, `HLE_DPLOG=1` logs the network and `DS_CTL_PORT=N` opens a remote control
for tests, on that Mac only.

## Layout

```
build-mac.sh           the one-step build on a Mac
build.cmd, build.ps1   the one-step build on Windows, and the way back
ds-recomp/             this game: tools, the Windows host, the Mac host (src/mac)
pcrecomp/              the recompiler, its Windows runtime and win32hle
docs/                  how the network works, and the findings
cd/, extract/          an installer and its unpacked copy (gitignored)
```

## Credits and licence

- The recompiler: [pcrecomp](https://github.com/sp00nznet/pcrecomp) by
  sp00nz, MIT (`pcrecomp/NOTICE`, `pcrecomp/LICENSES/`). This project is MIT
  too.
- The DirectPlay protocol library: DPNet, from the
  [Freelancer decompilation](https://github.com/Cellcote/Freelancer-Decomp),
  public domain.
- Dungeon Siege is a trademark of Square Enix and was made by Gas Powered
  Games. This project contains none of its code or data.
