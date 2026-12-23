/*
 * host_mac.c - Dungeon Siege, statically recompiled, on macOS (arm64).
 *
 * The same lifted code as the Windows build (src/recomp/gen/), on pcrecomp's
 * win32hle instead of native32: every import is answered here, on POSIX and
 * SDL2, and the guest's 4 GB is one block at RECOMP_MEM_BASE. What is
 * particular to Dungeon Siege on top of win32hle:
 *
 *   - Windows virtual memory as the tank file system needs it, and its pager
 *     run from a SIGBUS/SIGSEGV handler (vm_mac.c);
 *   - DBGHELP.DLL, through which FuBi binds the exe's 3,239 exports to Skrit
 *     (dbghelp_mac.c);
 *   - SHFOLDER.DLL's SHGetFolderPathA: the saves go under Application Support;
 *   - the game runs on the main thread (SDL's video wants it there), whose
 *     stack the link makes 256 MB: lifted calls nest on the host stack as
 *     deep as the guest's own do on its.
 *
 * Folders: the game's folder is C: (C:\DungeonSiege.exe); what the game
 * writes there (DungeonSiege.ini, logs) goes to an overlay in the user's
 * folder, ~/Library/Application Support/Dungeon Siege Recompiled, which is
 * also U:, where Documents (the saves) and AppData are.
 *
 *   build-mac/DungeonSiege [--game DIR] [--trace] [--headless] [--watchdog S]
 *                          [--dry-run] [-- GAME ARGS: width=1280 nointro=true ...]
 *
 * build-mac.sh wraps it as "Dungeon Siege.app", with the game in
 * Contents/Resources/game.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <execinfo.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include <mach-o/dyld.h>

#include "win32hle.h"
#include "pe_loader.h"
#include "host.h"
#include "ds_mac.h"
#include "d3d_gpu.h"

#define EXE_NAME   "DungeonSiege.exe"
#define GUEST_EXE  "C:\\DungeonSiege.exe"
#define USER_DIR   "Library/Application Support/Dungeon Siege Recompiled"

char ds_game_dir[1024];
char ds_user_dir[1024];
static char g_host_dir[1024];
static char g_cmdline[4096];
static unsigned g_watchdog_s;
static int g_headless, g_fullscreen, g_dry;
static pe_image g_img;

/* ------------------------------------------------------------ folders */

static int is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static int is_file(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode); }

static void mkdirs(const char *path) {
    char p[1024];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    mkdir(p, 0755);
}

/* The game folder: --game, else beside this program (installed in the
 * game's folder), else inside the .app, else the project's game/ link. */
static int find_game(const char *arg) {
    char try[4][1024];
    int n = 0;
    if (arg) snprintf(try[n++], sizeof try[0], "%s", arg);
    else {
        snprintf(try[n++], sizeof try[0], "%s", g_host_dir);
        snprintf(try[n++], sizeof try[0], "%s/../Resources/game", g_host_dir);
        snprintf(try[n++], sizeof try[0], "%s/../game", g_host_dir);
        snprintf(try[n++], sizeof try[0], "game");
    }
    for (int i = 0; i < n; i++) {
        char exe[1100];
        snprintf(exe, sizeof exe, "%s/%s", try[i], EXE_NAME);
        if (is_file(exe) && realpath(try[i], ds_game_dir)) return 1;
    }
    return 0;
}

/* SHGetFolderPathA(hwnd, csidl, token, flags, path): the user's folders are
 * under U:. */
static void s_SHGetFolderPathA(void) {
    uint32_t csidl = A32(1) & 0xFFu, create = A32(1) & 0x8000u;
    char *out = ASTR(4);
    const char *sub;
    switch (csidl) {
    case 0x05: sub = "Documents"; break;                  /* CSIDL_PERSONAL: the saves */
    case 0x1A: sub = "AppData\\Roaming"; break;           /* CSIDL_APPDATA */
    case 0x1C: sub = "AppData\\Local"; break;             /* CSIDL_LOCAL_APPDATA */
    case 0x23: sub = "ProgramData"; break;                /* CSIDL_COMMON_APPDATA */
    case 0x2E: sub = "Public Documents"; break;           /* CSIDL_COMMON_DOCUMENTS */
    case 0x26: case 0x2A: if (out) strcpy(out, "C:\\"); RET(0, 5);   /* PROGRAM_FILES(X86) */
    case 0x24: sub = "Windows"; break;
    case 0x25: case 0x29: sub = "Windows\\System32"; break;
    case 0x10: sub = "Desktop"; break;
    default: sub = "Documents"; break;
    }
    char g[300];
    snprintf(g, sizeof g, "U:\\%s", sub);
    char host[1200];
    hle_host_path(g, host, sizeof host);
    if (create || !is_dir(host)) mkdirs(host);
    if (out) { strncpy(out, g, 259); out[259] = 0; }
    RET(0, 5);                                            /* S_OK */
}
static void s_SHGetFolderPathW(void) {
    uint32_t csidl = A32(1), path = A32(4);
    char g[300] = "U:\\Documents";
    (void)csidl;
    for (int i = 0; path && i < 260; i++) { MEM16(path + 2u * (uint32_t)i) = (uint8_t)g[i]; if (!g[i]) break; }
    RET(0, 5);
}

/* ------------------------------------------------------- the host's shims */

static void h_IsDebuggerPresent(void) { RET(0, 0); }
static void h_DebugBreak(void) {
    fprintf(stderr, "[host] DebugBreak from sub_%08X: ignored\n", g_cur_func);
    RETV(0);
}
/* LoadLibraryExA(name, file, flags): as LoadLibraryA. A resource DLL
 * (LOAD_LIBRARY_AS_DATAFILE) is what win32hle maps anyway. */
static void h_LoadLibraryExA(void) {
    uint32_t name = A32(0);
    uint32_t r = hle_call_guest(hle_resolve("LoadLibraryA"), 1, &name);
    RET(r, 3);
}
static void h_OutputDebugStringA(void) {
    const char *s = ASTR(0);
    if (s) {
        size_t n = strlen(s);
        fprintf(stderr, "[ods] %s%s", s, n && s[n - 1] == '\n' ? "" : "\n");
    }
    RETV(1);
}
static void h_OpenFileMappingA(void) { hle_set_last_error(2); RET(0, 3); }   /* no other process shares one */

static const win32hle_shim g_host_shims[] = {
    { "IsDebuggerPresent", h_IsDebuggerPresent }, { "DebugBreak", h_DebugBreak },
    { "LoadLibraryExA", h_LoadLibraryExA },       { "OutputDebugStringA", h_OutputDebugStringA },
    { "OpenFileMappingA", h_OpenFileMappingA },
    { "SHGetFolderPathA", s_SHGetFolderPathA },   { "SHGetFolderPathW", s_SHGetFolderPathW },
    { NULL, NULL }
};

/* ------------------------------------------------------------ crashes */

static void dump_icalls(int n) {
    fprintf(stderr, "  last indirect calls (newest last):\n");
    uint32_t idx = g_icall_trace_idx;
    for (int k = n; k > 0; k--) {
        uint32_t i = (idx - (uint32_t)k) & (ICALL_TRACE_SIZE - 1);
        uint32_t to = g_icall_trace[i];
        if (!to) continue;
        const char *nm = hle_name(to);
        fprintf(stderr, "    sub_%08X -> 0x%08X%s%s\n", g_icall_from[i], to, nm ? " " : "", nm ? nm : "");
    }
}

static void crash_report(const char *what, int has_va, uint32_t va, uintptr_t pc) {
    static volatile int once;
    if (__sync_lock_test_and_set(&once, 1)) _exit(3);
    fprintf(stderr, "\n[crash] %s", what);
    if (has_va) fprintf(stderr, " at guest 0x%08X", va);
    fprintf(stderr, "\n  in sub_%08X, last import %s, host pc %p\n", g_cur_func,
            g_cur_import ? g_cur_import : "?", (void *)pc);
    fprintf(stderr, "  registers (as last saved): eax %08X ecx %08X edx %08X ebx %08X esp %08X ebp %08X esi %08X edi %08X\n",
            g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi);
    dump_icalls(16);
    fprintf(stderr, "  host stack (lifted functions are the guest's calls):\n");
    void *bt[64];
    int n = backtrace(bt, 64);
    backtrace_symbols_fd(bt, n, 2);
    fflush(stderr);
    _exit(3);
}

static void on_fault(int sig, siginfo_t *si, void *ucv) {
    ucontext_t *uc = (ucontext_t *)ucv;
    uintptr_t addr = (uintptr_t)si->si_addr, base = (uintptr_t)g_mem_base, pc = 0;
#if defined(__aarch64__)
    pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
    int write = (int)((uc->uc_mcontext->__es.__esr >> 6) & 1);   /* ESR's WnR */
#elif defined(__x86_64__)
    pc = (uintptr_t)uc->uc_mcontext->__ss.__rip;
    int write = (int)((uc->uc_mcontext->__es.__err >> 1) & 1);
#else
    int write = 0;
#endif
    if (addr >= base && addr - base < 0x100000000ull) {
        uint32_t va = (uint32_t)(addr - base);
        int saved = errno;
        if (ds_vm_fault(va, write)) { errno = saved; return; }
        crash_report(write ? "access violation writing" : "access violation reading", 1, va, pc);
    }
    char what[96];
    snprintf(what, sizeof what, "signal %d (%s) at host %p", sig, sig == SIGBUS ? "SIGBUS" : "SIGSEGV", (void *)addr);
    crash_report(what, 0, 0, pc);
}
static void on_signal(int sig, siginfo_t *si, void *ucv) {
    (void)si, (void)ucv;
    char what[64];
    snprintf(what, sizeof what, "signal %d (%s)", sig, sig == SIGABRT ? "abort" : sig == SIGILL ? "illegal instruction"
                                                      : sig == SIGFPE ? "arithmetic" : "trap");
    crash_report(what, 0, 0, 0);
}

static void install_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;                 /* a page read may itself page */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL);
}

static void *watchdog(void *arg) {
    (void)arg;
    sleep(g_watchdog_s);
    fprintf(stderr, "\n[watchdog] %u s: in sub_%08X, last import %s, %u indirect calls, %u pages read in\n",
            g_watchdog_s, g_cur_func, g_cur_import ? g_cur_import : "?", g_icall_count, ds_pager_pages);
    dump_icalls(24);
    fflush(stderr);
    _exit(4);
    return NULL;
}

/* NetPipe's machine addresses, the ones an RPC's destination is matched
 * against (sub_0045472E): the server's (0x768C24, through 0x7A015C), this
 * machine's (0x768C28, through 0x7A0160) and a third (0x768C2C, 0x7A0158).
 * Single player keeps all three at -3, this machine, and runs every RPC for
 * the server or for all right here; joining a remote session (NetPipe.cpp,
 * sub_0045182D) makes the server -4, and the game then waits on a server
 * that is not there. A change is logged, the moment it happens. */
static void *watch_net(void *arg) {
    (void)arg;
    static const uint32_t at[3] = { 0x00768C24u, 0x00768C28u, 0x00768C2Cu };
    static const char *const what[3] = { "server", "local", "third" };
    uint32_t last[3] = { 0xFFFFFFFDu, 0xFFFFFFFDu, 0xFFFFFFFDu };
    for (unsigned tick = 1;; tick++) {
        usleep(200000);
#ifdef DS_PROBES
        if (tick % 25 == 0) ds_probe_report(tick % 150 == 0);   /* every 5 s, the routes every 30 s */
#else
        (void)tick;
#endif
        for (int i = 0; i < 3; i++) {
            uint32_t v = MEM32(at[i]);
            if (v != last[i]) {
                fprintf(stderr, "[net] %s machine address %08X -> %08X%s\n", what[i], last[i], v,
                        i == 0 && v != 0xFFFFFFFDu ? " (the server is no longer this machine)" : "");
                last[i] = v;
            }
        }
    }
    return NULL;
}

/* DS_DUMP_SPEC=N: N seconds in (30 when empty) and again N later, print what goes into the
 * 0x4B-byte compatibility spec that a multiplayer host compares with each joining player's
 * (NetPipe, sub_007165AA): the modules FuBi binds functions of (the function binder at
 * 0x7A01A0) and their combined CRC, the four content CRCs (0x7A05C4 + 0x188), NetPipe's flags
 * and the PE checksum. A diagnostic for joining Windows copies, where any difference refuses the join. */
static void dump_spec(void) {
    uint32_t fb = MEM32(0x007A01A0u), cs = MEM32(0x007A05C4u), np = MEM32(0x007A05E0u);
    fprintf(stderr, "[spec] FuBi %08X, content %08X, netpipe %08X\n", fb, cs, np);
    if (fb) {
        uint32_t b = MEM32(fb + 0xE8), e = MEM32(fb + 0xEC);
        fprintf(stderr, "[spec] combined CRC %08X, %u entries\n", MEM32(fb + 0xE4), b && e > b ? (e - b) / 16 : 0);
        for (uint32_t p = b; p && p < e && p < b + 16 * 64; p += 16) {
            uint32_t s = MEM32(p);
            fprintf(stderr, "[spec]   \"%s\" +4 %08X, extra %08X, crc %08X\n", s ? (const char *)hle_ptr(s) : "",
                    MEM32(p + 4), MEM32(p + 8), MEM32(p + 12));
        }
    }
    if (cs)
        fprintf(stderr, "[spec] content CRCs %08X %08X %08X %08X\n", MEM32(cs + 0x188), MEM32(cs + 0x18C),
                MEM32(cs + 0x190), MEM32(cs + 0x194));
    /* DS_DUMP_SPEC_DIR: also write the five buffers whose CRC is a compiled Skrit's (sub_0046F783),
     * for the formulas Skrit (ContentDb + 4) and the one at [ContentDb] + 0x54 */
    const char *dir = getenv("DS_DUMP_SPEC_DIR");
    if (cs && dir) {
        const uint32_t objs[2] = { MEM32(cs + 4), MEM32(cs) ? MEM32(MEM32(cs) + 0x54) : 0 };
        for (int k = 0; k < 2; k++) {
            uint32_t a = objs[k] ? MEM32(objs[k] + 8) : 0, p = a ? MEM32(a + 0x10) : 0;
            for (int i = 0; p && i < 5; i++) {
                uint32_t v = MEM32(p + 0x28 + 4 * i), b = v ? MEM32(v) : 0, e = v ? MEM32(v + 4) : 0;
                fprintf(stderr, "[spec] skrit %d buffer %d: %u bytes\n", k, i, b && e > b ? e - b : 0);
                if (!b || e <= b || e - b > (64u << 20)) continue;
                char path[1024];
                snprintf(path, sizeof path, "%s/skrit%d_%d.bin", dir, k, i);
                FILE *f = fopen(path, "wb");
                if (f) fwrite(hle_ptr(b), 1, e - b, f), fclose(f);
            }
        }
    }
    if (np) {
        const uint8_t *n = hle_ptr(np);
        fprintf(stderr, "[spec] netpipe flags %02X %02X, version", n[0x182], n[0x183]);
        for (int i = 2; i < 18; i++) fprintf(stderr, " %02X", n[i]);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "[spec] PE checksum %08X\n", MEM32(0x00400000u + MEM32(0x0040003Cu) + 0x58));
    { extern uint16_t g_fpu_cw; fprintf(stderr, "[spec] guest FPU control word %04X\n", g_fpu_cw); }
}

static void *spec_dumper(void *arg) {
    unsigned s = (unsigned)(uintptr_t)arg;
    sleep(s), dump_spec();
    sleep(s), dump_spec();
    return NULL;
}

/* ------------------------------------------------------------ boot */

static int g_unresolved;
static uint32_t resolve(const char *name) {
    uint32_t va = hle_resolve(name);
    if (va) return va;
    if (g_unresolved++ < 400) fprintf(stderr, "  [bind] no shim yet: %s\n", name);
    return hle_resolve_or_stub(name);
}

static void cmdline_add(const char *a) {
    size_t n = strlen(g_cmdline);
    int q = !*a || strpbrk(a, " \t") != NULL;
    snprintf(g_cmdline + n, sizeof g_cmdline - n, q ? " \"%s\"" : " %s", a);
}

/* The game's options for a start that names none (a double click on the
 * .app): a window's picture at 1024x768. The game's own defaults are a
 * display mode of its own and 800x600; on a Mac the window goes to full
 * screen by itself (F11). What the player chose stands, on the command line
 * or in Documents/Dungeon Siege/DungeonSiege.ini, which the game reads and
 * keeps: the lines above its first [section], as "width = 1280". */
static int option_named(const char *s, const char *name) {
    size_t n = strlen(name);
    while (*s == ' ' || *s == '\t') s++;
    if (strncasecmp(s, name, n) != 0) return 0;
    for (s += n; *s == ' ' || *s == '\t'; s++) {}
    return *s == '=';
}
static void default_options(int argc, char **argv) {
    static const char *const k_default[][2] = { { "fullscreen", "false" }, { "width", "1024" }, { "height", "768" } };
    enum { N = sizeof k_default / sizeof *k_default };
    int have[N] = { 0 };
    for (int i = 1; i < argc; i++)
        for (int k = 0; k < N; k++) have[k] |= option_named(argv[i], k_default[k][0]);
    char path[1200], line[512];
    snprintf(path, sizeof path, "%s/Documents/Dungeon Siege/DungeonSiege.ini", ds_user_dir);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f) && line[strspn(line, " \t")] != '[')
        for (int k = 0; k < N; k++) have[k] |= option_named(line, k_default[k][0]);
    if (f) fclose(f);
    /* a size is two numbers: half of one is the player's, and the game's business */
    if (have[1] || have[2]) have[1] = have[2] = 1;
    for (int k = 0; k < N; k++) {
        if (have[k]) continue;
        snprintf(line, sizeof line, "%s=%s", k_default[k][0], k_default[k][1]);
        cmdline_add(line);
    }
}

static void usage(void) {
    printf("usage: DungeonSiege [--game DIR] [--trace] [--headless] [--fullscreen] [--watchdog S] [--dry-run]\n"
           "                    [-- GAME ARGS...]   (fullscreen=false width=1280 height=960 nointro=true ...)\n");
}

int main(int argc, char **argv) {
    setvbuf(stderr, NULL, _IONBF, 0);
    {
        char self[PATH_MAX];
        uint32_t sz = sizeof self;
        if (_NSGetExecutablePath(self, &sz) == 0 && realpath(self, g_host_dir)) {
            char *s = strrchr(g_host_dir, '/');
            if (s) *s = 0;
        }
    }
    const char *game = NULL;
    snprintf(g_cmdline, sizeof g_cmdline, "\"%s\"", GUEST_EXE);
    int passthrough = 0;
    for (int i = 1; i < argc; i++) {
        if (passthrough) { cmdline_add(argv[i]); continue; }
        if (!strcmp(argv[i], "--")) passthrough = 1;
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) game = argv[++i];
        else if (!strcmp(argv[i], "--trace")) win32hle_trace = 1;
        else if (!strcmp(argv[i], "--headless")) g_headless = 1;
        else if (!strcmp(argv[i], "--fullscreen")) g_fullscreen = 1;
        else if (!strcmp(argv[i], "--dry-run")) g_dry = 1;     /* map and bind the game, and say so */
        else if (!strcmp(argv[i], "--watchdog") && i + 1 < argc) g_watchdog_s = (unsigned)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(); return 0; }
        else if (argv[i][0] != '-') cmdline_add(argv[i]);      /* the game's own option */
        else if (!strncmp(argv[i], "-psn_", 5)) continue;     /* Finder's */
        else { usage(); return 64; }
    }
    if (!find_game(game)) {
        fprintf(stderr, "cannot find the game (%s not in %s): give --game DIR\n", EXE_NAME, game ? game : "the usual places");
        return 2;
    }
    const char *home = getenv("HOME");
    snprintf(ds_user_dir, sizeof ds_user_dir, "%s/%s", home ? home : "/tmp", USER_DIR);
    default_options(argc, argv);
    char overlay[1100];
    snprintf(overlay, sizeof overlay, "%s/Game", ds_user_dir);
    mkdirs(overlay);

    hle_mem_init();
    hle_set_drive('c', ds_game_dir);
    hle_set_drive('u', ds_user_dir);
    hle_set_overlay(ds_game_dir, overlay);
    hle_set_command_line(g_cmdline);
    hle_thread_host_stack = 64u << 20;
    if (chdir(ds_game_dir) != 0) fprintf(stderr, "warning: cannot enter %s\n", ds_game_dir);

    fprintf(stderr, "Dungeon Siege recomp host (macOS)\n  lifted functions: %u\n  game %s\n  user %s\n"
            "  command line %s\n", recomp_dispatch_count, ds_game_dir, ds_user_dir, g_cmdline);

    /* the host's own answers first: the first registered name binds */
    ds_ctl_init();
    win32hle_register(ds_vm_shims);
    win32hle_register(g_host_shims);
    win32hle_register(ds_dbghelp_shims);
    win32hle_register(ds_misc_shims);
    recomp_host_init();
    hle_module_system_add("dbghelp");
    hle_module_system_add("shfolder");
    /* ZoneMatch, which zonematch=true (multiplayer) starts: Zone.com's lobby client is a COM
     * server, and its code does not run here. The game takes the missing DllGetClassObject for
     * success (sub_004CBE4E returns GetLastError's 127, not an HRESULT) and calls through a
     * null object; with the DLL missing, ZoneMatch says it cannot start and the game goes on.
     * Its servers are long gone; LAN and TCP/IP games are DirectPlay's (dpnet/dplay8.cpp). */
    hle_module_refuse("gundll");
    hle_module_refuse("updateclientdll");
    hle_module_refuse("updateclient");

    char exe[1100];
    snprintf(exe, sizeof exe, "%s/%s", ds_game_dir, EXE_NAME);
    if (recomp_pe_map(exe, &g_img) != 0) { fprintf(stderr, "cannot map %s\n", exe); return 2; }
    hle_module_add(GUEST_EXE, g_img.base, g_img.resource_rva, g_img.resource_size, 1);
    ds_vm_init(g_img.base, g_img.span);
    recomp_pe_bind(&g_img, resolve);
    fprintf(stderr, "  mapped 0x%08X-0x%08X, entry 0x%08X, %d imports not yet answered\n",
            g_img.base, g_img.base + g_img.span, g_img.entry, g_unresolved);
    if (g_dry) return g_unresolved ? 3 : 0;

    install_handlers();
    hle_mark_main_thread();
    if (g_watchdog_s) { pthread_t t; pthread_create(&t, NULL, watchdog, NULL); pthread_detach(t); }
    { pthread_t t; if (pthread_create(&t, NULL, watch_net, NULL) == 0) pthread_detach(t); }
    if (getenv("DS_DUMP_SPEC")) {
        int s = atoi(getenv("DS_DUMP_SPEC"));
        pthread_t t;
        if (pthread_create(&t, NULL, spec_dumper, (void *)(uintptr_t)(s > 0 ? s : 30)) == 0) pthread_detach(t);
    }
    if (hle_screen_open("Dungeon Siege", g_fullscreen, g_headless) != 0)
        fprintf(stderr, "warning: no window (SDL); running headless\n");
    /* Direct3D on the GPU (d3d_metal.m); without Metal, d3d_raster.c in software */
    if (!getenv("DS_SOFTWARE3D") && hle_d3d_metal_enable() != 0)
        fprintf(stderr, "warning: no Metal; Direct3D in software\n");

    fprintf(stderr, "  entering 0x%08X\n\n", g_img.entry);
    uint32_t code = hle_call_guest(g_img.entry, 0, NULL);
    fprintf(stderr, "\n[host] the entry returned %u\n", code);
    hle_exit((int)code);
    return (int)code;
}
