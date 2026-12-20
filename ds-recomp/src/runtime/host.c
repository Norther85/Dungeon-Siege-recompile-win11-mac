/*
 * Dungeon Siege - static recompilation host.
 * Derived from the Desperados and Jagged Alliance 2 hosts (which come from the
 * Commandos: Beyond the Call of Duty one).
 *
 * A 32-bit host on pcrecomp's runtime/native32 (the native bridge, callbacks
 * and machine lock; see its header). One guest module, lifted:
 * DungeonSiege.exe (Gas Powered Games / Microsoft, v1.11.1, GOG build 52932,
 * linked 2011-01-13, MSVC 6 with a static CRT), at its linked base 0x00400000.
 * Its DLLs are all native: mss32.dll and binkw32.dll from the game folder,
 * DirectDraw 7 / Direct3D 7 (GOG's ddraw.dll in the game folder, or the
 * system's), and Windows' own. The game draws itself through Direct3D 7, so
 * there is no presenter: its window is its own.
 *
 * What is particular to Dungeon Siege:
 *   - FuBi, the engine's function binder, reads the exe's own export table
 *     (3,239 exports) through DBGHELP to bind Skrit script calls to C++
 *     functions. The image is mapped at its own base, so the table it reads
 *     is the original's, and every exported function is a lifted entry.
 *   - It reads and writes its settings in DungeonSiege.ini beside the exe and
 *     its saves in Documents\Dungeon Siege.
 *
 * Two ways to run:
 *   - installed (build.ps1): this program IS the game's DungeonSiege.exe. It
 *     finds DungeonSiege.recomp.img (the rebased image) beside itself, takes
 *     its own folder as the game's and passes every argument it does not know
 *     to the game (fullscreen=false, width=1280, ...). The original exe is
 *     kept as DungeonSiege.original.exe.
 *   - development: build\DungeonSiege.exe --run [--game game] [--rebased work\rebased]
 *
 * Linked at /BASE:0x60000000 (CMakeLists.txt) so 0x00400000 is free.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dbghelp.h>
#include <mmsystem.h>
#pragma comment(lib, "winmm.lib")

#include "native32.h"
#include "recomp_trace.h"
#include "d3dhook.h"

/* ---- the guest module: same base as tools/rebase.py ---------------------- */
#define EXE_NAME "DungeonSiege.exe"
#define EXE_BASE 0x00400000u
#define IMAGE_NAME "DungeonSiege.recomp.img"   /* the installed image, beside the host */

static char g_game_dir[MAX_PATH];
static char g_host_dir[MAX_PATH];
static char g_image[MAX_PATH];
static char g_guest_cmdline[4096];
static DWORD g_watchdog_s;
static int g_installed;
/* Bisecting a lift bug (pcrecomp docs/HYBRID.md): --native runs the original
 * exe's own machine code, --lift-range LO HI runs the lifted body of every
 * function in [LO, HI) inside it (more than one range allowed). If the bug is
 * gone with --native, halving the ranges finds the function. */
static int g_native;
static uint32_t g_lift_lo[16], g_lift_hi[16];
static int g_lift_n;

#define ARG(n) MEM32(g_esp + 4 + 4 * (n))

static IMAGE_NT_HEADERS32* nt_of(uint32_t base) {
    uint8_t* b = (uint8_t*)(uintptr_t)base;
    return (IMAGE_NT_HEADERS32*)(b + ((IMAGE_DOS_HEADER*)b)->e_lfanew);
}

static int is_exe_name(const char* path) {
    const char* p = path;
    for (const char* s = path; *s; s++)
        if (*s == '\\' || *s == '/' || *s == ':') p = s + 1;
    return !_stricmp(p, EXE_NAME);
}

static int file_exists(const char* p) {
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* ---- the loader's shims (stdcall, arguments from g_esp) ----------------- */

static void shim_GetModuleHandleA(void) {
    const char* name = (const char*)(uintptr_t)ARG(0);
    g_eax = (!name || is_exe_name(name)) ? EXE_BASE : (uint32_t)(uintptr_t)GetModuleHandleA(name);
    g_esp += 4 + 1 * 4;
}

static void shim_GetModuleFileNameA(void) {
    char* out = (char*)(uintptr_t)ARG(1);
    uint32_t size = ARG(2);
    if (!ARG(0) || ARG(0) == EXE_BASE) {
        char path[MAX_PATH];
        _snprintf(path, sizeof path - 1, "%s\\%s", g_game_dir, EXE_NAME);
        path[MAX_PATH - 1] = 0;
        uint32_t len = (uint32_t)strlen(path);
        if (size) {
            uint32_t k = len < size ? len : size - 1;
            memcpy(out, path, k);
            out[k] = 0;
            len = k;
        }
        g_eax = len;
    } else {
        g_eax = GetModuleFileNameA((HMODULE)(uintptr_t)ARG(0), out, size);
    }
    g_esp += 4 + 3 * 4;
}

/* A message box is logged as well as shown: the game's errors (a missing CD,
 * a failed video mode) are what a test run needs to see. */
static void shim_MessageBoxA(void) {
    fprintf(stderr, "[messagebox] %s: %s\n", (char*)(uintptr_t)ARG(2), (char*)(uintptr_t)ARG(1));
    g_eax = MessageBoxA((HWND)(uintptr_t)ARG(0), (char*)(uintptr_t)ARG(1), (char*)(uintptr_t)ARG(2), ARG(3));
    g_esp += 4 + 4 * 4;
}

/* Where the game decides to quit: logged with the trace ring (DS_TRACE). */
static void shim_PostQuitMessage(void) {
    fprintf(stderr, "[quit] PostQuitMessage(%d) in sub_%08X\n", (int)ARG(0), g_cur_func);
    recomp_dump_trace("PostQuitMessage");
    native32_dump_icalls(16);
    PostQuitMessage((int)ARG(0));
    g_esp += 4 + 1 * 4;
}
static void shim_DestroyWindow(void) {
    fprintf(stderr, "[quit] DestroyWindow(%08X) in sub_%08X\n", ARG(0), g_cur_func);
    recomp_dump_trace("DestroyWindow");
    g_eax = DestroyWindow((HWND)(uintptr_t)ARG(0));
    g_esp += 4 + 1 * 4;
}

/* The game's own debug channel: echoed to stderr. */
static void shim_OutputDebugStringA(void) {
    const char* m = (const char*)ADDR(ARG(0));
    if (ARG(0)) fprintf(stderr, "[dbg] %s%s", m, (*m && m[strlen(m) - 1] == '\n') ? "" : "\n");
    g_esp += 4 + 1 * 4;
}

/* Who asks the window to close (WM_CLOSE / SC_CLOSE / WM_QUIT). */
static void log_close(const char* api, uint32_t msg, uint32_t wp) {
    if (msg == WM_CLOSE || msg == WM_QUIT || msg == WM_DESTROY || (msg == WM_SYSCOMMAND && (wp & 0xFFF0) == SC_CLOSE)) {
        fprintf(stderr, "[close] %s msg %04X wp %08X in sub_%08X\n", api, msg, wp, g_cur_func);
        recomp_dump_trace(api);
        native32_dump_icalls(16);
        fflush(stderr);
    }
}
static void shim_PostMessageA(void) {
    log_close("PostMessageA", ARG(1), ARG(2));
    g_eax = PostMessageA((HWND)(uintptr_t)ARG(0), ARG(1), ARG(2), ARG(3));
    g_esp += 4 + 4 * 4;
}
static void shim_SendMessageA(void) {
    log_close("SendMessageA", ARG(1), ARG(2));
    g_eax = (uint32_t)SendMessageA((HWND)(uintptr_t)ARG(0), ARG(1), ARG(2), ARG(3));
    g_esp += 4 + 4 * 4;
}
static void shim_DefWindowProcA(void) {
    log_close("DefWindowProcA", ARG(1), ARG(2));
    g_eax = (uint32_t)DefWindowProcA((HWND)(uintptr_t)ARG(0), ARG(1), ARG(2), ARG(3));
    g_esp += 4 + 4 * 4;
}

/* The game's own exit: logged with where it came from, then the real call. */
static void shim_ExitProcess(void) {
    fprintf(stderr, "[exit] ExitProcess(%u) in sub_%08X, last native call %s\n", ARG(0), g_cur_func, g_cur_import);
    recomp_dump_trace("exit");   /* the trace build's last function entries (DS_TRACE) */
    native32_dump_icalls(24);
    fflush(stderr);
    fflush(stdout);
    /* Not ExitProcess: the game's own exit work (its ini, its CRT's atexit) is
     * done by now, and detaching DirectSound, DirectPlay and the display
     * driver from their worker threads can deadlock under the loader lock:
     * the process then lingers without a window, and the next start quits
     * with "DUPE" (0x44555045: another instance is running). */
    TerminateProcess(GetCurrentProcess(), ARG(0));
}

/* IsDebuggerPresent: the guest CRT's __report_gsfailure and the game take
 * other paths under a debugger; the recompiled game is never "debugged". */
static void shim_IsDebuggerPresent(void) { g_eax = 0; g_esp += 4; }   /* stdcall, no arguments: pops its return address */

static native32_shim_t g_shims[] = {
    { "ExitProcess", shim_ExitProcess },
    { "GetModuleFileNameA", shim_GetModuleFileNameA },
    { "GetModuleHandleA", shim_GetModuleHandleA },
    { "MessageBoxA", shim_MessageBoxA },
    { "PostQuitMessage", shim_PostQuitMessage },
    { "OutputDebugStringA", shim_OutputDebugStringA },
    { "PostMessageA", shim_PostMessageA },
    { "SendMessageA", shim_SendMessageA },
    { "DefWindowProcA", shim_DefWindowProcA },
    { "DestroyWindow", shim_DestroyWindow },
    { "IsDebuggerPresent", shim_IsDebuggerPresent },
};

/* ---- diagnostics ---------------------------------------------------------- */

void recomp_not_lifted(uint32_t va) {
    fprintf(stderr, "\n[not-lifted] sub_%08X  (called from 0x%08X)\n", va, g_cur_func);
    recomp_dump_trace("not-lifted");
    native32_dump_icalls(8);
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 2);
}

static const char* module_of(uint32_t va) {
    if (va >= EXE_BASE && native32_in_guest(EXE_BASE) && va < EXE_BASE + nt_of(EXE_BASE)->OptionalHeader.SizeOfImage)
        return EXE_NAME;
    return "";
}

static char g_crash_buf[8192];
static int g_crash_len;
static void crash_emit(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(g_crash_buf + g_crash_len, sizeof g_crash_buf - 1 - g_crash_len, fmt, ap);
    va_end(ap);
    if (n > 0) g_crash_len += n;
}

/* The report and the end of the process: a fault in lifted code (the host
 * image), an execute fault anywhere, or whatever no handler took. */
static LONG crash_report(EXCEPTION_POINTERS* ep) {
    static volatile LONG once;
    EXCEPTION_RECORD* r = ep->ExceptionRecord;
    if (InterlockedExchange(&once, 1)) {
        char buf[160];
        int n = _snprintf(buf, sizeof buf, "\n[crash] SECOND fault 0x%08lX at %p while reporting; terminating\n",
                          r->ExceptionCode, r->ExceptionAddress);
        DWORD w;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, n > 0 ? (DWORD)n : 0, &w, NULL);
        TerminateProcess(GetCurrentProcess(), 3);
    }
    crash_emit("\n=== fault 0x%08lX at 0x%p, thread %lu, t=%lu ===\n", r->ExceptionCode, r->ExceptionAddress,
               GetCurrentThreadId(), GetTickCount());
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
        ULONG_PTR op = r->ExceptionInformation[0];
        uint32_t at = (uint32_t)r->ExceptionInformation[1];
        crash_emit("  %s of 0x%08X %s\n", op == 0 ? "read" : op == 1 ? "write" : "execute", at, module_of(at));
    }
    crash_emit("  in lifted sub_%08X (%s), last native call %s\n", g_cur_func, module_of(g_cur_func),
               g_cur_import);
    if (r->ExceptionCode == EXCEPTION_STACK_OVERFLOW) {
        crash_emit("  stack overflow: esp 0x%p\n", (void*)(uintptr_t)ep->ContextRecord->Esp);
    } else {
        HANDLE proc = GetCurrentProcess(), thr = GetCurrentThread();
        STACKFRAME64 sf;
        CONTEXT ctx = *ep->ContextRecord;
        memset(&sf, 0, sizeof sf);
        sf.AddrPC.Offset = ctx.Eip; sf.AddrPC.Mode = AddrModeFlat;
        sf.AddrFrame.Offset = ctx.Ebp; sf.AddrFrame.Mode = AddrModeFlat;
        sf.AddrStack.Offset = ctx.Esp; sf.AddrStack.Mode = AddrModeFlat;
        SymSetOptions(SymGetOptions() | SYMOPT_LOAD_LINES);
        SymInitialize(proc, NULL, TRUE);
        __try {
            char sym[256] = "";
            DWORD64 disp = 0;
            SYMBOL_INFO* si = (SYMBOL_INFO*)sym;
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = sizeof(sym) - sizeof(SYMBOL_INFO);
            if (SymFromAddr(proc, (DWORD64)(uintptr_t)r->ExceptionAddress, &disp, si))
                crash_emit("  faulting instruction in %s+0x%X\n", si->Name, (unsigned)disp);
            IMAGEHLP_LINE64 ln;
            DWORD ld = 0;
            memset(&ln, 0, sizeof ln);
            ln.SizeOfStruct = sizeof ln;
            if (SymGetLineFromAddr64(proc, (DWORD64)(uintptr_t)r->ExceptionAddress, &ld, &ln))
                crash_emit("  at %s:%lu\n", ln.FileName, ln.LineNumber);
            crash_emit("  native stack:\n");
            for (int i = 0; i < 16; i++) {
                if (!StackWalk64(IMAGE_FILE_MACHINE_I386, proc, thr, &sf, &ctx, NULL,
                                 SymFunctionTableAccess64, SymGetModuleBase64, NULL) || !sf.AddrPC.Offset)
                    break;
                char sname[160] = "";
                DWORD64 sd = 0;
                SYMBOL_INFO* si2 = (SYMBOL_INFO*)sname;
                si2->SizeOfStruct = sizeof(SYMBOL_INFO);
                si2->MaxNameLen = sizeof(sname) - sizeof(SYMBOL_INFO);
                if (SymFromAddr(proc, sf.AddrPC.Offset, &sd, si2))
                    crash_emit("    %p  %s+0x%X\n", (void*)(uintptr_t)sf.AddrPC.Offset, si2->Name, (unsigned)sd);
                else
                    crash_emit("    %p\n", (void*)(uintptr_t)sf.AddrPC.Offset);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            crash_emit("  (native stack walk faulted; the rest of the report stands)\n");
        }
    }
    crash_emit("  eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X\n",
               g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi);
    crash_emit("last indirect calls (newest first):\n");
    for (int i = 1; i <= 12 && i <= (int)g_icall_trace_idx; i++) {
        uint32_t k = (g_icall_trace_idx - i) & (ICALL_TRACE_SIZE - 1);
        const char* nm = native32_name(g_icall_trace[k]);
        if (!nm) nm = native32_shim_name_by_va(g_icall_trace[k]);
        crash_emit("  0x%08X  from 0x%08X  %s%s\n", g_icall_trace[k], g_icall_from[k], nm ? nm : "",
                   nm ? "" : module_of(g_icall_trace[k]));
    }
    fputs(g_crash_buf, stderr);
    fflush(stderr);
    char path[MAX_PATH];
    _snprintf(path, sizeof path - 1, "%s\\DungeonSiege_crash.log", g_host_dir);
    path[sizeof path - 1] = 0;
    HANDLE f = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(f, g_crash_buf, (DWORD)g_crash_len, &w, NULL);
        CloseHandle(f);
    }
    recomp_trace_flush();
    if (g_installed) {
        char msg[MAX_PATH + 200];
        _snprintf(msg, sizeof msg - 1,
                  "The recompiled game stopped with a fault.\n\nThe report is in\n%s\n\n"
                  "To go back to the original game, run build.ps1 -Restore.", path);
        msg[sizeof msg - 1] = 0;
        MessageBoxA(NULL, msg, "Dungeon Siege (recompiled)", MB_OK | MB_ICONERROR);
    }
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---- the tank pager --------------------------------------------------------
 * The tank file system (the .dsres/.dsmap archives) maps each file it opens
 * into memory it only reserves (VirtualAlloc MEM_RESERVE, PAGE_NOACCESS, in
 * sub_0064A7E5) and reads a page in when something touches it: the touch
 * faults, and the game's exception filter sub_0064AC83 finds the view the
 * address is in (the list at 0x007A6668), commits and reads that page
 * (sub_0064AC5A) and answers EXCEPTION_CONTINUE_EXECUTION. The game calls that
 * filter from its own top-level __except (its filter list at 0x0079D698); a
 * fault in lifted code is a fault in the host, which no guest __except sees.
 * So the host's handler asks the game's filter first, for an access violation
 * in reserved or no-access memory, and resumes the faulting instruction when
 * the page was read. It runs on a stack of its own (the guest's esp is a
 * register local of the faulting function, ahead of g_esp), with the
 * register file put back after. */
#define TANK_PAGE_FILTER 0x0064AC83u
#define PAGER_STACK (256 * 1024)
static volatile LONG g_pager_faults;
/* Per thread: two threads can page at once while the filter waits on a lock. */
static __declspec(thread) uint8_t* t_pager_stack;
static __declspec(thread) int t_pager_depth;

static LONG tank_page_in(EXCEPTION_POINTERS* ep) {
    EXCEPTION_RECORD* r = ep->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] == 8)
        return EXCEPTION_CONTINUE_SEARCH;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((void*)r->ExceptionInformation[1], &mi, sizeof mi) || mi.Type != MEM_PRIVATE ||
        !(mi.State == MEM_RESERVE || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))))
        return EXCEPTION_CONTINUE_SEARCH;
    if (!t_pager_stack &&
        !(t_pager_stack = (uint8_t*)VirtualAlloc(NULL, PAGER_STACK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)))
        return EXCEPTION_CONTINUE_SEARCH;
    mach_enter();
    uint32_t save[8] = { g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi };
    uint32_t cur = g_cur_func;
    const char* imp = g_cur_import;
    /* nested faults (a page read that itself pages) each get a lower part */
    g_esp = (uint32_t)(uintptr_t)(t_pager_stack + PAGER_STACK - 4096 - t_pager_depth * 0x8000) & ~15u;
    t_pager_depth++;
    /* The filter runs as a guest call from the top: every level this thread
     * holds is given up first. A fault in lifted code arrives with the machine
     * held once more than a call into the guest takes, and the filter's
     * EnterCriticalSection (the heap's lock, the tank's) then waited with the
     * machine still held, so the lock's owner never ran again: world loading
     * froze at "Preparing World". */
    int held = mach_release();
    uint32_t arg = (uint32_t)(uintptr_t)ep;
    native32_call_guest(TANK_PAGE_FILTER, 1, &arg);
    mach_enter();
    LONG res = (LONG)g_eax;
    mach_leave();
    mach_reacquire(held);
    t_pager_depth--;
    g_eax = save[0], g_ecx = save[1], g_edx = save[2], g_ebx = save[3];
    g_esp = save[4], g_ebp = save[5], g_esi = save[6], g_edi = save[7];
    g_cur_func = cur;
    g_cur_import = imp;
    mach_leave();
    if (res == EXCEPTION_CONTINUE_EXECUTION) {
        InterlockedIncrement(&g_pager_faults);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG CALLBACK crash(EXCEPTION_POINTERS* ep) {
    EXCEPTION_RECORD* r = ep->ExceptionRecord;
    if ((r->ExceptionCode & 0xF0000000u) != 0xC0000000u) return EXCEPTION_CONTINUE_SEARCH;
    if (tank_page_in(ep) == EXCEPTION_CONTINUE_EXECUTION) return EXCEPTION_CONTINUE_EXECUTION;
    /* A fault inside a native DLL that is not an execute fault is first-chance:
     * leave it to the DLL's own __try (the GL driver probes memory); one nobody
     * handles reaches crash_unhandled. */
    if (!(r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 &&
          r->ExceptionInformation[0] == 8)) {
        HMODULE fm = NULL;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)r->ExceptionAddress, &fm) && fm && fm != GetModuleHandleA(NULL))
            return EXCEPTION_CONTINUE_SEARCH;
    }
    return crash_report(ep);
}

static LONG WINAPI crash_unhandled(EXCEPTION_POINTERS* ep) { return crash_report(ep); }

/* The game's window: the visible top-level one of this process. */
static BOOL CALLBACK find_game_window(HWND w, LPARAM out) {
    DWORD pid;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(w) && !GetParent(w)) { *(HWND*)out = w; return FALSE; }
    return TRUE;
}
static HWND game_window(void) {
    HWND w = NULL;
    EnumWindows(find_game_window, (LPARAM)&w);
    return w;
}

/* ---- --shot S FILE: the game's window as a .bmp ---------------------------
 * The game draws with OpenGL, so the picture is copied from the screen where
 * the window is (it has to be visible, not covered). */
static DWORD g_shot_s[8];
static char g_shot_file[8][MAX_PATH];
static int g_shots;

static void shot(const char* file) {
    HWND w = game_window();
    if (!w) { printf("[shot] no game window yet\n"); return; }
    RECT rc;
    GetClientRect(w, &rc);
    POINT o = { 0, 0 };
    ClientToScreen(w, &o);
    int cw = rc.right, ch = rc.bottom;
    if (cw <= 0 || ch <= 0) return;
    HDC sdc = GetDC(NULL), mdc = CreateCompatibleDC(sdc);
    BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), cw, ch, 1, 24, BI_RGB } };
    void* bits = NULL;
    HBITMAP bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    HGDIOBJ old = SelectObject(mdc, bm);
    BitBlt(mdc, 0, 0, cw, ch, sdc, o.x, o.y, SRCCOPY);
    GdiFlush();
    DWORD stride = (cw * 3 + 3) & ~3u, size = stride * ch;
    BITMAPFILEHEADER fh = { 0x4D42, sizeof fh + sizeof bi.bmiHeader + size, 0, 0, sizeof fh + sizeof bi.bmiHeader };
    FILE* f = fopen(file, "wb");
    if (f) {
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f);
        fwrite(bits, size, 1, f);
        fclose(f);
        printf("[shot] window %dx%d -> %s\n", cw, ch, file);
    }
    SelectObject(mdc, old);
    DeleteObject(bm);
    DeleteDC(mdc);
    ReleaseDC(NULL, sdc);
}

static DWORD WINAPI shot_thread(LPVOID unused) {
    (void)unused;
    DWORD t0 = GetTickCount();
    for (int i = 0; i < g_shots; i++) {
        DWORD at = t0 + g_shot_s[i] * 1000, now = GetTickCount();
        if (at > now) Sleep(at - now);
        shot(g_shot_file[i]);
    }
    return 0;
}

/* ---- --key S VK / --click S X Y: input sent to the game at S seconds ------
 * The game reads the keyboard through window messages and DirectInput, so a key is sent with
 * SendInput to the foreground (the game's window is brought forward first). */
static DWORD g_key_s[32], g_key_vk[32];
static int g_key_x[32], g_key_y[32], g_key_click[32];
static const char* g_key_text[32];   /* --type S TEXT: posted as key messages */
static int g_key_real[32];           /* --mclick: a real mouse click (SendInput) */
static int g_keys;

static DWORD WINAPI key_thread(LPVOID unused) {
    (void)unused;
    DWORD t0 = GetTickCount();
    for (int i = 0; i < g_keys; i++) {
        DWORD at = t0 + g_key_s[i] * 1000, now = GetTickCount();
        if (at > now) Sleep(at - now);
        HWND w = game_window();
        if (!w) continue;
        if (g_key_text[i]) {
            /* Posted to the window like the clicks: no foreground needed. */
            for (const char* c = g_key_text[i]; *c; c++) {
                SHORT vk = VkKeyScanA(*c);
                UINT sc = MapVirtualKeyA(vk & 0xFF, 0);
                PostMessageA(w, WM_KEYDOWN, vk & 0xFF, 1 | (sc << 16));
                PostMessageA(w, WM_CHAR, (unsigned char)*c, 1 | (sc << 16));
                PostMessageA(w, WM_KEYUP, vk & 0xFF, 1 | (sc << 16) | 0xC0000000u);
                Sleep(60);
            }
            printf("[type] %lu s: \"%s\" posted to %p\n", g_key_s[i], g_key_text[i], (void*)w);
        } else if (g_key_click[i] && g_key_real[i]) {
            /* The real mouse: the game reads its buttons' state, not only
             * the messages. Moves the user's pointer. */
            POINT p = { g_key_x[i], g_key_y[i] };
            ClientToScreen(w, &p);
            SetForegroundWindow(w);
            SetCursorPos(p.x, p.y);
            Sleep(150);
            INPUT in = { INPUT_MOUSE };
            in.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
            SendInput(1, &in, sizeof in);
            Sleep(120);
            in.mi.dwFlags = MOUSEEVENTF_LEFTUP;
            SendInput(1, &in, sizeof in);
            printf("[mclick] %lu s: (%d, %d), foreground %s\n", g_key_s[i], g_key_x[i], g_key_y[i],
                   GetForegroundWindow() == w ? "yes" : "no");
        } else if (g_key_click[i]) {
            /* Posted to the window, not SendInput: a click through the real
             * mouse lands wherever the cursor is when Windows refuses to bring
             * the game forward (a background process may not take the
             * foreground), and the user's own mouse moves with it. The game turns
             * these messages into the same button events. */
            /* A game takes a button's place from the pointer it last saw, not
             * from the message: the pointer goes there first. */
            POINT p = { g_key_x[i], g_key_y[i] };
            ClientToScreen(w, &p);
            SetCursorPos(p.x, p.y);
            LPARAM xy = MAKELPARAM(g_key_x[i], g_key_y[i]);
            PostMessageA(w, WM_MOUSEMOVE, 0, xy);
            Sleep(100);
            SetCursorPos(p.x, p.y);
            PostMessageA(w, WM_MOUSEMOVE, 0, xy);
            Sleep(50);
            PostMessageA(w, WM_LBUTTONDOWN, MK_LBUTTON, xy);
            Sleep(80);
            PostMessageA(w, WM_LBUTTONUP, 0, xy);
            printf("[click] %lu s: (%d, %d) posted to %p, foreground %s\n", g_key_s[i], g_key_x[i],
                   g_key_y[i], (void*)w, GetForegroundWindow() == w ? "yes" : "no");
        } else {
            SetForegroundWindow(w);
            INPUT in = { INPUT_KEYBOARD };
            in.ki.wVk = (WORD)g_key_vk[i];
            in.ki.wScan = (WORD)MapVirtualKeyA(g_key_vk[i], 0);
            SendInput(1, &in, sizeof in);
            Sleep(80);
            in.ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(1, &in, sizeof in);
            Sleep(1500);
            RECT r; GetWindowRect(w, &r);
            printf("[key] %lu s: vk %02lX; window then %ldx%ld at %ld,%ld, style %08lX\n", g_key_s[i], g_key_vk[i],
                   r.right - r.left, r.bottom - r.top, r.left, r.top, (unsigned long)GetWindowLongA(w, GWL_STYLE));
        }
    }
    return 0;
}

/* ---- --profile S N: where the game thread is, sampled each ms for N s ----- */
static DWORD g_prof_s, g_prof_n;
typedef struct { uint32_t key; const char* imp; unsigned n; } prof_t;
static int prof_cmp(const void* a, const void* b) { return (int)((const prof_t*)b)->n - (int)((const prof_t*)a)->n; }
static void prof_run(DWORD secs, const char* why) {
    enum { N = 4096 };
    static prof_t fn[N], im[256];
    int nf = 0, ni = 0;
    unsigned total = 0;
    memset(fn, 0, sizeof fn);
    memset(im, 0, sizeof im);
    timeBeginPeriod(1);
    DWORD end = GetTickCount() + secs * 1000;
    while (GetTickCount() < end) {
        uint32_t f = g_cur_func;
        const char* i = g_cur_import;
        int k;
        for (k = 0; k < nf && fn[k].key != f; k++) {}
        if (k == nf && nf < N) fn[nf++].key = f;
        if (k < N) fn[k].n++;
        for (k = 0; k < ni && im[k].imp != i; k++) {}
        if (k == ni && ni < 256) im[ni++].imp = i;
        if (k < 256) im[k].n++;
        total++;
        Sleep(1);
    }
    qsort(fn, nf, sizeof *fn, prof_cmp);
    qsort(im, ni, sizeof *im, prof_cmp);
    fprintf(stderr, "\n[profile] %s: %lu s, %u samples\n", why, secs, total);
    for (int k = 0; k < nf && k < 20; k++)
        fprintf(stderr, "  %5.1f%%  sub_%08X\n", 100.0 * fn[k].n / total, fn[k].key);
    fprintf(stderr, "  last native call:\n");
    for (int k = 0; k < ni && k < 12; k++)
        fprintf(stderr, "  %5.1f%%  %s\n", 100.0 * im[k].n / total, im[k].imp ? im[k].imp : "?");
    fflush(stderr);
}
static DWORD WINAPI prof_thread(LPVOID unused) {
    (void)unused;
    Sleep(g_prof_s * 1000);
    prof_run(g_prof_n, "--profile");
    return 0;
}
/* Ctrl+F11 while the game runs: where it is now. A 5 s profile, the last indirect
 * calls and (DS_TRACE) the last function entries, appended to the log. */
static DWORD WINAPI hotkey_thread(LPVOID unused) {
    (void)unused;
    for (;;) {
        Sleep(100);
        if ((GetAsyncKeyState(VK_F12) & 0x8000) && (GetAsyncKeyState(VK_CONTROL) & 0x8000)) {
            fprintf(stderr, "\n[Ctrl+F12] killed in sub_%08X, last native call %s\n", g_cur_func,
                    g_cur_import ? g_cur_import : "?");
            native32_dump_icalls(24);
            fflush(stderr);
            TerminateProcess(GetCurrentProcess(), 9);
        }
        if (!(GetAsyncKeyState(VK_F11) & 0x8000) || !(GetAsyncKeyState(VK_CONTROL) & 0x8000)) continue;
        fprintf(stderr, "\n[Ctrl+F11] in sub_%08X, last native call %s\n", g_cur_func, g_cur_import ? g_cur_import : "?");
        native32_dump_icalls(24);
        recomp_dump_trace("F11");
        prof_run(5, "F11");
        Beep(880, 150);
        while (GetAsyncKeyState(VK_F11) & 0x8000) Sleep(100);
    }
}

/* --probe: the front end's per-frame update (UIFrontend, virtual), logged:
 * world state, logo timer and limit, frame delta. */
void sub_004BDB19(void);
static int g_probe;
static void probe_frontend(void) {
    static unsigned n;
    uint32_t self = g_ecx, ws = MEM32(0x7A05C0);
    if (n++ % 60 == 0 && n < 60 * 60)
        fprintf(stderr, "[probe] #%u flyout %d logo_obj %08X this %08X state %d logo_t %.3f/%.3f arg0 %08X (%.4f) arg1 %08X\n", n,
                *(uint8_t*)ADDR(self + 0xE4), MEM32(self + 0x5C), self, ws ? (int)MEM32(ws + 0x20) : -1, *(float*)ADDR(self + 0xE0), *(float*)ADDR(self + 0xDC),
                MEM32(g_esp + 4), *(float*)ADDR(g_esp + 4), MEM32(g_esp + 8));
    sub_004BDB19();
}
void sub_004C1CC0(void);
void sub_004CA424(void);
static void probe_to_menu(void) {
    fprintf(stderr, "[probe] logo flyout done -> world state 5 (main menu), this %08X\n", g_ecx);
    sub_004C1CC0();
}
void sub_00690707(void);
static void probe_animcb(void) {
    static unsigned n;
    if (n++ < 40) fprintf(stderr, "[probe] Aspect::AnimationCallback this %08X arg %08X slot fn %08X obj %08X\n",
                          g_ecx, MEM32(g_esp + 4), MEM32(g_ecx + 0xF4), MEM32(g_ecx + 0xFC));
    sub_00690707();
}
void sub_0069BFD3(void);
static void probe_subanims(void) {
    static unsigned n;
    uint32_t self = g_ecx, chore = MEM32(g_esp + 4), stance = MEM32(g_esp + 8);
    sub_0069BFD3();
    if (n++ < 30 || n % 500 == 0)
        fprintf(stderr, "[probe] #%u Blender::GetSubAnimsAreLoaded(this %08X chore %d stance %d) = %d\n",
                n, self, chore, stance, g_eax & 0xFF);
}
static void probe_functor(void) {
    uint32_t f = MEM32(g_esp + 4);
    static unsigned n;
    if (n++ < 40) fprintf(stderr, "[probe] functor call fn %08X adj %08X obj %08X\n", MEM32(f), MEM32(f + 4), MEM32(f + 8));
    sub_004CA424();
}

static DWORD WINAPI watchdog(LPVOID unused) {
    (void)unused;
    Sleep(g_watchdog_s * 1000);
    fprintf(stderr, "\n[watchdog] %lu s: in sub_%08X (%s), last native call %s, %u indirect calls\n",
            g_watchdog_s, g_cur_func, module_of(g_cur_func), g_cur_import, g_icall_count);
    native32_dump_icalls(24);
    recomp_dump_trace("watchdog");
    recomp_trace_flush();
    fflush(stderr);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 4);
    return 0;
}

recomp_func_t recomp_lookup_manual(uint32_t va) {
    (void)va;
    return NULL;
}

/* ---- the log ---------------------------------------------------------------
 * A Windows-subsystem program has no console. Started from a terminal with
 * its output redirected it writes there; started from a console it attaches
 * to that one; otherwise (GOG, Explorer) to DungeonSiege_recomp.log. */
static int std_ok(DWORD which) {
    HANDLE h = GetStdHandle(which);
    return h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN;
}
static void log_setup(void) {
    if (std_ok(STD_ERROR_HANDLE) || std_ok(STD_OUTPUT_HANDLE)) {
        /* redirected: the CRT took the handles at start-up */
    } else if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
    } else {
        char path[MAX_PATH];
        _snprintf(path, sizeof path - 1, "%s\\DungeonSiege_recomp.log", g_host_dir);
        path[sizeof path - 1] = 0;
        freopen(path, "w", stdout);
        _dup2(_fileno(stdout), _fileno(stderr));
    }
    setvbuf(stderr, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
}

/* The guest's command line: its exe, then each argument the host did not
 * take, quoted as it came. */
static void cmdline_add(const char* a) {
    size_t n = strlen(g_guest_cmdline);
    int q = !*a || strpbrk(a, " \t") != NULL;
    _snprintf(g_guest_cmdline + n, sizeof g_guest_cmdline - 1 - n, q ? " \"%s\"" : " %s", a);
}

static void usage(void) {
    printf("usage: DungeonSiege [--run] [--game DIR] [--rebased DIR] [--watchdog S] [--shot S FILE.bmp]\n"
           "                    [--key S VK] [--type S TEXT] [--click S X Y] [--mclick S X Y] [--profile S N] [--native-trace] [--callbacks]\n"
           "                    [--native] [--lift-range LO HI]...   (bisecting a lift bug)\n"
           "                    [-- GAME ARGS...]\n"
           "Installed (DungeonSiege.recomp.img beside it) it runs the game at once; the game's own\n"
           "options (fullscreen=false, width=1280 height=960, nointro=true ...) pass through.\n");
    recomp_trace_help();
}

#define GAME_STACK (64u << 20)          /* the game thread's stack reserve */
static int g_run;
static DWORD WINAPI game_thread(LPVOID unused);

int main(int argc, char** argv) {
    const char* game = NULL;
    const char* rebased = NULL;
    GetModuleFileNameA(NULL, g_host_dir, MAX_PATH);
    { char* s = strrchr(g_host_dir, '\\'); if (s) *s = 0; }
    log_setup();

    /* Installed: the image beside the host, the host's folder is the game's. */
    char beside[MAX_PATH];
    _snprintf(beside, sizeof beside - 1, "%s\\%s", g_host_dir, IMAGE_NAME);
    beside[sizeof beside - 1] = 0;
    g_installed = file_exists(beside);
    g_run = g_installed;

    int passthrough = 0;
    char extra[16][MAX_PATH];
    int nextra = 0;
    for (int i = 1; i < argc; i++) {
        if (passthrough) { if (nextra < 16) strcpy_s(extra[nextra++], MAX_PATH, argv[i]); continue; }
        int n = recomp_trace_arg(argc, argv, i);
        if (n) { i += n - 1; continue; }
        if (d3dh_arg(argc, argv, &i)) continue;
        if (!strcmp(argv[i], "--")) passthrough = 1;
        else if (!strcmp(argv[i], "--run")) g_run = 1;
        else if (!strcmp(argv[i], "--dry-run")) g_run = 0;
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) game = argv[++i];
        else if (!strcmp(argv[i], "--rebased") && i + 1 < argc) rebased = argv[++i];
        else if (!strcmp(argv[i], "--probe")) g_probe = 1;
        else if (!strcmp(argv[i], "--watchdog") && i + 1 < argc) g_watchdog_s = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--shot") && i + 2 < argc && g_shots < 8) {
            g_shot_s[g_shots] = strtoul(argv[++i], NULL, 0);
            GetFullPathNameA(argv[++i], MAX_PATH, g_shot_file[g_shots++], NULL);
        }
        else if (!strcmp(argv[i], "--key") && i + 2 < argc && g_keys < 32) {
            g_key_s[g_keys] = strtoul(argv[++i], NULL, 0);
            g_key_vk[g_keys++] = strtoul(argv[++i], NULL, 0);
        }
        else if (!strcmp(argv[i], "--click") && i + 3 < argc && g_keys < 32) {
            g_key_s[g_keys] = strtoul(argv[++i], NULL, 0);
            g_key_x[g_keys] = atoi(argv[++i]);
            g_key_y[g_keys] = atoi(argv[++i]);
            g_key_click[g_keys++] = 1;
        }
        else if (!strcmp(argv[i], "--mclick") && i + 3 < argc && g_keys < 32) {
            g_key_s[g_keys] = strtoul(argv[++i], NULL, 0);
            g_key_x[g_keys] = atoi(argv[++i]);
            g_key_y[g_keys] = atoi(argv[++i]);
            g_key_real[g_keys] = 1;
            g_key_click[g_keys++] = 1;
        }
        else if (!strcmp(argv[i], "--type") && i + 2 < argc && g_keys < 32) {
            g_key_s[g_keys] = strtoul(argv[++i], NULL, 0);
            g_key_text[g_keys++] = argv[++i];
        }
        else if (!strcmp(argv[i], "--profile") && i + 2 < argc) {
            g_prof_s = strtoul(argv[++i], NULL, 0);
            g_prof_n = strtoul(argv[++i], NULL, 0);
        }
        else if (!strcmp(argv[i], "--native")) g_native = 1;
        else if (!strcmp(argv[i], "--lift-range") && i + 2 < argc && g_lift_n < 16) {
            g_native = 1;
            g_lift_lo[g_lift_n] = strtoul(argv[++i], NULL, 16);
            g_lift_hi[g_lift_n++] = strtoul(argv[++i], NULL, 16);
        }
        else if (!strcmp(argv[i], "--native-trace")) native32_trace_native = 1;
        else if (!strcmp(argv[i], "--callbacks")) native32_trace_callbacks = 1;
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(); return 0; }
        else if (g_installed || argv[i][0] != '-') {
            if (nextra < 16) strcpy_s(extra[nextra++], MAX_PATH, argv[i]);   /* the game's own option */
        }
        else { usage(); return 1; }
    }
    if (g_installed) {
        strcpy_s(g_game_dir, sizeof g_game_dir, g_host_dir);
        strcpy_s(g_image, sizeof g_image, beside);
    } else {
        GetFullPathNameA(game ? game : "game", MAX_PATH, g_game_dir, NULL);
        char p[MAX_PATH];
        _snprintf(p, sizeof p - 1, "%s\\%s", rebased ? rebased : "work\\rebased", EXE_NAME);
        p[sizeof p - 1] = 0;
        GetFullPathNameA(p, MAX_PATH, g_image, NULL);
        if (!rebased && GetFileAttributesA(g_image) == INVALID_FILE_ATTRIBUTES) {
            /* from any folder: work\rebased beside the build folder */
            _snprintf(p, sizeof p - 1, "%s\\..\\work\\rebased\\%s", g_host_dir, EXE_NAME);
            p[sizeof p - 1] = 0;
            GetFullPathNameA(p, MAX_PATH, g_image, NULL);
        }
    }
    if (game && g_installed) GetFullPathNameA(game, MAX_PATH, g_game_dir, NULL);
    _snprintf(g_guest_cmdline, sizeof g_guest_cmdline - 1, "\"%s\\%s\"", g_game_dir, EXE_NAME);
    for (int i = 0; i < nextra; i++) cmdline_add(extra[i]);

    /* The game's span reserved before anything else is placed there. */
    if (!native32_hold_image(g_image, EXE_BASE))
        fprintf(stderr, "warning: could not reserve the game's address range; running without\n");
    /* The lifted code runs on a thread with a large stack (the host links a
     * small /STACK, so that its main stack fits below 0x00400000). */
    HANDLE t = CreateThread(NULL, GAME_STACK, game_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t) { fprintf(stderr, "cannot start the game thread (%lu)\n", GetLastError()); return 1; }
    WaitForSingleObject(t, INFINITE);
    DWORD code = 1;
    GetExitCodeThread(t, &code);
    fprintf(stderr, "[host] pid %lu: the game thread ended, %lu\n", GetCurrentProcessId(), code);
    fflush(stderr);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), code);   /* as shim_ExitProcess: no DLL teardown */
    return (int)code;
}

static void fatal(const char* fmt, const char* arg) {
    char msg[1024];
    _snprintf(msg, sizeof msg - 1, fmt, arg);
    msg[sizeof msg - 1] = 0;
    fprintf(stderr, "%s\n", msg);
    if (g_installed) MessageBoxA(NULL, msg, "Dungeon Siege (recompiled)", MB_OK | MB_ICONERROR);
}

static DWORD WINAPI game_thread(LPVOID unused) {
    (void)unused;
    native32_init();
    native32_set_command_line(g_guest_cmdline);
    AddVectoredExceptionHandler(0, crash);
    SetUnhandledExceptionFilter(crash_unhandled);
    printf("Dungeon Siege recomp host%s\n  lifted functions in dispatch: %u\n"
           "  game %s\n  image %s\n  command line %s\n",
           g_installed ? " (installed)" : "", recomp_dispatch_count, g_game_dir, g_image, g_guest_cmdline);

    /* mss32.dll, binkw32.dll and the game's other DLLs come from the game folder. */
    SetDllDirectoryA(g_game_dir);

    uint32_t span = native32_map(g_image, EXE_BASE);
    if (!span) { fatal("cannot map the game's image %s", g_image); return 1; }
    printf("  mapped %-14s 0x%08X-0x%08X\n", EXE_NAME, EXE_BASE, EXE_BASE + span);
    /* GOG's ddraw.dll reads dxcfg.ini from this program's folder as it loads:
     * written there first (d3dhook.c), with the display settings. */
    d3dh_load_settings(g_host_dir);
    if (g_run) SetCurrentDirectoryA(g_game_dir);
    /* the host's shims and the picture's (d3dhook.c) */
    int nsh = (int)(sizeof g_shims / sizeof g_shims[0]);
    native32_shim_t* shims = (native32_shim_t*)calloc(nsh + d3dh_nshims, sizeof *shims);
    memcpy(shims, g_shims, nsh * sizeof *shims);
    memcpy(shims + nsh, d3dh_shims, d3dh_nshims * sizeof *shims);
    int missing = native32_bind(EXE_BASE, shims, nsh + d3dh_nshims);
    printf("  imports: %d unresolved\n", missing);
    d3dh_install();
    if (g_native) {
        native32_set_native(EXE_BASE);
        if (g_lift_n) {
            uint32_t* vas = (uint32_t*)malloc(recomp_dispatch_count * sizeof *vas);
            int n = 0;
            for (uint32_t k = 0; k < recomp_dispatch_count; k++)
                for (int r = 0; r < g_lift_n; r++)
                    if (recomp_dispatch_table[k].address >= g_lift_lo[r] && recomp_dispatch_table[k].address < g_lift_hi[r]) {
                        vas[n++] = recomp_dispatch_table[k].address;
                        break;
                    }
            int got = native32_lift_in_native(vas, n);
            printf("  native exe, %d of %d functions in the ranges lifted\n", got, n);
            free(vas);
        } else {
            printf("  native exe: the original machine code runs, nothing lifted\n");
        }
    }
    if (g_probe) {
        native32_replace(0x004BDB19, probe_frontend);
        native32_replace(0x004C1CC0, probe_to_menu);
        native32_replace(0x004CA424, probe_functor);
        native32_replace(0x00690707, probe_animcb);
        native32_replace(0x0069BFD3, probe_subanims);
    }
    if (missing && g_installed)
        fatal("%s: some of the game's DLLs were not found (mss32.dll, binkw32.dll in the game folder?)", EXE_NAME);

    uint32_t entry = EXE_BASE + nt_of(EXE_BASE)->OptionalHeader.AddressOfEntryPoint;
    if (!g_run) {
        printf("\n(dry run: mapped and bound; --run enters 0x%08X)\n", entry);
        return missing ? 1 : 0;
    }
    if (!SetCurrentDirectoryA(g_game_dir)) { fatal("cannot enter the game folder %s", g_game_dir); return 1; }
    if (g_watchdog_s) CloseHandle(CreateThread(NULL, 0, watchdog, NULL, 0, NULL));
    if (g_shots) CloseHandle(CreateThread(NULL, 0, shot_thread, NULL, 0, NULL));
    if (g_keys) CloseHandle(CreateThread(NULL, 0, key_thread, NULL, 0, NULL));
    if (g_prof_n) CloseHandle(CreateThread(NULL, 0, prof_thread, NULL, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, hotkey_thread, NULL, 0, NULL));
    printf("  entering 0x%08X\n\n", entry);
    native32_call_guest(entry, 0, NULL);
    printf("\nentry returned eax=%08X\n", g_eax);
    return (DWORD)g_eax;
}
