# Plan and status

The goal: Dungeon Siege (GOG 1.11.1, build 52932 "AMD RDNA fix") as native C,
built on Windows 11 the way the Desperados and Jagged Alliance 2 projects were
(pcrecomp, copied from the JA2 project), then the Mac (arm64) port.

## The game

`cd/setup_dungeon_siege_1.11.1_amd_rdna_fix_(52932).exe`, unpacked with
innoextract to `extract/gog/` (never run; the patch exe in `cd/` is the 37470 ->
52932 update, already in this installer). `DungeonSiege.exe`: linked
2011-01-13, MSVC 6 (linker 6.0), static CRT, base 0x00400000, no relocations,
a TLS directory (no callbacks), 3,239 exports (FuBi, the Skrit binder, reads
them through DBGHELP). DirectDraw 7 / Direct3D 7 (`DirectDrawCreateEx`), Miles
(mss32), Bink, WSOCK32, ole32. GOG's `ddraw.dll` (a Direct3D 9 wrapper) stays.

## Pipeline (done)

| stage | result |
|---|---|
| rebase | `DungeonSiege.exe` 0x00400000-0x007B4000 |
| catalog | 39,670 functions, 99.8% of the code range |
| scored against Ghidra 12.2 (REA) | 27,652 of Ghidra's 27,657 starts are in the catalog; the 5 others are added as aliases; all 3,230 exported code entries covered |
| lift | 39,678 functions, 197 MB of C in 100 files, **0 lift errors**, 4 unimplemented (`fnstenv`/`fldenv`, the CRT's x87 stubs) |
| build | `build\DungeonSiege.exe`, 195 MB, MSVC x86 /Od |
| dry run | all 381 imports bound (366 native, 15 shimmed) |

## Runs

The recompiled game boots, opens its window (800x600 with `fullscreen=false`),
loads its tanks, and draws the front end (the hero name screen) through
Direct3D 7, with its sword cursor.

Fixed on the way:

1. **`IsDebuggerPresent` shim** (taken from the Desperados host) did not pop
   its return address; the caller's esi came back as garbage (crash in
   `sub_00417B87`). Fixed in `host.c`.
2. **Tank demand paging.** The tank file system reserves memory
   (`sub_0064A7E5`, `PAGE_NOACCESS`) and reads pages in from the game's own
   exception filter `sub_0064AC83` when something touches them. A fault in
   lifted code never reaches a guest `__except`, so the host's vectored
   handler now calls that filter for faults in reserved/no-access memory and
   resumes the faulting instruction (`tank_page_in` in `host.c`).
3. **Static destructors** named only as `push offset fn; call _atexit`
   immediates (0x00535B6D, 0x0071186E) were unresolved at exit; added as
   entries. Exit is now clean.

## Open

- A whole playthrough, on either system.
- Multiplayer with a real Windows PC (tried so far: Mac with Mac, and both
  ways with GOG's game in CrossOver), and with this project's Windows build,
  which has to be made again after the x87 rounding change in pcrecomp.
- In CrossOver the Windows game crashed once in 25 match starts, inside GOG's
  `ddraw.dll` while it changed the picture size. Cause not found.
- `build.ps1` in this form has not been run on Windows yet; the steps it
  shares with the Desperados project's have.
- `SetWindowsHookExA(WH_KEYBOARD_LL, 0x00414402, hMod=0x00400000)` fails (a
  mapped image is no module); it only blocks the Windows key.
- `--native` (original code in the host) crashes on a natively started
  thread's callback (`mach_enter` from `cb_tramp`); the bisect tools need it.
- 446 functions with no terminator in the lift: check when one is reached.

## The Mac port (done)

The same lifted C on pcrecomp's `win32hle` (`ds-recomp/src/mac`): Direct3D 7 on
Metal, Miles Sound System and Bink through ffmpeg, DirectPlay 8 of its own
([directplay.md](directplay.md)). `build-mac.sh` makes the app.

## Multiplayer in the main menu

This release answers its Multiplayer button with "disabled" unless the game
was started with `zonematch=true`. `tools/rebase.py` (`PATCHES`, 0x004BB7CF)
makes the button open the multiplayer screen, in both builds.

## Fix: stuck on the logo splash (2026-12-20)

FuBi's Skrit event thunks (`FuBiEvent::OnUpdate`, `OnStartChore`, ...) call
`0x45160D` (`mov eax, [esp]; ret`) to get their own return address and look
themselves up by it. Lifted calls pushed the dummy `RECOMP_RETADDR`, so no event
handler was found, no animation Skrit ran, the logo fly-out never reported done
(`nema::Aspect::AnimationCallback`) and the front end never left `ws_logo`.
`run_lift.py` `CALL_RETADDR` now lists `0x45160D`; `lift32.py` `call_retaddr`
makes those calls push the real return address. After the fix the game reaches
the main menu and goes on into the single-player screens ("Preparing World").

Diagnostics added to the host: `--probe` (front-end/animation callback probes),
and `[close]`/`[quit]` logging of WM_CLOSE / PostQuitMessage, OutputDebugString echo.

## Fix: freeze at the end of "Preparing World" (2026-12-20)

The tank pager (host.c `tank_page_in`) took the machine lock on top of the level
the faulting lifted code already held, so the game's filter, waiting in
`EnterCriticalSection` (heap / tank lock), kept the machine and the lock's owner
never ran again. It now gives up every level (`mach_release`) before calling the
filter and takes them back after (`mach_reacquire`), on a per-thread pager stack
(4 KB headroom above esp: native_bridge reads above it). Result: new game loads
and the player is in the world.

Host keys while running: Ctrl+F11 dumps where the game is (5 s profile, last
indirect calls), Ctrl+F12 kills the process.

## Display: windowed mode, scaling and color (d3dhook.c)

GOG's ddraw.dll turns D3D7 into D3D9 and reads `dxcfg.ini` from the folder of
the running program (not the game's, not the current one). The host writes it
there with `display=application, presentation=windowed`, so the wrapper renders
at the game's resolution into a window. d3dhook.c then:

- patches ddraw.dll's import of `Direct3DCreate9`, then CreateDevice, device
  Present/Reset and swap chain Present (the wrapper presents through an
  additional swap chain of its own: the picture is that swap chain's back
  buffer, not the device's implicit one);
- copies the picture to a texture and draws it with an HLSL port of the
  Desperados shader (sharp, smooth, crt, nearest, integer; vivid) into its own
  swap chain of the window's size;
- subclasses the window (F11/Alt+Enter fullscreen, F12 scaling, F9 color; mouse
  messages mapped back to the picture). The wrapper patches the program's own
  imports of SetWindowLongA, SetWindowPos and the like to hold the window at its
  size, so the presenter calls user32's exports directly;
- shims the game's GetCursorPos, SetCursorPos, ScreenToClient, ClientToScreen,
  GetClientRect, GetWindowRect, MapWindowPoints, SetWindowPos, MoveWindow and
  Get/SetWindowLongA, so it sees a window of its picture's size at screen 0,0
  wherever the real window is. The game keeps its window's screen rectangle
  and refreshes it only on WM_MOVE/WM_SIZE (which it no longer gets), and reads
  the mouse against it: with the real origin the mouse died in a window and
  after F11 switches.
- logs focus changes (`[focus]`) and, every 3 s when anything changed, what the
  mouse is doing (`[mouse]`), for when input stops after another window (the
  firewall's prompt, say) took focus.

Testing hooks: `DSP_SHOT=secs,file.bmp` writes the presented frame and the
game's picture; `DSP_FOREGROUND=1` makes the game believe it is in front (it
draws black when it is not, which matters for runs in the background).

## Fix: the process lingering after quitting ("DUPE" on the next start)

After the game's Exit, ExitProcess's DLL teardown could deadlock between the
DirectSound, DirectPlay and display-driver worker threads: the process stayed
alive without a window, and the next start ended at once with exit code
0x44555045 ("DUPE": the game's single-instance check). The ExitProcess shim
and the host's end now flush the log and call TerminateProcess: the game's own
exit work (its ini, its CRT's atexit) is done by then. Confirmed: nothing is
left running after Exit.
