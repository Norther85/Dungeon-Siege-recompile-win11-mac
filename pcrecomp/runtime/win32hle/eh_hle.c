/*
 * eh_hle.c - guest exceptions on win32hle: MSVC C++ throws and structured
 * exceptions (__try/__except, __finally), dispatched over the guest's own
 * frames. The portable counterpart of native32's eh32.c and seh32.c, which
 * this follows step for step (their comments tell the history): no windows.h,
 * every structure in guest memory, host pointers only through hle_ptr.
 *
 * The model, briefly:
 *   - the guest registers its handlers on the stack, fs:[0] heading a chain
 *     of {next, handler} records, exactly as the original code did;
 *   - a lifted function that installs a frame has a host landing pad at entry
 *     (RECOMP_EH_FRAME: a setjmp) and a label at each place a handler may
 *     continue; the pads are kept here per thread (recomp_eh_push/pop);
 *   - a C++ throw (RaiseException 0xE06D7363 from a static CRT, or an
 *     imported _CxxThrowException) is matched against the FuncInfo of each
 *     C++ frame on the chain, unwinding funclets run as guest code, the catch
 *     funclet runs, and the body that owns the catching frame is resumed by a
 *     longjmp to its pad;
 *   - any other exception (RaiseException with another code, a trap, or a
 *     fault the host offers with hle_seh_raise) is offered to each frame's
 *     handler as guest code, with an EXCEPTION_RECORD and a CONTEXT below the
 *     guest stack. A handler that continues returns ExceptionContinueExecution;
 *     one that takes it calls RtlUnwind (here) and then enters its __except
 *     block by a call into the middle of its function, which misses the
 *     dispatch and lands in that body's pad (recomp_eh_jump_hook).
 *
 * Gaps, as in native32: the C++ dispatch skips __try frames (a filter is not
 * asked about a C++ throw), and the CONTEXT holds the integer registers only.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include "win32hle.h"

#define EH_MAGIC_VC6   0x19930520u
#define EH_MAGIC_VC7   0x19930521u
#define EH_MAGIC_VC8   0x19930522u

#define SEH_NONCONTINUABLE 1u
#define SEH_UNWINDING      2u
#define SEH_EXIT_UNWIND    4u

/* EXCEPTION_RECORD (80 bytes) and an x86 CONTEXT (716 bytes), as the guest
 * reads them. */
#define ER_SIZE    80u
#define CTX_SIZE   716u
#define CTX_FLAGS  0x00u
#define CTX_EDI    0x9Cu
#define CTX_ESI    0xA0u
#define CTX_EBX    0xA4u
#define CTX_EDX    0xA8u
#define CTX_ECX    0xACu
#define CTX_EAX    0xB0u
#define CTX_EBP    0xB4u
#define CTX_EIP    0xB8u
#define CTX_EFLAGS 0xC0u
#define CTX_ESP    0xC4u
#define CONTEXT_I386_CONTROL_INTEGER 0x00010003u

static _Thread_local recomp_ehframe_t *t_frames;    /* newest first */
static _Thread_local uint32_t t_cur_obj, t_cur_info; /* the exception a catch funclet holds (`throw;`) */
static _Thread_local uint32_t t_unwind_target;      /* where the last RtlUnwind stopped */
static _Thread_local uint32_t t_fault_va;           /* the faulting instruction or address of a raise */
static int g_trace = -1;

static int trace(void) {
    if (g_trace < 0) g_trace = getenv("HLE_TRACE_EH") != NULL;
    return g_trace;
}

/* ------------------------------------------------------- landing pads */

void recomp_eh_push(recomp_ehframe_t *f) { f->prev = t_frames; t_frames = f; }

void recomp_eh_pop(recomp_ehframe_t *f) {
    for (recomp_ehframe_t *p = t_frames; p; p = p->prev)   /* a longjmp past it already dropped it */
        if (p == f) { t_frames = f->prev; return; }
}

recomp_ehframe_t *recomp_eh_owner(uint32_t esp) {
    for (recomp_ehframe_t *f = t_frames; f; f = f->prev)
        if (f->entry_esp > esp) return f;
    return NULL;
}

void recomp_eh_resume(recomp_ehframe_t *f, uint32_t resume) {
    t_frames = f;
    f->resume = resume;
    g_cur_func = f->func;
    longjmp(f->jb, 1);
}

static recomp_ehframe_t *eh_frame_at(uint32_t ebp) {
    for (recomp_ehframe_t *f = t_frames; f; f = f->prev)
        if (f->entry_esp == ebp + f->off) return f;
    return NULL;
}

recomp_ehframe_t *recomp_eh_find(uint32_t va, uint32_t ebp) {
    for (recomp_ehframe_t *f = t_frames; f; f = f->prev) {
        if (!f->resume_at || f->entry_esp != ebp + f->off) continue;
        for (const uint32_t *r = f->resume_at; *r; r++)
            if (*r == va) return f;
    }
    return NULL;
}

/* recomp_eh_jump_hook: a guest handler continuing at va with its frame's ebp. */
static int eh_jump(uint32_t va) {
    recomp_ehframe_t *f = recomp_eh_find(va, g_ebp);
    if (trace())
        fprintf(stderr, "[eh] miss at 0x%08X with ebp 0x%08X: %s\n", va, g_ebp,
                f ? "a handler's continuation" : "no frame continues there");
    if (!f) return 0;
    recomp_eh_resume(f, va);
    return 0;
}

/* The chain of pads, for a host running guest code on more than one fiber. */
recomp_ehframe_t *hle_eh_frames(void) { return t_frames; }
void hle_set_eh_frames(recomp_ehframe_t *f) { t_frames = f; }

/* ------------------------------------------------------- C++ (eh32) */

static int readable(uint32_t va, uint32_t n) { return va >= 0x10000u && hle_vm_mapped(va, n); }

/* The FuncInfo a C++ frame's handler stub names (`mov eax, FuncInfo; jmp
 * __CxxFrameHandler`, after a /GS check in VC8+), or 0. */
static uint32_t funcinfo(uint32_t handler) {
    if (!readable(handler, 47)) return 0;
    for (uint32_t k = 0; k < 40; k++) {
        uint8_t op = MEM8(handler + k), nx = MEM8(handler + k + 5);
        if (op != 0xB8 || (nx != 0xE9 && !(nx == 0xFF && MEM8(handler + k + 6) == 0x25))) continue;
        uint32_t fi = MEM32(handler + k + 1);
        if (!readable(fi, 20)) continue;
        uint32_t magic = MEM32(fi);
        if (magic == EH_MAGIC_VC6 || magic == EH_MAGIC_VC7 || magic == EH_MAGIC_VC8) return fi;
    }
    return 0;
}

/* Guest code at va as _CallSettingFrame runs it: ebp = the frame's. Returns eax. */
static uint32_t call_funclet(uint32_t va, uint32_t frame_ebp) {
    recomp_func_t fn = recomp_lookup(va);
    if (!fn) { fprintf(stderr, "[eh] funclet 0x%08X is not lifted\n", va); return 0; }
    uint32_t esp = g_esp, ebp = g_ebp, ebx = g_ebx, esi = g_esi, edi = g_edi, cur = g_cur_func;
    g_ebp = frame_ebp;
    g_esp -= 4;
    MEM32(g_esp) = 0;
    fn();
    uint32_t eax = g_eax;
    g_esp = esp, g_ebp = ebp, g_ebx = ebx, g_esi = esi, g_edi = edi, g_cur_func = cur;
    return eax;
}

static void unwind_to(uint32_t rec, uint32_t fi, int to) {
    int s = (int)MEM32(rec + 8);
    uint32_t map = MEM32(fi + 8);
    int max = (int)MEM32(fi + 4);
    while (s != to && s >= 0 && s < max) {
        int next = (int)MEM32(map + 8 * (uint32_t)s);
        uint32_t action = MEM32(map + 8 * (uint32_t)s + 4);
        MEM32(rec + 8) = (uint32_t)next;
        if (action) call_funclet(action, rec + 12);
        s = next;
    }
}

static uint32_t catchable(uint32_t info, uint32_t type) {
    uint32_t arr = MEM32(info + 12);
    int n = (int)MEM32(arr);
    for (int i = 0; i < n; i++) {
        uint32_t ct = MEM32(arr + 4 + 4 * (uint32_t)i);
        uint32_t td = MEM32(ct + 4);
        if (td == type || !strcmp((const char *)hle_ptr(td + 8), (const char *)hle_ptr(type + 8))) return ct;
    }
    return 0;
}

static void bind_catch_object(uint32_t handler, uint32_t ct, uint32_t obj, uint32_t frame_ebp) {
    uint32_t adj = MEM32(handler), disp = MEM32(handler + 8);
    if (!MEM32(handler + 4) || !disp || !ct) return;          /* catch(...) or no variable */
    uint32_t dst = frame_ebp + disp;
    uint32_t src = obj + MEM32(ct + 8);
    uint32_t size = MEM32(ct + 20), copy = MEM32(ct + 24);
    if (adj & 8) MEM32(dst) = src;                             /* by reference */
    else if ((MEM32(ct) & 1) || !copy) memmove(hle_ptr(dst), hle_ptr(src), size);
    else {                                                     /* copy constructor, thiscall */
        uint32_t ecx = g_ecx;
        g_ecx = dst;
        g_esp -= 4;
        MEM32(g_esp) = src;
        call_funclet(copy, g_ebp);
        g_ecx = ecx;
    }
}

static const char *throw_type(uint32_t info) {
    uint32_t arr = info ? MEM32(info + 12) : 0;
    return arr && MEM32(arr) ? (const char *)hle_ptr(MEM32(MEM32(arr + 4) + 4) + 8) : "?";
}

static int cxx_dispatch(uint32_t obj, uint32_t info) {
    uint32_t top = MEM32(g_fs_base);
    for (uint32_t rec = top; rec && rec != 0xFFFFFFFFu; rec = MEM32(rec)) {
        uint32_t fi = funcinfo(MEM32(rec + 4));
        if (!fi) continue;
        int state = (int)MEM32(rec + 8);
        uint32_t tries = MEM32(fi + 16);
        int ntry = (int)MEM32(fi + 12);
        for (int t = 0; t < ntry; t++) {
            uint32_t tb = tries + 20 * (uint32_t)t;
            int lo = (int)MEM32(tb), hi = (int)MEM32(tb + 4), ncatch = (int)MEM32(tb + 12);
            if (state < lo || state > hi) continue;
            for (int c = 0; c < ncatch; c++) {
                uint32_t h = MEM32(tb + 16) + 16 * (uint32_t)c;
                uint32_t type = MEM32(h + 4);
                uint32_t ct = type ? catchable(info, type) : 0;
                if (type && !ct) continue;
                if (trace())
                    fprintf(stderr, "[eh] %s caught by the frame at 0x%08X (catch funclet 0x%08X)\n",
                            throw_type(info), rec + 12, MEM32(h + 12));
                for (uint32_t r = top; r != rec; r = MEM32(r)) {
                    uint32_t f = funcinfo(MEM32(r + 4));
                    if (f) unwind_to(r, f, -1);
                }
                unwind_to(rec, fi, lo);
                MEM32(g_fs_base) = rec;
                MEM32(rec + 8) = (uint32_t)(hi + 1);
                uint32_t ebp = rec + 12;
                bind_catch_object(h, ct, obj, ebp);
                uint32_t prev_obj = t_cur_obj, prev_info = t_cur_info;
                t_cur_obj = obj, t_cur_info = info;
                uint32_t resume = call_funclet(MEM32(h + 12), ebp);
                t_cur_obj = prev_obj, t_cur_info = prev_info;
                recomp_ehframe_t *f = eh_frame_at(ebp);
                if (f) {
                    g_ebp = ebp;
                    g_esp = MEM32(ebp - 0x10);
                    g_eax = resume;
                    recomp_eh_resume(f, resume);
                }
                fprintf(stderr, "[eh] frame 0x%08X caught, but no lifted body owns it (resume 0x%08X)\n", ebp, resume);
                return 0;
            }
        }
    }
    return 0;
}

/* RaiseException(0xE06D7363, ...) args {magic, object, ThrowInfo}: returns
 * only if no guest frame catches it. */
static int cxx_raise(uint32_t n, uint32_t args) {
    if (n < 3 || !args) return 0;
    uint32_t magic = MEM32(args), obj = MEM32(args + 4), info = MEM32(args + 8);
    if (magic != EH_MAGIC_VC6 && magic != EH_MAGIC_VC7 && magic != EH_MAGIC_VC8) return 0;
    if (trace())
        fprintf(stderr, "[eh] throw %s 0x%08X from sub_%08X\n", info ? throw_type(info) : "(rethrow)", obj, g_cur_func);
    if (!info) obj = t_cur_obj, info = t_cur_info;
    if (info) cxx_dispatch(obj, info);
    if (trace()) fprintf(stderr, "[eh] %s: no guest frame catches it\n", throw_type(info));
    return 0;
}

/* ------------------------------------------------------- SEH (seh32) */

/* A frame's handler, cdecl (ExceptionRecord, EstablisherFrame, Context,
 * DispatcherContext), called as ntdll's ExecuteHandler2 would. */
static uint32_t seh_call(uint32_t handler, uint32_t er, uint32_t reg, uint32_t ctx) {
    recomp_func_t fn = recomp_lookup(handler);
    if (!fn) {
        fprintf(stderr, "[seh] handler 0x%08X of frame 0x%08X is not lifted\n", handler, reg);
        return 1;                                             /* ExceptionContinueSearch */
    }
    uint32_t esp = g_esp, ebp = g_ebp, ebx = g_ebx, esi = g_esi, edi = g_edi, cur = g_cur_func;
    for (int pass = 0; pass < 2; pass++) {
        PUSH32(g_esp, 0);
        PUSH32(g_esp, ctx);
        PUSH32(g_esp, reg);
        PUSH32(g_esp, er);
        if (pass == 0) {
            PUSH32(g_esp, 0);
            PUSH32(g_esp, g_ebp);
            g_ebp = g_esp;
        }
    }
    PUSH32(g_esp, RECOMP_RETADDR);
    fn();
    uint32_t eax = g_eax;
    if (trace())
        fprintf(stderr, "[seh]   handler 0x%08X of frame 0x%08X%s -> %u\n", handler, reg,
                (MEM32(er + 4) & SEH_UNWINDING) ? " (unwinding)" : "", eax);
    g_esp = esp, g_ebp = ebp, g_ebx = ebx, g_esi = esi, g_edi = edi, g_cur_func = cur;
    return eax;
}

/* An EXCEPTION_RECORD and CONTEXT below the guest stack (lowered past them). */
static uint32_t seh_records(uint32_t code, uint32_t flags, uint32_t n, const uint32_t *info, uint32_t *ctx) {
    g_esp = (g_esp - (ER_SIZE + CTX_SIZE + 64)) & ~15u;
    uint32_t er = g_esp, c = er + ER_SIZE;
    memset(hle_ptr(er), 0, ER_SIZE + CTX_SIZE);
    MEM32(er) = code;
    MEM32(er + 4) = flags;
    MEM32(er + 12) = t_fault_va;
    if (n > 15) n = 15;
    MEM32(er + 16) = n;
    for (uint32_t i = 0; info && i < n; i++) MEM32(er + 20 + 4 * i) = info[i];
    MEM32(c + CTX_FLAGS) = CONTEXT_I386_CONTROL_INTEGER;
    MEM32(c + CTX_EAX) = g_eax, MEM32(c + CTX_ECX) = g_ecx, MEM32(c + CTX_EDX) = g_edx, MEM32(c + CTX_EBX) = g_ebx;
    MEM32(c + CTX_ESI) = g_esi, MEM32(c + CTX_EDI) = g_edi, MEM32(c + CTX_EBP) = g_ebp, MEM32(c + CTX_ESP) = g_esp;
    MEM32(c + CTX_EIP) = t_fault_va;
    MEM32(c + CTX_EFLAGS) = 0x202u;
    *ctx = c;
    return er;
}

/* 1 if a guest handler asked to continue. One that unwinds and jumps into
 * its __except block does not come back. */
static int seh_dispatch(uint32_t code, uint32_t flags, uint32_t n, const uint32_t *info) {
    uint32_t reg = MEM32(g_fs_base);
    if (!reg || reg == 0xFFFFFFFFu) return 0;
    uint32_t esp = g_esp, ctx;
    uint32_t er = seh_records(code, flags, n, info, &ctx);
    if (trace()) {
        fprintf(stderr, "[seh] raise 0x%08X from sub_%08X at 0x%08X, first frame 0x%08X\n", code, g_cur_func,
                t_fault_va, reg);
        for (uint32_t r = reg; r && r != 0xFFFFFFFFu; r = MEM32(r))
            fprintf(stderr, "[seh]   frame 0x%08X: handler 0x%08X\n", r, MEM32(r + 4));
    }
    for (; reg && reg != 0xFFFFFFFFu; reg = MEM32(reg)) {
        if (!readable(reg, 8)) break;
        uint32_t disp = seh_call(MEM32(reg + 4), er, reg, ctx);
        if (disp == 0) {                                      /* ExceptionContinueExecution */
            g_esp = esp;
            return 1;
        }
    }
    g_esp = esp;
    if (trace()) fprintf(stderr, "[seh] 0x%08X: no guest frame took it\n", code);
    return 0;
}

/* A host-detected exception (an access violation in guest memory, say) offered
 * to the guest's frames as if the instruction at `at` raised it. Returns 1 if
 * a handler asked to continue (retry the access); a handler that takes it
 * does not return here. Call it holding the machine, with the guest's
 * registers in the globals. */
int hle_seh_raise(uint32_t code, uint32_t at, uint32_t n, const uint32_t *info) {
    uint32_t prev = t_fault_va;
    t_fault_va = at;
    int r = seh_dispatch(code, 0, n, info);
    t_fault_va = prev;
    return r;
}

/* recomp_trap_hook: a software interrupt in lifted code faults as on NT. */
static void seh_trap(uint32_t code, uint32_t va) {
    if (trace()) fprintf(stderr, "[seh] trap 0x%08X at 0x%08X\n", code, va);
    hle_seh_raise(code, va, 0, NULL);
}

/* ------------------------------------------------------- the imports */

/* A host's last word on an exception no guest frame took (the crash report). */
void (*hle_unhandled_hook)(uint32_t code, uint32_t n, const uint32_t *info);

/* RaiseException(code, flags, nArgs, args), stdcall. */
static void k_RaiseException(void) {
    uint32_t code = A32(0), flags = A32(1), n = A32(2), args = A32(3);
    uint32_t info[15] = { 0 };
    for (uint32_t i = 0; args && i < n && i < 15; i++) info[i] = MEM32(args + 4 * i);
    if (code == 0x406D1388u) RET(0, 4);                       /* MSVC's SetThreadName: for a debugger */
    if (code == 0xE06D7363u) cxx_raise(n, args);
    uint32_t prev = t_fault_va;
    t_fault_va = g_cur_func;
    /* The records go below the arguments: the raiser's frame stays intact. */
    int cont = seh_dispatch(code, flags, n, info);
    t_fault_va = prev;
    if (cont && !(flags & SEH_NONCONTINUABLE)) RET(0, 4);
    fprintf(stderr, "[eh] RaiseException(0x%08X, %u args) from sub_%08X: no guest frame took it\n", code, n, g_cur_func);
    if (code == 0xE06D7363u && n >= 3) fprintf(stderr, "[eh]   C++ %s\n", throw_type(info[2]));
    if (hle_unhandled_hook) hle_unhandled_hook(code, n, info);
    hle_exit(3);
}

/* RtlUnwind(TargetFrame, TargetIp, ExceptionRecord, ReturnValue), stdcall:
 * every frame above the target is called again with EXCEPTION_UNWINDING and
 * popped. Returns to its caller, which goes on to TargetIp itself. */
static void k_RtlUnwind(void) {
    uint32_t target = A32(0), er = A32(2), ret = A32(3);
    uint32_t esp = g_esp, ctx;
    uint32_t mine = seh_records(0xC0000027u /* STATUS_UNWIND */, 0, 0, NULL, &ctx);
    if (!er) er = mine;
    MEM32(er + 4) |= SEH_UNWINDING | (target ? 0 : SEH_EXIT_UNWIND);
    for (uint32_t reg = MEM32(g_fs_base); reg && reg != 0xFFFFFFFFu && reg != target; ) {
        seh_call(MEM32(reg + 4), er, reg, ctx);
        reg = MEM32(reg);
        MEM32(g_fs_base) = reg;
    }
    t_unwind_target = target;
    if (trace()) fprintf(stderr, "[seh] RtlUnwind to frame 0x%08X done\n", target);
    g_esp = esp + 4 + 4 * 4;
    g_eax = ret;
}

/* The jump into the except block of the frame RtlUnwind stopped at (a host
 * patch at a runtime's jump, when its __except entry is not a dispatch miss). */
void hle_seh_continue(uint32_t va) {
    recomp_ehframe_t *f = t_unwind_target ? recomp_eh_owner(t_unwind_target) : NULL;
    if (!f) { fprintf(stderr, "[seh] no lifted body owns frame 0x%08X (continue at 0x%08X)\n", t_unwind_target, va); return; }
    recomp_eh_resume(f, va);
}

/* _CxxThrowException(object, ThrowInfo), stdcall, for a guest that imports it. */
static void k_CxxThrowException(void) {
    uint32_t a[3] = { EH_MAGIC_VC6, A32(0), A32(1) };
    if (!a[2]) a[1] = t_cur_obj, a[2] = t_cur_info;          /* `throw;` */
    /* the arguments go on the guest stack, which a catch resets */
    g_esp -= sizeof a;
    memcpy(hle_ptr(g_esp), a, sizeof a);
    cxx_raise(3, g_esp);
    fprintf(stderr, "[eh] _CxxThrowException %s from sub_%08X: no guest frame catches it\n",
            throw_type(a[2]), g_cur_func);
    if (hle_unhandled_hook) hle_unhandled_hook(0xE06D7363u, 3, a);
    hle_exit(3);
}

/* The top-level filter (SetUnhandledExceptionFilter): kept, and asked by
 * UnhandledExceptionFilter as Windows would. */
static uint32_t g_top_filter;
static void k_SetUnhandledExceptionFilter(void) {
    uint32_t prev = g_top_filter;
    g_top_filter = A32(0);
    RET(prev, 1);
}
static void k_UnhandledExceptionFilter(void) {           /* (EXCEPTION_POINTERS*) */
    uint32_t ep = A32(0);
    uint32_t code = ep ? MEM32(MEM32(ep)) : 0;
    fprintf(stderr, "[eh] UnhandledExceptionFilter(0x%08X) from sub_%08X%s\n", code, g_cur_func,
            g_top_filter ? ", asking the game's top-level filter" : "");
    if (g_top_filter) {
        uint32_t r = hle_call_guest(g_top_filter, 1, &ep);
        if (r == 0xFFFFFFFFu) RET(r, 1);                     /* EXCEPTION_CONTINUE_EXECUTION */
    }
    RET(1u, 1);                                              /* EXCEPTION_EXECUTE_HANDLER: the process ends */
}

const win32hle_shim win32hle_eh[] = {
    { "RaiseException",              k_RaiseException },
    { "RtlUnwind",                   k_RtlUnwind },
    { "_CxxThrowException",          k_CxxThrowException },
    { "SetUnhandledExceptionFilter", k_SetUnhandledExceptionFilter },
    { "UnhandledExceptionFilter",    k_UnhandledExceptionFilter },
    { NULL, NULL }
};

__attribute__((constructor)) static void eh_hle_init(void) {
    recomp_eh_jump_hook = eh_jump;
    recomp_trap_hook = seh_trap;
}
