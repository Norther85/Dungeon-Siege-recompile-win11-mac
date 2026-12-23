/*
 * probe.c - what a DS_PROBES build logs (the Mac and the Windows build
 * alike, so a log from each can be laid side by side) (ds_probe.h names the functions
 * and calls ds_probe on their entry): how RPCs are routed, life states as
 * they are read, transferred and set, damage, Skrit and job timers, world
 * messages and job requests. Each kind logs its first calls in full and
 * counts the rest; ds_probe_report (the host's watch thread, every few
 * seconds) prints the counts that moved and the world clock.
 *
 * A probe runs on the guest's thread with the machine held, before the
 * function has done anything, and reads only what the function itself is
 * about to read. Caller VAs name the lifted function that made the call;
 * the exe's export table names most of them.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
/* the Windows build: native32, the guest's memory flat in the 32-bit host */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "native32.h"
static int probe_readable(uint32_t va, uint32_t n) { return va && !IsBadReadPtr((const void *)(uintptr_t)va, n); }
static const void *probe_host(uint32_t va) { return (const void *)(uintptr_t)va; }
#else
#include "win32hle.h"
#include "ds_mac.h"
static int probe_readable(uint32_t va, uint32_t n) { return ds_vm_accessible(va, n, 0); }
static const void *probe_host(uint32_t va) { return hle_ptr(va); }
#endif

/* The log: stderr on the Mac; on Windows (a GUI process) probe.log beside
 * the exe, flushed by the report thread. */
static FILE *g_log;
static FILE *probe_log(void) {
    if (g_log) return g_log;
#ifdef _WIN32
    char path[MAX_PATH + 16];
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    while (n && path[n - 1] != '\\' && path[n - 1] != '/') n--;
    strcpy(path + n, "probe.log");
    g_log = fopen(path, "w");
#endif
    if (!g_log) g_log = stderr;
    return g_log;
}
#define LOG(...) fprintf(probe_log(), __VA_ARGS__)

#define ARG(i) MEM32(g_esp + 4u + 4u * (uint32_t)(i))

static float f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

enum {
    P_DECIDE, P_SEND, P_SETLS, P_SSETLS, P_XFERLS, P_FROMSTR, P_GETLS, P_GETLS0,
    P_MELEE, P_DAMAGE, P_CTIMER, P_CFTIMER, P_ONTIMER, P_ONTIMEEXEC,
    P_SSEND, P_SSENDDELAYED, P_SDOJOB, P_JOBTIMER, P_JOBINIT,
    P_PARTICLE, P_CALCDMG, P_FXVOLUME, P_HITREQ, P_HITPROC, P_INREACH, P_CANHIT,
    P_STARTCHORE, P_ANIMBIT, P_ANIMBITSET, P_SKTIMER, P_ENTERSTATE, P_POLL,
    P_POST, P_MDDELAYED, P_MDUPDATE, P_MDSEND, P_MDDELIVER, P_DEFER, P_ONWM, P_ONGOMSG, P_FUBI, P_N
};
static const char *const g_pname[P_N] = {
    "rpc decisions", "rpc sends", "SetLifeState", "SSetLifeState", "life_state transfers",
    "FromString(life state)", "GetLifeState", "GetLifeState answering 0", "DamageGoMelee",
    "damage", "Skrit CreateTimer", "Skrit CreateFrameTimer", "Skrit OnTimer",
    "OnTimeExecute", "message SSend", "message SSendDelayed", "SDoJob", "Job SetTimer", "OnJobInit",
    "DamageGoParticle", "CalculateDamage", "effect volume damage", "RequestProcessHitEngaged",
    "melee hit processed", "reach check", "CanHit", "OnStartChore", "AnimEventBitTest", "AnimEventBitTest hit",
    "Skrit CreateTimer(id, s)", "Skrit OnEnterState", "Skrit OnTransitionPoll",
    "PostWorldMessage", "dispatch queued", "dispatch update", "dispatch send", "dispatch send from queue",
    "queue hold check", "Skrit OnWorldMessage", "Skrit OnGoHandleMessage", "Skrit calls into the game"
};

/* --- float arguments: count, min, max and mean per report period --- */
enum { S_FRAME, S_FRAMEREAL, S_WTSTEP, S_FXDELTA, S_FXREAL, S_EFFECT, S_CHOREUPD, S_GOUPD, S_SKUPD, S_SKTIMER, S_QUEUE, S_N };
static const char *const g_sname[S_N] = {
    "frame delta", "frame real delta", "WorldTime step", "WorldFx delta", "WorldFx real delta",
    "effect step", "chore OnUpdate", "OnGoUpdate", "Skrit object update", "Skrit timer seconds",
    "message queue size at update"
};
static struct { uint32_t n; float mn, mx; double sum; } g_fstat[S_N];
static void fstat_add(int i, float v) {
    if (!g_fstat[i].n || v < g_fstat[i].mn) g_fstat[i].mn = v;
    if (!g_fstat[i].n || v > g_fstat[i].mx) g_fstat[i].mx = v;
    g_fstat[i].sum += v, g_fstat[i].n++;
}
static uint32_t g_chore_hist[64], g_animbit_hist[32];

/* world messages by event: posted, delivered from the queue, seen by Skrit */
enum { H_POST, H_DELIVER, H_SEND, H_ONWM, H_ONGOMSG, H_N };
static const char *const g_hname[H_N] = {
    "posted (PostWorldMessage)", "delivered from the queue", "sent (all dispatch sends)",
    "reached a job Skrit (OnWorldMessage)", "reached a Go Skrit (OnGoHandleMessage)"
};
static struct { uint32_t ev, n; } g_evh[H_N][160];
static void evcount(int h, uint32_t ev) {
    for (int i = 0; i < 160; i++) {
        if (g_evh[h][i].n && g_evh[h][i].ev == ev) { g_evh[h][i].n++; return; }
        if (!g_evh[h][i].n) { g_evh[h][i].ev = ev; g_evh[h][i].n = 1; return; }
    }
}
/* the game functions Skrit calls, through FuBi's four call stubs */
static volatile uint32_t g_count[P_N];
static struct { uint32_t fn, n; uint8_t stub; } g_fubi[1024];
static void fubi_call(uint32_t fn, uint8_t stub) {
    g_count[P_FUBI]++;
    for (int i = 0; i < 1024; i++) {
        if (g_fubi[i].n && g_fubi[i].fn == fn) { g_fubi[i].n++; return; }
        if (!g_fubi[i].n) {
            g_fubi[i].fn = fn, g_fubi[i].stub = stub, g_fubi[i].n = 1;
            LOG("[probe] Skrit calls sub_%08X for the first time (stub %c)\n", fn, stub);
            return;
        }
    }
}
static double f64at(uint32_t a) {
    uint64_t u = (uint64_t)MEM32(a) | (uint64_t)MEM32(a + 4u) << 32;
    double d;
    memcpy(&d, &u, 8);
    return d;
}
static double world_now(void) {
    uint32_t wt = MEM32(0x007A05CCu);
    return wt ? f64at(wt + 0x10u) : -1.0;
}
static volatile uint32_t g_count[P_N], g_shown[P_N];

/* the first n of a kind are logged in full */
static int first(int p, uint32_t n) { return g_count[p]++ < n; }

/* --- RPC routing: each (RPC function, destination, outcome) once --- */
typedef struct { uint32_t caller, dest; uint8_t kind, out; uint32_t n; } route_t;
static route_t g_route[2048];
static int g_nroute;

static const char *outcome_name(int out, uint32_t dest) {
    if (!out) return "runs here";
    return dest ? "SENT ONLY - not run on this machine" : "sent to all, runs here too";
}
/* sub_0045472E's answer for dest, without its side effect (it clears the
 * thread's "inside an RPC" byte at TLS+0xB89) */
static int rpc_would_send(uint32_t dest, int *flag_out) {
    uint32_t arr = MEM32(g_fs_base + 0x2Cu), idx = MEM32(0x007A6394u);
    uint32_t blk = arr ? MEM32(arr + 4u * idx) : 0;
    int flag = blk ? MEM8(blk + 0xB89u) : -1;
    *flag_out = flag;
    if (flag > 0) return 0;
    if (dest == MEM32(MEM32(0x007A0160u))) return 0;
    if (dest == MEM32(MEM32(0x007A015Cu)) && MEM32(0x00768C24u) == 0xFFFFFFFDu) return 0;
    return 1;
}
static void route(uint8_t kind, uint32_t caller, uint32_t dest, uint8_t out, int flag) {
    for (int i = 0; i < g_nroute; i++)
        if (g_route[i].kind == kind && g_route[i].caller == caller && g_route[i].dest == dest && g_route[i].out == out) {
            g_route[i].n++;
            return;
        }
    if (g_nroute < (int)(sizeof g_route / sizeof g_route[0])) {
        route_t *r = &g_route[g_nroute++];
        r->kind = kind, r->caller = caller, r->dest = dest, r->out = out, r->n = 1;
    }
    if (kind == 0)
        LOG("[probe] rpc from sub_%08X to %d: %s (TLS flag %d)\n", caller, (int)dest, outcome_name(out, dest), flag);
    else
        LOG("[probe] rpc send from sub_%08X to %d\n", caller, (int)dest);
}

/* --- life_state as the template is transferred --- */
static uint32_t g_ls_dst;        /* where the last "life_state" transfer writes */
static int g_ls_parsed;          /* FromString was called for it */
static void ls_flush(void) {
    if (!g_ls_dst) return;
    if (first(P_XFERLS, 40))
        LOG("[probe]   -> life_state now %u%s\n", MEM32(g_ls_dst),
                g_ls_parsed ? "" : " (no FromString: key missing or empty, the default kept)");
    g_ls_dst = 0, g_ls_parsed = 0;
}

/* --- GetLifeState answers --- */
static uint32_t g_ls_hist[16];
static uint32_t g_zero_go[80];
static int g_nzero_go;
static struct { uint32_t caller, zero, nonzero; } g_ls_by[96];   /* who asks, and what it hears */
static int g_nls_by;
static void ls_asked(uint32_t caller, int zero) {
    for (int i = 0; i < g_nls_by; i++)
        if (g_ls_by[i].caller == caller) { if (zero) g_ls_by[i].zero++; else g_ls_by[i].nonzero++; return; }
    if (g_nls_by < 96) { g_ls_by[g_nls_by].caller = caller; g_ls_by[g_nls_by].zero = zero != 0; g_ls_by[g_nls_by].nonzero = !zero; g_nls_by++; }
}

/* a Skrit object's script name: Object+8 -> compiled script, its +4 a gpbstring */
static const char *skrit_name(uint32_t obj, char *buf, size_t n) {
    snprintf(buf, n, "?");
    uint32_t impl = obj && probe_readable(obj + 8u, 4) ? MEM32(obj + 8u) : 0;
    if (!impl || !probe_readable(impl + 4u, 8)) return buf;
    for (int k = 0; k < 2; k++) {
        uint32_t p = MEM32(impl + 4u + 4u * (uint32_t)k);
        if (p && probe_readable(p, 4)) {
            const unsigned char *c = (const unsigned char *)probe_host(p);
            size_t i = 0;
            while (i + 1 < n && c[i] >= 32 && c[i] < 127 && probe_readable(p + (uint32_t)i + 1u, 1)) { buf[i] = (char)c[i]; i++; }
            if (i >= 3 && c[i] == 0) { buf[i] = 0; return buf; }
        }
    }
    snprintf(buf, n, "?");
    return buf;
}

void ds_probe_report(int routes);
#ifdef _WIN32
static DWORD WINAPI probe_reporter(LPVOID unused) {
    (void)unused;
    for (unsigned tick = 1;; tick++) {
        Sleep(200);
        if (tick % 25 == 0) ds_probe_report(tick % 150 == 0);
        fflush(probe_log());
    }
}
#endif

void ds_probe(uint32_t va, uint32_t caller) {
#ifdef _WIN32
    static volatile LONG started;
    if (!started && InterlockedExchange(&started, 1) == 0) {
        LOG("[probe] Windows build, log started\n");
        CreateThread(NULL, 0, probe_reporter, NULL, 0, NULL);
    }
#endif
    switch (va) {
    case 0x00451666u: {                                 /* ShouldSend(dest, spec) */
        uint32_t dest = ARG(0);
        int flag, out = rpc_would_send(dest, &flag);
        g_count[P_DECIDE]++;
        route(0, caller, dest, (uint8_t)out, flag);
        break;
    }
    case 0x0045161Du:                                   /* send(spec, args, this, dest) */
        g_count[P_SEND]++;
        route(1, caller, ARG(3), 1, 0);
        break;
    case 0x00531726u: {                                 /* GoAspect::SetLifeState(ls) */
        uint32_t asp = g_ecx;
        if (first(P_SETLS, 300))
            LOG("[probe] SetLifeState aspect %08X (go %08X): %u -> %u, from sub_%08X\n",
                    asp, MEM32(asp + 4u), MEM32(asp + 0x60u), ARG(0), caller);
        break;
    }
    case 0x0053161Fu:                                   /* GoAspect::SSetLifeState(ls, bool) */
        if (first(P_SSETLS, 100))
            LOG("[probe] SSetLifeState aspect %08X: %u (flag %u), from sub_%08X\n",
                    g_ecx, ARG(0), ARG(1) & 0xFFu, caller);
        break;
    case 0x00535A56u: {                                 /* XferEnum(mode, key, &value, &default, n) */
        ls_flush();
        uint32_t key = ARG(1);
        if (key == 0x007833D4u) {                       /* "life_state" */
            uint32_t pc = g_ecx;
            g_ls_dst = ARG(2), g_ls_parsed = 0;
            if (g_count[P_XFERLS] < 40)
                LOG("[probe] life_state transfer: aspect value at %08X, default %u, persist saving %u loading %u, from sub_%08X\n",
                        g_ls_dst, MEM32(ARG(3)), MEM32(pc + 4u) != 0, MEM32(pc + 8u) != 0, caller);
        }
        break;
    }
    case 0x005359D1u:                                   /* the float transfer after it */
        ls_flush();
        break;
    case 0x0051F1A7u: {                                 /* FromString(str, &value) */
        uint32_t s = ARG(0);
        if (g_ls_dst && ARG(1) == g_ls_dst) {
            char buf[64] = "?";
            if (s && probe_readable(s, 1)) { strncpy(buf, (const char *)probe_host(s), sizeof buf - 1); buf[sizeof buf - 1] = 0; }
            g_ls_parsed = 1;
            if (first(P_FROMSTR, 40)) LOG("[probe]   FromString(\"%s\")\n", buf);
        }
        break;
    }
    case 0x005AEE66u: {                                 /* Go::GetLifeState */
        uint32_t go = g_ecx, asp = MEM32(go + 4u), st = asp ? MEM32(asp + 0x60u) : 0;
        g_count[P_GETLS]++;
        g_ls_hist[st < 16 ? st : 15]++;
        ls_asked(caller, !st);
        if (!st) {
            g_count[P_GETLS0]++;
            int seen = 0;
            for (int i = 0; i < g_nzero_go; i++) seen |= g_zero_go[i] == go;
            if (!seen && g_nzero_go < 80) {
                g_zero_go[g_nzero_go++] = go;
                LOG("[probe] GetLifeState go %08X aspect %08X answers 0, asked by sub_%08X\n", go, asp, caller);
            }
        }
        break;
    }
    case 0x005A8DCAu:                                   /* Rules::DamageGoMelee(attacker, weapon, victim) */
        if (first(P_MELEE, 60))
            LOG("[probe] DamageGoMelee attacker %08X weapon %08X victim %08X, from sub_%08X\n",
                    ARG(0), ARG(1), ARG(2), caller);
        break;
    case 0x005A97B8u:                                   /* the damage itself */
        if (first(P_DAMAGE, 60))
            LOG("[probe] damage this %08X args %08X %08X %08X %08X(%g) %08X(%g) %08X, from sub_%08X\n",
                    g_ecx, ARG(0), ARG(1), ARG(2), ARG(3), f32(ARG(3)), ARG(4), f32(ARG(4)), ARG(5), caller);
        break;
    case 0x00467FD0u:                                   /* Skrit::Object::CreateTimer(float) */
        if (first(P_CTIMER, 30))
            LOG("[probe] Skrit CreateTimer obj %08X in %g s, from sub_%08X\n", g_ecx, f32(ARG(0)), caller);
        break;
    case 0x00467FFBu:                                   /* Skrit::Object::CreateFrameTimer(int) */
        if (first(P_CFTIMER, 20))
            LOG("[probe] Skrit CreateFrameTimer obj %08X in %d frames\n", g_ecx, (int)ARG(0));
        break;
    case 0x004664F7u:                                   /* FuBiEvent::OnTimer(obj, id, float) */
        if (first(P_ONTIMER, 30))
            LOG("[probe] Skrit OnTimer obj %08X id %d (%g)\n", ARG(0), (int)ARG(1), f32(ARG(2)));
        break;
    case 0x005F996Bu:                                   /* FuBiEvent::OnTimeExecute */
        if (first(P_ONTIMEEXEC, 10)) LOG("[probe] OnTimeExecute\n");
        break;
    case 0x0055C708u: {                                 /* MessageDispatch::SSend(msg&, flags) */
        uint32_t m = ARG(0);
        if (first(P_SSEND, 80))
            LOG("[probe] SSend msg event %08X from %08X to %08X words %08X %08X %08X, flags %X, from sub_%08X\n",
                    MEM32(m), MEM32(m + 4u), MEM32(m + 8u), MEM32(m + 12u), MEM32(m + 16u), MEM32(m + 20u), ARG(1), caller);
        break;
    }
    case 0x00473FB7u: {                                 /* MessageDispatch::SSendDelayed(msg&, flags) */
        uint32_t m = ARG(0);
        if (first(P_SSENDDELAYED, 60))
            LOG("[probe] SSendDelayed msg event %08X from %08X to %08X words %08X %08X(%g) %08X(%g), flags %X, from sub_%08X\n",
                    MEM32(m), MEM32(m + 4u), MEM32(m + 8u), MEM32(m + 12u), MEM32(m + 16u), f32(MEM32(m + 16u)),
                    MEM32(m + 20u), f32(MEM32(m + 20u)), ARG(1), caller);
        break;
    }
    case 0x005D281Fu: {                                 /* GoMind::SDoJob(JobReq const&) */
        uint32_t r = ARG(0);
        if (first(P_SDOJOB, 60))
            LOG("[probe] SDoJob mind %08X req %08X %08X %08X %08X %08X %08X, from sub_%08X\n",
                    g_ecx, MEM32(r), MEM32(r + 4u), MEM32(r + 8u), MEM32(r + 12u), MEM32(r + 16u), MEM32(r + 20u), caller);
        break;
    }
    case 0x005EE138u:                                   /* Job::SetTimer(float) */
        if (first(P_JOBTIMER, 40))
            LOG("[probe] Job SetTimer job %08X in %g s, from sub_%08X\n", g_ecx, f32(ARG(0)), caller);
        break;
    case 0x005ED85Fu:                                   /* FuBiEvent::OnJobInit(obj, job) */
        if (first(P_JOBINIT, 30)) LOG("[probe] OnJobInit obj %08X job %08X\n", ARG(0), ARG(1));
        break;
    case 0x004799B1u:                                   /* per-frame update(delta, real delta, ...) */
        fstat_add(S_FRAME, f32(ARG(0))), fstat_add(S_FRAMEREAL, f32(ARG(1)));
        break;
    case 0x0057470Du:                                   /* WorldTime::Update(step) */
        fstat_add(S_WTSTEP, f32(ARG(0)));
        break;
    case 0x00578B89u:                                   /* WorldFx update(delta, real delta) */
        fstat_add(S_FXDELTA, f32(ARG(0))), fstat_add(S_FXREAL, f32(ARG(1)));
        break;
    case 0x006A21A1u: {                                 /* effect update(step, real step) */
        static uint32_t shown;
        uint32_t fx = g_ecx;
        fstat_add(S_EFFECT, f32(ARG(0)));
        if (shown < 12 && f32(ARG(0)) > 0.0f) {
            shown++;
            LOG("[probe] effect %08X step %g real %g | time scale %g, max step %g, age %g, duration %g, remaining %g\n",
                    fx, f32(ARG(0)), f32(ARG(1)), f32(MEM32(fx + 0x1B4u)), f32(MEM32(fx + 0x1DCu)),
                    f32(MEM32(fx + 0x1C0u)), f32(MEM32(fx + 0x1BCu)), f32(MEM32(fx + 0x1B8u)));
        }
        break;
    }
    case 0x00579B2Du: {                                 /* damage in an effect's volume */
        uint32_t fx = g_ebx;                            /* the effect, in the caller's ebx */
        if (first(P_FXVOLUME, 40))
            LOG("[probe] effect volume damage min %g max %g scale %g fire %u source %08X | caller ebx %08X: scaled step %g, time scale %g, min %g, max %g, from sub_%08X\n",
                    f32(ARG(3)), f32(ARG(4)), f32(ARG(6)), ARG(7) & 0xFFu, ARG(9), fx,
                    f32(MEM32(fx + 0x1C4u)), f32(MEM32(fx + 0x1B4u)), f32(MEM32(fx + 0x2ACu)), f32(MEM32(fx + 0x2B0u)), caller);
        break;
    }
    case 0x005A9593u:                                   /* Rules::DamageGoParticle */
        if (first(P_PARTICLE, 40))
            LOG("[probe] DamageGoParticle victim %08X attacker %08X weapon %08X min %g max %g scale %g flags %u %u %u, from sub_%08X\n",
                    ARG(0), ARG(1), ARG(2), f32(ARG(3)), f32(ARG(4)), f32(ARG(5)), ARG(6) & 0xFFu, ARG(7) & 0xFFu, ARG(8) & 0xFFu, caller);
        break;
    case 0x005A869Eu:                                   /* Rules::CalculateDamage */
        if (first(P_CALCDMG, 40))
            LOG("[probe] CalculateDamage attacker %08X weapon %08X victim %08X min %g max %g defense %g magic %u, from sub_%08X\n",
                    ARG(0), ARG(1), ARG(2), f32(ARG(3)), f32(ARG(4)), f32(ARG(5)), ARG(6) & 0xFFu, caller);
        break;
    case 0x0049C074u:                                   /* GoMind::RequestProcessHitEngaged */
        if (first(P_HITREQ, 40))
            LOG("[probe] RequestProcessHitEngaged mind %08X (go %08X), from sub_%08X\n", g_ecx, MEM32(g_ecx + 4u), caller);
        break;
    case 0x005D7BB4u:                                   /* process the requested hit */
        if (first(P_HITPROC, 40)) LOG("[probe] melee hit processed, mind %08X\n", g_ecx);
        break;
    case 0x005D683Au:                                   /* is the target in reach */
        if (first(P_INREACH, 20)) LOG("[probe] reach check mind %08X target %08X weapon %08X, from sub_%08X\n", g_ecx, ARG(0), ARG(1), caller);
        break;
    case 0x005A806Eu:                                   /* Rules::CanHit */
        if (first(P_CANHIT, 40))
            LOG("[probe] CanHit %08X %08X %08X %08X, from sub_%08X\n", ARG(0), ARG(1), ARG(2), ARG(3), caller);
        break;
    case 0x006A038Fu: {                                 /* OnStartChore(HObject, chore, stance) */
        uint32_t c = ARG(1);
        g_chore_hist[c < 64 ? c : 63]++;
        if (first(P_STARTCHORE, 60))
            LOG("[probe] OnStartChore skrit %08X chore %u stance %u, from sub_%08X\n", ARG(0), c, ARG(2), caller);
        break;
    }
    case 0x006A0336u:                                   /* chore skrit OnUpdate(HObject, float) */
        fstat_add(S_CHOREUPD, f32(ARG(1)));
        break;
    case 0x00698E52u: {                                 /* AnimEventBitTest(bits, event) */
        uint32_t bits = ARG(0), ev = ARG(1);
        g_count[P_ANIMBIT]++;
        if (ev < 32 && (bits >> ev & 1u)) {
            g_animbit_hist[ev]++;
            if (first(P_ANIMBITSET, 40))
                LOG("[probe] anim event %u fired (bits %08X), tested by sub_%08X\n", ev, bits, caller);
        }
        break;
    }
    case 0x005AE350u:                                   /* OnGoUpdate(obj, float) */
        fstat_add(S_GOUPD, f32(ARG(1)));
        break;
    case 0x00467DAAu:                                   /* Skrit::Object::Update(delta, new frame) */
        fstat_add(S_SKUPD, f32(ARG(0)));
        break;
    case 0x00467FE8u: {                                 /* Skrit::Object::CreateTimer(id, seconds) */
        char nm[96];
        fstat_add(S_SKTIMER, f32(ARG(1)));
        if (first(P_SKTIMER, 60))
            LOG("[probe] Skrit CreateTimer %s (obj %08X) id %d in %g s, state %d\n",
                    skrit_name(g_ecx, nm, sizeof nm), g_ecx, (int)ARG(0), f32(ARG(1)), (int)MEM32(g_ecx + 0x20u));
        break;
    }
    case 0x004663ECu: {                                 /* OnEnterState(obj) */
        char nm[96];
        uint32_t o = ARG(0);
        if (first(P_ENTERSTATE, 200))
            LOG("[probe] Skrit enters state %d: %s (obj %08X), poll %g\n",
                    (int)MEM32(o + 0x20u), skrit_name(o, nm, sizeof nm), o, f32(MEM32(o + 0x2Cu)));
        break;
    }
    case 0x0058B944u: case 0x0058B971u:                 /* PostWorldMessage(event, from, to[, data], delay) */
    case 0x0058BA29u: case 0x0058BA56u:                 /* PostWorldMessage(event, from, scid[, data], delay) */
    case 0x0058BA80u: case 0x0058BAADu: {               /* SPostWorldMessage(event, from, scid[, data], delay) */
        int data = va == 0x0058B944u || va == 0x0058BA29u || va == 0x0058BA80u;
        evcount(H_POST, ARG(0));
        if (first(P_POST, 80))
            LOG("[probe] PostWorldMessage%s event %u from %08X to %08X data %08X delay %g at %.4f, from sub_%08X\n",
                    va >= 0x0058BA29u ? " (scid)" : "", ARG(0), ARG(1), ARG(2), data ? ARG(3) : 0u,
                    f32(ARG(data ? 4 : 3)), world_now(), caller);
        break;
    }
    case 0x0055CBD4u: {                                 /* MessageDispatch::SendDelayed(msg&, flags) */
        uint32_t m = ARG(0);
        if (first(P_MDDELAYED, 60))
            LOG("[probe] dispatch queues event %u to %08X for %.4f (now %.4f), flags %X, queue %u, from sub_%08X\n",
                    MEM32(m), MEM32(m + 8u), f64at(m + 0x10u), world_now(), ARG(1), MEM32(g_ecx + 0x24u), caller);
        break;
    }
    case 0x0055C104u:                                   /* MessageDispatch::Update(flag) */
        g_count[P_MDUPDATE]++;
        fstat_add(S_QUEUE, (float)MEM32(g_ecx + 0x24u));
        break;
    case 0x0055C89Fu: {                                 /* MessageDispatch::Send(msg&, flags) */
        uint32_t m = ARG(0);
        g_count[P_MDSEND]++;
        evcount(H_SEND, MEM32(m));
        if (caller == 0x0055C104u) {
            evcount(H_DELIVER, MEM32(m));
            if (first(P_MDDELIVER, 60))
                LOG("[probe] dispatch delivers queued event %u to %08X (due %.4f, now %.4f)\n",
                        MEM32(m), MEM32(m + 8u), f64at(m + 0x10u), world_now());
        }
        break;
    }
    case 0x005451FFu:                                   /* GoDb: is the goid held (messages wait) */
        if (caller == 0x0055C104u) g_count[P_DEFER]++;
        break;
    case 0x005ED7ADu: {                                 /* FuBiEvent::OnWorldMessage(obj, event, msg*) */
        char nm[96];
        evcount(H_ONWM, ARG(1));
        if (first(P_ONWM, 60))
            LOG("[probe] OnWorldMessage event %u to %s\n", ARG(1), skrit_name(ARG(0), nm, sizeof nm));
        break;
    }
    case 0x005AE29Eu: {                                 /* FuBiEvent::OnGoHandleMessage(obj, event, msg&) */
        char nm[96];
        evcount(H_ONGOMSG, ARG(1));
        if (first(P_ONGOMSG, 30))
            LOG("[probe] OnGoHandleMessage event %u to %s\n", ARG(1), skrit_name(ARG(0), nm, sizeof nm));
        break;
    }
    case 0x0045191Du: fubi_call(ARG(2), 'c'); break;    /* FuBi call: cdecl (src, size, fn) */
    case 0x00451942u: fubi_call(ARG(2), 's'); break;    /* FuBi call: stdcall (src, size, fn) */
    case 0x00451964u: fubi_call(ARG(3), 't'); break;    /* FuBi call: thiscall (src, size, this, fn) */
    case 0x00451989u: fubi_call(ARG(3), 'm'); break;    /* FuBi call: this on the stack (src, size, this, fn) */
    case 0x0046649Eu:                                   /* OnTransitionPoll(obj) */
        g_count[P_POLL]++;
        break;
    }
}

/* From the host's watch thread: the world clock and the counts that moved
 * since the last report, and every route's count when it is asked to. */
void ds_probe_report(int routes) {
    uint32_t wt = MEM32(0x007A05CCu);
    char line[1024];
    int n = snprintf(line, sizeof line, "[probe] world time %.3f |", wt ? MEMD(wt + 0x10u) : -1.0);
    int moved = 0;
    for (int p = 0; p < P_N; p++) {
        uint32_t c = g_count[p];
        if (c != g_shown[p]) {
            n += snprintf(line + n, sizeof line - (size_t)n, " %s %u (+%u);", g_pname[p], c, c - g_shown[p]);
            g_shown[p] = c, moved = 1;
            if (n > (int)sizeof line - 80) break;
        }
    }
    if (moved || routes) LOG("%s\n", line);
    if (wt)
        LOG("[probe] world time last step %g, sim count %u\n", f32(MEM32(wt + 0x18u)), MEM32(wt + 0x1Cu));
    for (int i = 0; i < S_N; i++)
        if (g_fstat[i].n) {
            LOG("[probe]   %s: n %u min %g max %g mean %g\n", g_sname[i], g_fstat[i].n, g_fstat[i].mn, g_fstat[i].mx, g_fstat[i].sum / g_fstat[i].n);
            g_fstat[i].n = 0, g_fstat[i].sum = 0;
        }
    if (routes) {
        char h[2048]; int k = 0;
        for (int c = 0; c < 64; c++) if (g_chore_hist[c]) k += snprintf(h + k, sizeof h - (size_t)k, " %d:%u", c, g_chore_hist[c]);
        if (k) LOG("[probe] chores started:%s\n", h);
        k = 0;
        for (int e = 0; e < 32; e++) if (g_animbit_hist[e]) k += snprintf(h + k, sizeof h - (size_t)k, " %d:%u", e, g_animbit_hist[e]);
        LOG("[probe] anim events seen by AnimEventBitTest:%s (of %u tests)\n", k ? h : " none", g_count[P_ANIMBIT]);
        for (int t = 0; t < H_N; t++) {
            k = 0;
            for (int i = 0; i < 160 && g_evh[t][i].n; i++)
                if (k < (int)sizeof h - 24) k += snprintf(h + k, sizeof h - (size_t)k, " %u:%u", g_evh[t][i].ev, g_evh[t][i].n);
            LOG("[probe] world messages %s:%s\n", g_hname[t], k ? h : " none");
        }
        k = 0;
        for (int i = 0; i < 1024 && g_fubi[i].n; i++)
            if (k < (int)sizeof h - 32) k += snprintf(h + k, sizeof h - (size_t)k, " %08X:%u", g_fubi[i].fn, g_fubi[i].n);
        LOG("[probe] Skrit calls by target:%s\n", k ? h : " none");
    }
    if (moved && g_count[P_GETLS])
        LOG("[probe] life states read: 0:%u 1:%u 2:%u 3:%u 4:%u 5:%u 6:%u 7:%u 8:%u 9:%u other:%u\n",
                g_ls_hist[0], g_ls_hist[1], g_ls_hist[2], g_ls_hist[3], g_ls_hist[4], g_ls_hist[5],
                g_ls_hist[6], g_ls_hist[7], g_ls_hist[8], g_ls_hist[9], g_ls_hist[10] + g_ls_hist[11] + g_ls_hist[12] + g_ls_hist[13] + g_ls_hist[14] + g_ls_hist[15]);
    if (routes) {
        for (int i = 0; i < g_nroute; i++)
            if (g_route[i].kind == 0)
                LOG("[probe] route sub_%08X to %d: %s x%u\n", g_route[i].caller, (int)g_route[i].dest,
                        outcome_name(g_route[i].out, g_route[i].dest), g_route[i].n);
        for (int i = 0; i < g_nls_by; i++)
            LOG("[probe] GetLifeState asked by sub_%08X: 0 x%u, alive or other x%u\n",
                    g_ls_by[i].caller, g_ls_by[i].zero, g_ls_by[i].nonzero);
    }
}
