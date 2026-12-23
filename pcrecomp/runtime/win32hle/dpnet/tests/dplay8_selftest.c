/*
 * dplay8_selftest.c - DirectPlay 8 (dplay8.cpp) through its COM methods, as a game calls them:
 * a server and a client in this process, over UDP on this machine, their message handler a
 * function the test registers (it runs as the game's would: on DirectPlay's threads, and on the
 * caller's for Host's own player).
 *
 *   - an address built from a URL gives back its components and its URL;
 *   - the client finds the session through DPNSVR's port (no port given) and through the game
 *     port, synchronously too; the query's data reaches the server, its reply the client;
 *   - it joins: the server is asked (INDICATE_CONNECT, with the connect data), the player made
 *     (CREATE_PLAYER, with the context the game set), the client hears CONNECT_COMPLETE with
 *     the server's reply; the buffers the game lent come back (RETURN_BUFFER);
 *   - messages both ways, a buffer the game keeps until ReturnBuffer, sends to all players with
 *     and without the server's own copy, sends completing;
 *   - names, addresses, contexts, the players, the application description;
 *   - the client leaves (DESTROY_PLAYER), joins again, and the server's Close ends the session
 *     for it (TERMINATE_SESSION).
 *
 * Build and run: build_dplay8_selftest.sh. It binds UDP 6073 (DPNSVR) and 23456 on this
 * machine, so no DirectPlay game may run meanwhile.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "win32hle.h"
#include "host.h"

const recomp_dispatch_entry_t recomp_dispatch_table[1];
const uint32_t recomp_dispatch_count = 0;

static int fails, checks;
static void ok(const char *what, int cond)
{
    checks++;
    if (!cond) { printf("FAIL %s\n", what); fails++; }
}
static uint32_t call(const char *name, int n, const uint32_t *a) { return hle_call_guest(hle_resolve(name), n, a); }
#define A(p) hle_va(p)

#define DPN_OK              0u
#define DPNSUCCESS_PENDING  0x0015800Eu
#define DPNERR_INVALIDHANDLE 0x80158360u
#define DPNERR_HOSTTERMINATEDSESSION 0x80158270u
#define DPNERR_BUFFERTOOSMALL 0x80158100u
#define M_ASYNC_OP_COMPLETE 0xFFFF0003u
#define M_CONNECT_COMPLETE  0xFFFF0005u
#define M_CREATE_PLAYER     0xFFFF0007u
#define M_DESTROY_PLAYER    0xFFFF0009u
#define M_ENUM_HOSTS_QUERY  0xFFFF000Au
#define M_ENUM_HOSTS_RESPONSE 0xFFFF000Bu
#define M_INDICATE_CONNECT  0xFFFF000Eu
#define M_RECEIVE           0xFFFF0011u
#define M_RETURN_BUFFER     0xFFFF0013u
#define M_SEND_COMPLETE     0xFFFF0014u
#define M_TERMINATE_SESSION 0xFFFF0016u
#define SERVER 1u
#define CLIENT 2u
#define SP_TCPIP "%7BEBFE7BA0-628D-11D2-AE0F-006097B01411%7D"
#define PORT 23456u

/* ---------------------------------------------------------------- guest data */
static uint32_t gmem(uint32_t n) { return A(hle_alloc(n)); }
static uint32_t gstr(const char *s)
{
    uint32_t v = gmem((uint32_t)strlen(s) + 1);
    memcpy(hle_ptr(v), s, strlen(s) + 1);
    return v;
}
static uint32_t gwstr(const char *s)
{
    size_t n = strlen(s);
    uint32_t v = gmem((uint32_t)(2 * n + 2));
    uint16_t *w = (uint16_t *)hle_ptr(v);
    for (size_t i = 0; i < n; i++) w[i] = (uint8_t)s[i];
    return v;
}
static void narrow(uint32_t wva, char *out, size_t cap)
{
    size_t i = 0;
    const uint16_t *w = (const uint16_t *)hle_ptr(wva);
    for (; w && w[i] && i + 1 < cap; i++) out[i] = (char)w[i];
    out[i] = 0;
}
static uint32_t gguid(uint32_t d1, uint16_t d2, uint16_t d3, const uint8_t *d4)
{
    uint32_t v = gmem(16);
    uint8_t *p = (uint8_t *)hle_ptr(v);
    memcpy(p, &d1, 4), memcpy(p + 4, &d2, 2), memcpy(p + 6, &d3, 2), memcpy(p + 8, d4, 8);
    return v;
}
static const uint8_t k_dp4[8] = {0xAE, 0xA7, 0x00, 0x60, 0x97, 0xB0, 0x14, 0x11};
static uint32_t clsid_client, clsid_server, clsid_address, clsid_peer, iid_client, iid_server, iid_address, app_guid;

static uint32_t create(uint32_t clsid, uint32_t iid, uint32_t *hr)
{
    uint32_t out = gmem(4);
    uint32_t a[5] = {clsid, 0, 1 /* CLSCTX_INPROC_SERVER */, iid, out};
    *hr = call("CoCreateInstance", 5, a);
    return MEM32(out);
}
static uint32_t url_addr(const char *url)
{
    uint32_t hr, addr = create(clsid_address, iid_address, &hr);
    ok("CoCreateInstance(Address)", hr == 0 && addr);
    uint32_t a[2] = {addr, gstr(url)};
    ok("BuildFromURLA", call("IDirectPlay8Address::BuildFromURLA", 2, a) == 0);
    return addr;
}
static void url_of(uint32_t addr, char *out, uint32_t cap)
{
    uint32_t buf = gmem(cap), size = gmem(4);
    MEM32(size) = cap;
    uint32_t a[3] = {addr, buf, size};
    out[0] = 0;
    if (call("IDirectPlay8Address::GetURLA", 3, a) == 0)
        memcpy(out, hle_ptr(buf), strlen((char *)hle_ptr(buf)) + 1);
}
static uint32_t release(const char *method, uint32_t obj) { return call(method, 1, &obj); }

/* ---------------------------------------------------------------- the game's handler */
typedef struct { uint32_t who, type, v[6]; char text[200]; } ev_t;
#define MAXEV 1024
static ev_t g_ev[MAXEV];
static int g_nev;
static uint32_t g_enum_reply, g_connect_reply;

static void copy_text(char *out, uint32_t va, uint32_t n)
{
    if (n > 60) n = 60;
    if (va && n) memcpy(out, hle_ptr(va), n);
    out[n] = 0;
}
/* HRESULT handler(context, type, message), under the machine like any guest code. */
static void handler(void)
{
    uint32_t who = A32(0), type = A32(1), m = A32(2), hr = DPN_OK;
    if (g_nev >= MAXEV) RET(DPN_OK, 3);
    ev_t *e = &g_ev[g_nev];
    memset(e, 0, sizeof *e);
    e->who = who, e->type = type;
    char tmp[160];
    switch (type) {
    case M_ENUM_HOSTS_QUERY:
        copy_text(e->text, MEM32(m + 12), MEM32(m + 16));
        e->v[0] = MEM32(m + 20);                               /* the most the reply may hold */
        MEM32(m + 24) = g_enum_reply, MEM32(m + 28) = 8, MEM32(m + 32) = 0x5151;   /* "welcome" */
        break;
    case M_ENUM_HOSTS_RESPONSE: {
        uint32_t d = MEM32(m + 12);
        char name[64], data[64];
        narrow(MEM32(d + 48), name, sizeof name);
        copy_text(data, MEM32(m + 16), MEM32(m + 20));
        url_of(MEM32(m + 4), tmp, sizeof tmp);
        snprintf(e->text, sizeof e->text, "%s|%s|%s", name, data, tmp);
        e->v[0] = MEM32(d + 44), e->v[1] = MEM32(d + 40), e->v[2] = MEM32(m + 24);
        e->v[3] = MEM32(d + 8);                                /* the instance's first word */
        break;
    }
    case M_INDICATE_CONNECT: {
        char data[64];
        copy_text(data, MEM32(m + 4), MEM32(m + 8));
        url_of(MEM32(m + 28), tmp, sizeof tmp);
        snprintf(e->text, sizeof e->text, "%s|%s", data, tmp);
        MEM32(m + 12) = g_connect_reply, MEM32(m + 16) = 9, MEM32(m + 20) = 0x6161;   /* "accepted" */
        MEM32(m + 24) = 0xC11E47;                              /* the player's context */
        break;
    }
    case M_CREATE_PLAYER:
        e->v[0] = MEM32(m + 4), e->v[1] = MEM32(m + 8);
        if (MEM32(m + 8) == 0xC11E47) MEM32(m + 8) = 0xC11E48;  /* the game may change it here */
        break;
    case M_CONNECT_COMPLETE:
        e->v[0] = MEM32(m + 12), e->v[1] = MEM32(m + 8);
        copy_text(e->text, MEM32(m + 16), MEM32(m + 20));
        break;
    case M_RECEIVE:
        e->v[0] = MEM32(m + 4), e->v[1] = MEM32(m + 8), e->v[2] = MEM32(m + 16), e->v[3] = MEM32(m + 20);
        copy_text(e->text, MEM32(m + 12), MEM32(m + 16));
        if (!strcmp(e->text, "keep")) hr = DPNSUCCESS_PENDING;   /* held until ReturnBuffer */
        break;
    case M_SEND_COMPLETE:
        e->v[0] = MEM32(m + 12), e->v[1] = MEM32(m + 8);
        break;
    case M_ASYNC_OP_COMPLETE:
        e->v[0] = MEM32(m + 12), e->v[1] = MEM32(m + 8), e->v[2] = MEM32(m + 4);
        break;
    case M_DESTROY_PLAYER:
        e->v[0] = MEM32(m + 4), e->v[1] = MEM32(m + 8), e->v[2] = MEM32(m + 12);
        break;
    case M_TERMINATE_SESSION:
        e->v[0] = MEM32(m + 4);
        break;
    case M_RETURN_BUFFER:
        e->v[0] = MEM32(m + 4), e->v[1] = MEM32(m + 8), e->v[2] = MEM32(m + 12);
        break;
    }
    g_nev++;
    RET(hr, 3);
}
static const win32hle_shim k_test_shims[] = {{"dplay8_selftest::handler", handler}, {NULL, NULL}};

static int mark(void)
{
    mach_enter();
    int n = g_nev;
    mach_leave();
    return n;
}
static int count_from(int from, uint32_t who, uint32_t type, const char *text)
{
    int n = 0;
    mach_enter();
    for (int i = from; i < g_nev; i++)
        if (g_ev[i].who == who && g_ev[i].type == type && (!text || strstr(g_ev[i].text, text))) n++;
    mach_leave();
    return n;
}
/* The first such event since `from`, waiting up to ms for it; NULL if none came. */
static ev_t *wait_ev(int from, uint32_t who, uint32_t type, const char *text, int ms)
{
    for (int t = 0;; t += 10) {
        ev_t *hit = NULL;
        mach_enter();
        for (int i = from; i < g_nev && !hit; i++)
            if (g_ev[i].who == who && g_ev[i].type == type && (!text || strstr(g_ev[i].text, text))) hit = &g_ev[i];
        mach_leave();
        if (hit || t >= ms) return hit;
        usleep(10000);
    }
}
static void settle(int ms) { usleep((useconds_t)ms * 1000); }

/* ---------------------------------------------------------------- calls */
static uint32_t app_desc(const char *name, uint32_t instance)
{
    uint32_t d = gmem(72);
    MEM32(d) = 72, MEM32(d + 4) = 1;                           /* DPNSESSION_CLIENT_SERVER */
    if (instance) memcpy(hle_ptr(d + 8), hle_ptr(instance), 16);
    memcpy(hle_ptr(d + 24), hle_ptr(app_guid), 16);
    MEM32(d + 40) = 8;
    if (name) MEM32(d + 48) = gwstr(name);
    return d;
}
static uint32_t buffers(const char *text)
{
    uint32_t b = gmem(8);
    MEM32(b) = (uint32_t)strlen(text), MEM32(b + 4) = gstr(text);
    return b;
}
static uint32_t client_new(uint32_t handler_va)
{
    uint32_t hr, c = create(clsid_client, iid_client, &hr);
    ok("CoCreateInstance(Client)", hr == 0 && c);
    uint32_t a[4] = {c, CLIENT, handler_va, 0};
    ok("Client::Initialize", call("IDirectPlay8Client::Initialize", 4, a) == 0);
    uint32_t info = gmem(24);
    MEM32(info) = 24, MEM32(info + 4) = 1 /* DPNINFO_NAME */, MEM32(info + 8) = gwstr("Mac tester");
    uint32_t si[5] = {c, info, 0, 0, 0x80000000u /* DPNSETCLIENTINFO_SYNC */};
    ok("Client::SetClientInfo", call("IDirectPlay8Client::SetClientInfo", 5, si) == 0);
    return c;
}
static void client_connect(uint32_t c)
{
    uint32_t host = url_addr("x-directplay:/provider=" SP_TCPIP ";hostname=127.0.0.1;port=23456");
    uint32_t h = gmem(4);
    uint32_t a[11] = {c, app_desc(NULL, 0), host, 0, 0, 0, gstr("let me in"), 10, 0xC0, h, 0};
    ok("Client::Connect pending", call("IDirectPlay8Client::Connect", 11, a) == DPNSUCCESS_PENDING && MEM32(h));
    release("IDirectPlay8Address::Release", host);
}

int main(void)
{
    recomp_host_init();
    win32hle_register(k_test_shims);
    const uint32_t handler_va = hle_resolve("dplay8_selftest::handler");
    mach_enter();
    clsid_client = gguid(0x743F1DC6, 0x5ABA, 0x429F, (const uint8_t[]){0x8B, 0xDF, 0xC5, 0x4D, 0x03, 0x25, 0x3D, 0xC2});
    clsid_server = gguid(0xDA825E1B, 0x6830, 0x43D7, (const uint8_t[]){0x83, 0x5D, 0x0B, 0x5A, 0xD8, 0x29, 0x56, 0xA2});
    clsid_address = gguid(0x934A9523, 0xA3CA, 0x4BC5, (const uint8_t[]){0xAD, 0xA0, 0xD6, 0xD9, 0x5D, 0x97, 0x94, 0x21});
    clsid_peer = gguid(0x286F484D, 0x375E, 0x4458, (const uint8_t[]){0xA2, 0x72, 0xB1, 0x38, 0xE2, 0xF8, 0x0A, 0x6A});
    iid_client = gguid(0x5102DACD, 0x241B, 0x11D3, k_dp4);
    iid_server = gguid(0x5102DACE, 0x241B, 0x11D3, k_dp4);
    iid_address = gguid(0x83783300, 0x4063, 0x4C8A, (const uint8_t[]){0x9D, 0xB3, 0x82, 0x83, 0x0A, 0x7F, 0xEB, 0x31});
    app_guid = gguid(0x12345678, 0x9ABC, 0xDEF0, (const uint8_t[]){1, 2, 3, 4, 5, 6, 7, 8});
    g_enum_reply = gstr("welcome");
    g_connect_reply = gstr("accepted");
    mach_leave();
    char text[256];
    uint32_t hr;

    /* ---- addresses */
    {
        const char *url = "x-directplay:/provider=" SP_TCPIP ";hostname=127.0.0.1;port=23456";
        uint32_t a = url_addr(url);
        url_of(a, text, sizeof text);
        ok("address: URL round trip", !strcmp(text, url));
        uint32_t buf = gmem(64), size = gmem(4), type = gmem(4);
        MEM32(size) = 64;
        uint32_t g[5] = {a, gwstr("port"), buf, size, type};
        ok("address: port", call("IDirectPlay8Address::GetComponentByName", 5, g) == 0 && MEM32(type) == 2 &&
                                MEM32(size) == 4 && MEM32(buf) == PORT);
        MEM32(size) = 64;
        uint32_t g2[5] = {a, gwstr("hostname"), buf, size, type};
        narrow(buf, text, sizeof text);
        ok("address: hostname", call("IDirectPlay8Address::GetComponentByName", 5, g2) == 0 && MEM32(type) == 1 &&
                                    (narrow(buf, text, sizeof text), !strcmp(text, "127.0.0.1")));
        MEM32(size) = 2;
        ok("address: too small", call("IDirectPlay8Address::GetComponentByName", 5, g2) == DPNERR_BUFFERTOOSMALL &&
                                     MEM32(size) == 20);
        uint32_t sp = gmem(16), gs[2] = {a, sp};
        ok("address: GetSP", call("IDirectPlay8Address::GetSP", 2, gs) == 0 && MEM32(sp) == 0xEBFE7BA0u);
        uint32_t n = gmem(4), gn[2] = {a, n};
        ok("address: 3 components", call("IDirectPlay8Address::GetNumComponents", 2, gn) == 0 && MEM32(n) == 3);
        ok("address: Release", release("IDirectPlay8Address::Release", a) == 0);
        create(clsid_peer, iid_client, &hr);
        ok("Peer: not offered", hr != 0);
    }

    /* ---- the server */
    uint32_t srv = create(clsid_server, iid_server, &hr);
    ok("CoCreateInstance(Server)", hr == 0 && srv);
    {
        uint32_t a[4] = {srv, SERVER, handler_va, 0};
        ok("Server::Initialize", call("IDirectPlay8Server::Initialize", 4, a) == 0);
        uint32_t caps = gmem(36), sp = gguid(0xEBFE7BA0, 0x628D, 0x11D2, (const uint8_t[]){0xAE, 0x0F, 0x00, 0x60, 0x97, 0xB0, 0x14, 0x11});
        MEM32(caps) = 36;
        uint32_t gc[4] = {srv, sp, caps, 0};
        ok("Server::GetSPCaps", call("IDirectPlay8Server::GetSPCaps", 4, gc) == 0 && MEM32(caps + 4) == 7 && MEM32(caps + 24) == 983);
        uint32_t info = gmem(24);
        MEM32(info) = 24, MEM32(info + 4) = 1, MEM32(info + 8) = gwstr("Test server");
        uint32_t si[5] = {srv, info, 0, 0, 0x80000000u};
        ok("Server::SetServerInfo", call("IDirectPlay8Server::SetServerInfo", 5, si) == 0);
        uint32_t dev = url_addr("x-directplay:/provider=" SP_TCPIP ";port=23456");
        uint32_t devs = gmem(4);
        MEM32(devs) = dev;
        int m0 = mark();
        uint32_t h[8] = {srv, app_desc("Mac test session", 0), devs, 1, 0, 0, 0x1234, 0};
        ok("Server::Host", call("IDirectPlay8Server::Host", 8, h) == 0);
        /* its own player, before Host returned, with the context Host was given */
        ok("Host: own player made at once", count_from(m0, SERVER, M_CREATE_PLAYER, NULL) == 1);
        release("IDirectPlay8Address::Release", dev);
    }
    uint32_t srv_dpnid = 0;
    {
        ev_t *e = wait_ev(0, SERVER, M_CREATE_PLAYER, NULL, 0);
        ok("Host: own player's context", e && e->v[1] == 0x1234);
        if (e) srv_dpnid = e->v[0];
    }

    /* ---- the client finds it: through DPNSVR's port (no port), then the game's */
    uint32_t cli = client_new(handler_va);
    uint32_t inst = 0;
    {
        int m0 = mark();
        uint32_t host = url_addr("x-directplay:/provider=" SP_TCPIP ";hostname=127.0.0.1");
        uint32_t h = gmem(4);
        uint32_t e[12] = {cli, app_desc(NULL, 0), host, 0, gstr("hello"), 5, 3, 300, 300, 0xE1, h, 0};
        ok("EnumHosts pending", call("IDirectPlay8Client::EnumHosts", 12, e) == DPNSUCCESS_PENDING && MEM32(h));
        ev_t *q = wait_ev(m0, SERVER, M_ENUM_HOSTS_QUERY, "hello", 3000);
        ok("EnumHosts: the server sees the query's data", q != NULL);
        ok("EnumHosts: reply room", q && q->v[0] > 100);
        ev_t *r = wait_ev(m0, CLIENT, M_ENUM_HOSTS_RESPONSE, "Mac test session|welcome|", 3000);
        ok("EnumHosts via DPNSVR: session found", r != NULL);
        if (r) printf("found: %s, players %u of %u\n", r->text, r->v[0], r->v[1]);
        ok("EnumHosts: from the game port", r && strstr(r->text, "hostname=127.0.0.1;port=23456"));
        ok("EnumHosts: players", r && r->v[0] == 1 && r->v[1] == 8);
        ok("EnumHosts: context", r && r->v[2] == 0xE1);
        if (r) inst = r->v[3];
        ev_t *done = wait_ev(m0, CLIENT, M_ASYNC_OP_COMPLETE, NULL, 3000);
        ok("EnumHosts: completes", done && done->v[0] == DPN_OK && done->v[1] == 0xE1 && done->v[2] == MEM32(h));
        ok("EnumHosts: the reply buffer returned", wait_ev(m0, SERVER, M_RETURN_BUFFER, NULL, 1000) != NULL);
        int answers = count_from(m0, CLIENT, M_ENUM_HOSTS_RESPONSE, NULL);
        ok("EnumHosts: one answer a round", answers >= 1 && answers <= 3);
        release("IDirectPlay8Address::Release", host);

        m0 = mark();
        host = url_addr("x-directplay:/provider=" SP_TCPIP ";hostname=127.0.0.1;port=23456");
        uint32_t s[12] = {cli, app_desc(NULL, 0), host, 0, 0, 0, 2, 200, 200, 0xE2, 0, 0x80000000u /* SYNC */};
        ok("EnumHosts sync", call("IDirectPlay8Client::EnumHosts", 12, s) == DPN_OK);
        ok("EnumHosts sync: found while it waited", count_from(m0, CLIENT, M_ENUM_HOSTS_RESPONSE, "Mac test session") >= 1);
        ok("EnumHosts sync: no completion message", count_from(m0, CLIENT, M_ASYNC_OP_COMPLETE, NULL) == 0);
        release("IDirectPlay8Address::Release", host);
    }
    ok("instance seen", inst != 0);

    /* ---- it joins */
    uint32_t cli_dpnid = 0;
    {
        int m0 = mark();
        client_connect(cli);
        ev_t *ic = wait_ev(m0, SERVER, M_INDICATE_CONNECT, "let me in", 5000);
        ok("Connect: the server is asked, with the connect data", ic != NULL);
        ok("Connect: the player's address", ic && strstr(ic->text, "hostname=127.0.0.1;port="));
        ev_t *cp = wait_ev(m0, SERVER, M_CREATE_PLAYER, NULL, 5000);
        ok("Connect: player made with the context", cp && cp->v[1] == 0xC11E47);
        if (cp) cli_dpnid = cp->v[0];
        ev_t *cc = wait_ev(m0, CLIENT, M_CONNECT_COMPLETE, NULL, 5000);
        ok("Connect: completes with the reply", cc && cc->v[0] == DPN_OK && cc->v[1] == 0xC0 && !strcmp(cc->text, "accepted"));
        ok("Connect: the reply buffer returned", wait_ev(m0, SERVER, M_RETURN_BUFFER, NULL, 1000) != NULL);
    }
    ok("client's DPNID", cli_dpnid != 0 && cli_dpnid != srv_dpnid);

    /* ---- messages */
    {
        int m0 = mark();
        uint32_t h = gmem(4);
        uint32_t s[7] = {cli, buffers("ping"), 1, 0, 0xA1, h, 8 /* GUARANTEED */};
        ok("Client::Send", call("IDirectPlay8Client::Send", 7, s) == DPNSUCCESS_PENDING);
        ev_t *r = wait_ev(m0, SERVER, M_RECEIVE, "ping", 3000);
        ok("server receives", r && r->v[0] == cli_dpnid && r->v[2] == 4);
        ok("server receive: the context CREATE_PLAYER set", r && r->v[1] == 0xC11E48);
        ok("client send completes", wait_ev(m0, CLIENT, M_SEND_COMPLETE, NULL, 3000) != NULL);

        uint32_t t[8] = {srv, cli_dpnid, buffers("pong"), 1, 0, 0xB1, h, 8};
        ok("Server::SendTo", call("IDirectPlay8Server::SendTo", 8, t) == DPNSUCCESS_PENDING);
        r = wait_ev(m0, CLIENT, M_RECEIVE, "pong", 3000);
        ok("client receives from the server", r && r->v[0] == srv_dpnid);
        ev_t *sc = wait_ev(m0, SERVER, M_SEND_COMPLETE, NULL, 3000);
        ok("server send completes", sc && sc->v[0] == DPN_OK && sc->v[1] == 0xB1);

        uint32_t all[8] = {srv, 0, buffers("all"), 1, 0, 0xB2, h, 8};
        ok("SendTo all", call("IDirectPlay8Server::SendTo", 8, all) == DPNSUCCESS_PENDING);
        ok("all: client", wait_ev(m0, CLIENT, M_RECEIVE, "all", 3000) != NULL);
        r = wait_ev(m0, SERVER, M_RECEIVE, "all", 3000);
        ok("all: the server's own copy", r && r->v[0] == srv_dpnid && r->v[1] == 0x1234);
        uint32_t nl[8] = {srv, 0, buffers("noloop"), 1, 0, 0xB3, h, 8 | 0x20 /* NOLOOPBACK */};
        ok("SendTo all, no loopback", call("IDirectPlay8Server::SendTo", 8, nl) == DPNSUCCESS_PENDING);
        ok("no loopback: client", wait_ev(m0, CLIENT, M_RECEIVE, "noloop", 3000) != NULL);
        settle(200);
        ok("no loopback: no own copy", count_from(m0, SERVER, M_RECEIVE, "noloop") == 0);
        uint32_t ss[8] = {srv, cli_dpnid, buffers("sync"), 1, 0, 0, 0, 8 | 0x80000000u};
        ok("SendTo sync", call("IDirectPlay8Server::SendTo", 8, ss) == DPN_OK);
        ok("sync: no completion message", count_from(m0, SERVER, M_SEND_COMPLETE, NULL) == 3);

        uint32_t k[7] = {cli, buffers("keep"), 1, 0, 0, h, 8 | 2 /* NOCOMPLETE */};
        call("IDirectPlay8Client::Send", 7, k);
        r = wait_ev(m0, SERVER, M_RECEIVE, "keep", 3000);
        ok("kept buffer", r != NULL);
        if (r) {
            uint32_t rb[3] = {srv, r->v[3], 0};
            ok("ReturnBuffer", call("IDirectPlay8Server::ReturnBuffer", 3, rb) == DPN_OK);
            ok("ReturnBuffer twice", call("IDirectPlay8Server::ReturnBuffer", 3, rb) == DPNERR_INVALIDHANDLE);
        }
        ok("NOCOMPLETE: no completion", count_from(m0, CLIENT, M_SEND_COMPLETE, NULL) == 1);
    }

    /* ---- what the session says of itself */
    {
        uint32_t buf = gmem(512), size = gmem(4);
        MEM32(size) = 512;
        uint32_t ci[5] = {srv, cli_dpnid, buf, size, 0};
        ok("Server::GetClientInfo", call("IDirectPlay8Server::GetClientInfo", 5, ci) == 0 &&
                                        (narrow(MEM32(buf + 8), text, sizeof text), !strcmp(text, "Mac tester")));
        /* Dungeon Siege asks without a buffer who is a client. Microsoft's DirectPlay says that the server's own player is
         * none; a host told otherwise took itself for one of its remote players and threw the others out. */
        MEM32(size) = 0;
        uint32_t who[5] = {srv, cli_dpnid, 0, size, 0};
        ok("Server::GetClientInfo: a client, no buffer", call("IDirectPlay8Server::GetClientInfo", 5, who) == 0x80158100 && MEM32(size) > 0);
        MEM32(size) = 0;
        who[1] = srv_dpnid;
        ok("Server::GetClientInfo: its own player is no client", call("IDirectPlay8Server::GetClientInfo", 5, who) == 0x80158420);
        MEM32(size) = 512;
        uint32_t out = gmem(4), ca[4] = {srv, cli_dpnid, out, 0};
        ok("Server::GetClientAddress", call("IDirectPlay8Server::GetClientAddress", 4, ca) == 0 && MEM32(out));
        url_of(MEM32(out), text, sizeof text);
        ok("client address", strstr(text, "hostname=127.0.0.1;port=") != NULL);
        release("IDirectPlay8Address::Release", MEM32(out));
        uint32_t pc[4] = {srv, cli_dpnid, out, 0};
        ok("Server::GetPlayerContext", call("IDirectPlay8Server::GetPlayerContext", 4, pc) == 0 && MEM32(out) == 0xC11E48);
        uint32_t ids = gmem(64), n = gmem(4);
        MEM32(n) = 16;
        uint32_t ep[4] = {srv, ids, n, 1 /* DPNENUM_PLAYERS */};
        ok("EnumPlayersAndGroups", call("IDirectPlay8Server::EnumPlayersAndGroups", 4, ep) == 0 && MEM32(n) == 2);
        MEM32(size) = 512;
        uint32_t si[4] = {cli, buf, size, 0};
        ok("Client::GetServerInfo", call("IDirectPlay8Client::GetServerInfo", 4, si) == 0 &&
                                        (narrow(MEM32(buf + 8), text, sizeof text), !strcmp(text, "Test server")));
        MEM32(size) = 0;
        uint32_t ad[4] = {cli, buf, size, 0};
        ok("Client::GetApplicationDesc size", call("IDirectPlay8Client::GetApplicationDesc", 4, ad) == DPNERR_BUFFERTOOSMALL && MEM32(size) > 72);
        ok("Client::GetApplicationDesc", call("IDirectPlay8Client::GetApplicationDesc", 4, ad) == 0 &&
                                             (narrow(MEM32(buf + 48), text, sizeof text), !strcmp(text, "Mac test session")) &&
                                             MEM32(buf + 40) == 8 && MEM32(buf + 8) == inst);
        uint32_t sa[3] = {cli, out, 0};
        ok("Client::GetServerAddress", call("IDirectPlay8Client::GetServerAddress", 3, sa) == 0 && MEM32(out));
        url_of(MEM32(out), text, sizeof text);
        ok("server address", strstr(text, "port=23456") != NULL);
        release("IDirectPlay8Address::Release", MEM32(out));
        uint32_t info = gmem(92);
        MEM32(info) = 92;
        uint32_t gi[3] = {cli, info, 0};
        ok("Client::GetConnectionInfo", call("IDirectPlay8Client::GetConnectionInfo", 3, gi) == 0);
    }

    /* ---- the client leaves, joins again; the server closes */
    {
        int m0 = mark();
        uint32_t c[2] = {cli, 0};
        ok("Client::Close", call("IDirectPlay8Client::Close", 2, c) == 0);
        ev_t *d = wait_ev(m0, SERVER, M_DESTROY_PLAYER, NULL, 5000);
        ok("leave: the server destroys the player", d && d->v[0] == cli_dpnid && d->v[1] == 0xC11E48 && d->v[2] == 1);
        ok("leave: no TERMINATE_SESSION for one's own Close", count_from(m0, CLIENT, M_TERMINATE_SESSION, NULL) == 0);

        uint32_t a[4] = {cli, CLIENT, handler_va, 0};
        ok("Client::Initialize again", call("IDirectPlay8Client::Initialize", 4, a) == 0);
        m0 = mark();
        client_connect(cli);
        ev_t *cc = wait_ev(m0, CLIENT, M_CONNECT_COMPLETE, NULL, 5000);
        ok("join again", cc && cc->v[0] == DPN_OK);
        ev_t *cp = wait_ev(m0, SERVER, M_CREATE_PLAYER, NULL, 1000);
        uint32_t again = cp ? cp->v[0] : 0;

        m0 = mark();
        uint32_t s[2] = {srv, 0};
        ok("Server::Close", call("IDirectPlay8Server::Close", 2, s) == 0);
        ok("server close: client player destroyed", count_from(m0, SERVER, M_DESTROY_PLAYER, NULL) >= 1);
        d = wait_ev(m0, SERVER, M_DESTROY_PLAYER, NULL, 0);
        ok("server close: the client first", d && d->v[0] == again);
        int own = 0;
        mach_enter();
        for (int i = m0; i < g_nev; i++)
            if (g_ev[i].who == SERVER && g_ev[i].type == M_DESTROY_PLAYER && g_ev[i].v[0] == srv_dpnid) own = 1;
        mach_leave();
        ok("server close: its own player last", own);
        ev_t *t = wait_ev(m0, CLIENT, M_TERMINATE_SESSION, NULL, 5000);
        ok("server close: the client hears the session end", t && t->v[0] == DPNERR_HOSTTERMINATEDSESSION);
        uint32_t c2[2] = {cli, 0};
        ok("Client::Close after", call("IDirectPlay8Client::Close", 2, c2) == 0);
        int quiet = mark();
        settle(300);
        ok("closed: nothing more", mark() == quiet);
    }
    ok("Release server", release("IDirectPlay8Server::Release", srv) == 0);
    ok("Release client", release("IDirectPlay8Client::Release", cli) == 0);

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
