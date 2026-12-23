/*
 * ctl_mac.c - a remote control for automated tests, off unless DS_CTL_PORT is
 * set: text commands on 127.0.0.1:$DS_CTL_PORT, one a line, one line back.
 * They run on the game's main thread between two frames (in its PeekMessageA
 * call), so a test may call the game's own functions by address:
 *
 *   u32 A | peek A N | str A | poke A HEX | alloc HEX | call A ECX ARGS...
 *   post MSG WPARAM LPARAM | mouse MSG X Y | hwnd | frames
 *
 * Numbers are hex. The original game under test takes the same commands from
 * a DLL, so one script drives both ends of a multiplayer session.
 *
 * DS_CTL_SLOWLOAD=MS holds the game that long at the start of each map load,
 * so a test decides which machine of a session finishes loading first.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "win32hle.h"
#include "ds_mac.h"

extern const win32hle_shim win32hle_user32[];

static char g_line[70000], g_out[70000];
static size_t g_len;
static atomic_int g_state;            /* 0 idle, 1 a command waits, 3 it runs (its calls may pump messages), 2 its answer waits */
static unsigned g_frames;
static recomp_func_t g_peek, g_readfile;
static unsigned g_slowload;

static uint32_t num(char **p) { return (uint32_t)strtoul(*p, p, 16); }
static int word(char **p, const char *w) {
    size_t n = strlen(w);
    while (**p == ' ') ++*p;
    if (strncmp(*p, w, n) || ((*p)[n] && (*p)[n] != ' ')) return 0;
    *p += n;
    return 1;
}
static void put(const char *s) { g_len += (size_t)snprintf(g_out + g_len, sizeof g_out - g_len, "%s", s); }
static void put32(uint32_t v) { g_len += (size_t)snprintf(g_out + g_len, sizeof g_out - g_len, "%08X", v); }
static int readable(uint32_t a, uint32_t n) { return a >= 0x10000u && ds_vm_accessible(a, n, 0); }
static uint32_t hexbytes(char *p, uint32_t va) {
    unsigned b;
    uint32_t n = 0;
    while (*p == ' ') p++;
    while (sscanf(p, "%2x", &b) == 1 && p[0] && p[1]) { if (va) MEM8(va + n) = (uint8_t)b; n++; p += 2; }
    return n;
}
static uint32_t shim(const char *name, int n, const uint32_t *a) { return hle_call_guest(hle_resolve(name), n, a); }

static void run(char *p) {
    g_len = 0;
    if (word(&p, "u32")) { uint32_t a = num(&p); if (readable(a, 4)) put32(MEM32(a)); else put("bad"); }
    else if (word(&p, "peek")) {
        uint32_t a = num(&p), n = num(&p);
        if (n > 30000) n = 30000;
        if (!readable(a, n)) put("bad");
        else for (uint32_t i = 0; i < n; i++) g_len += (size_t)sprintf(g_out + g_len, "%02X", MEM8(a + i));
    } else if (word(&p, "str")) {
        uint32_t a = num(&p);
        for (uint32_t i = 0; i < 2000 && readable(a + i, 1) && MEM8(a + i); i++) g_out[g_len++] = MEM8(a + i) < 32 ? ' ' : (char)MEM8(a + i);
    } else if (word(&p, "poke")) { uint32_t a = num(&p); hexbytes(p, a); put("ok"); }
    else if (word(&p, "alloc")) {
        uint32_t a[4] = { 0, hexbytes(p, 0) + 16, 0x3000, 4 }, va = shim("VirtualAlloc", 4, a);
        hexbytes(p, va);
        put32(va);
    } else if (word(&p, "call")) {
        uint32_t fn = num(&p), c = num(&p), a[24], keep = g_ecx;
        int n = 0;
        while (n < 24) { while (*p == ' ') p++; if (!*p) break; a[n++] = num(&p); }
        g_ecx = c;
        put32(hle_call_guest(fn, n, a));
        g_ecx = keep;
        put(" 0");
    } else if (word(&p, "post")) {
        uint32_t a[4] = { hle_first_hwnd(), 0, 0, 0 };
        for (int i = 1; i < 4; i++) a[i] = num(&p);
        put32(shim("PostMessageA", 4, a));
    } else if (word(&p, "mouse")) {                       /* the player's mouse: 200 it moves, 201 and 202 the button goes down and up */
        uint32_t m = num(&p), x = num(&p), y = num(&p);
        hle_input_mouse(m, (int)x, (int)y);
        put("ok");
    } else if (word(&p, "hwnd")) put32(hle_first_hwnd());
    else if (word(&p, "frames")) put32(g_frames);
    else put("?");
    g_out[g_len++] = '\n';
}

static void c_PeekMessageA(void) {
    g_frames++;
    int waits = 1;
    if (atomic_compare_exchange_strong(&g_state, &waits, 3)) { run(g_line); atomic_store(&g_state, 2); }
    g_peek();
}

static void c_ReadFile(void) {
    static atomic_int held;
    uint32_t w = MEM32(0x7A05C0u), loading = w && readable(w, 0x24) && MEM32(w + 0x20) == 8;   /* WorldState: loading_map */
    if (!loading) atomic_store(&held, 0);
    else if (!atomic_exchange(&held, 1)) { fprintf(stderr, "[ctl] map load held for %u ms\n", g_slowload); usleep(g_slowload * 1000); }
    g_readfile();
}

static void *server(void *arg) {
    int s = (int)(intptr_t)arg, c;
    while ((c = accept(s, NULL, NULL)) >= 0) {
        int one = 1;
        setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        FILE *f = fdopen(c, "r");
        while (f && fgets(g_line, sizeof g_line, f)) {
            g_line[strcspn(g_line, "\r\n")] = 0;
            atomic_store(&g_state, 1);
            while (atomic_load(&g_state) != 2) usleep(500);
            atomic_store(&g_state, 0);
            for (size_t i = 0; i < g_len;) { ssize_t k = write(c, g_out + i, g_len - i); if (k <= 0) break; i += (size_t)k; }
        }
        if (f) fclose(f); else close(c);
    }
    return NULL;
}

static const win32hle_shim g_ctl_shims[] = { { "PeekMessageA", c_PeekMessageA }, { NULL, NULL } };
static const win32hle_shim g_slow_shims[] = { { "ReadFile", c_ReadFile }, { NULL, NULL } };

/* Before the runtime registers its own PeekMessageA: the first name binds. */
void ds_ctl_init(void) {
    const char *port = getenv("DS_CTL_PORT");
    if (!port) return;
    for (const win32hle_shim *t = win32hle_user32; t->name; t++) if (!strcmp(t->name, "PeekMessageA")) g_peek = t->fn;
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)atoi(port)), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    pthread_t t;
    if (!g_peek || s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 1) ||
        pthread_create(&t, NULL, server, (void *)(intptr_t)s)) {
        fprintf(stderr, "[ctl] cannot listen on 127.0.0.1:%s\n", port);
        return;
    }
    pthread_detach(t);
    win32hle_register(g_ctl_shims);
    if (getenv("DS_CTL_SLOWLOAD")) {
        g_slowload = (unsigned)atoi(getenv("DS_CTL_SLOWLOAD"));
        for (const win32hle_shim *k = win32hle_kernel32_ext; k->name; k++) if (!strcmp(k->name, "ReadFile")) g_readfile = k->fn;
        if (g_readfile) win32hle_register(g_slow_shims);
    }
    fprintf(stderr, "[ctl] remote control on 127.0.0.1:%s\n", port);
}
