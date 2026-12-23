/*
 * vm_mac.c - Windows virtual memory for Dungeon Siege on a 64-bit host, and
 * the tank pager that rests on it.
 *
 * win32hle's VirtualAlloc makes every reservation readable and writable at
 * once, which is all most games need. Dungeon Siege needs Windows' own
 * semantics: its tank file system (the .dsres/.dsmap archives) reserves each
 * file it opens (MEM_RESERVE, PAGE_NOACCESS, in sub_0064A7E5) and reads a page
 * in only when something touches it. The touch faults, the game's filter
 * sub_0064AC83 finds the view the address is in (the list at 0x007A6668),
 * commits and reads that page (sub_0064AC5A) and answers
 * EXCEPTION_CONTINUE_EXECUTION. So reserved memory must fault here too, and
 * commit must make it readable.
 *
 * The guest's page is 4 KB; the host's is 16 KB on Apple silicon. Each 4 KB
 * page of a reservation keeps its own state (reserved, or committed with a
 * protection); a host page gets the union of its committed pages' access.
 * The tank's own page is GetSystemInfo's dwPageSize, which it caches through
 * sub_0041F078; that one call is told the host's page size, so a fault pages
 * in a whole host page at once, as Windows would a whole guest page (no
 * neighbour reads as zero while it is still to be read). If a host page is
 * still partly unread after the filter (a view whose page is smaller), the
 * pager asks the filter about each 4 KB page left.
 *
 * Registered ahead of win32hle's tables, so these are the ones bound.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>
#include "win32hle.h"
#include "ds_mac.h"

#define GPAGE          0x1000u
#define GRAN           0x10000u
#define MEM_COMMIT     0x1000u
#define MEM_RESERVE    0x2000u
#define MEM_DECOMMIT   0x4000u
#define MEM_RELEASE    0x8000u
#define MEM_FREE       0x10000u
#define MEM_PRIVATE    0x20000u
#define MEM_RESET      0x80000u
#define MEM_IMAGE      0x1000000u
#define PAGE_NOACCESS  0x01u
#define PAGE_READWRITE 0x04u
#define PAGE_EXECUTE_READWRITE 0x40u
#define PAGE_GUARD     0x100u

#define ERROR_NOT_ENOUGH_MEMORY 8u
#define ERROR_INVALID_PARAMETER 87u
#define ERROR_INVALID_ADDRESS   487u

typedef struct {
    uint32_t base, size;        /* [base, base+size): the pages VirtualAlloc gave */
    uint32_t span;              /* the reservation underneath (64 KB units) */
    uint32_t alloc_prot;
    uint16_t *prot;             /* per 4 KB page: 0 reserved, else the PAGE_* it was committed with */
} vregion;

static vregion *g_reg;          /* sorted by base */
static int g_nreg, g_capreg;
static pthread_mutex_t g_vm_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_hpage;        /* the host's page size */
static uint32_t g_image_base, g_image_size;
volatile uint32_t ds_pager_pages;   /* host pages paged in, for the log */

static uint32_t up(uint64_t v, uint32_t a) { return (uint32_t)((v + a - 1) & ~(uint64_t)(a - 1)); }

void ds_vm_init(uint32_t image_base, uint32_t image_size) {
    g_hpage = (uint32_t)hle_vm_host_page();
    g_image_base = image_base, g_image_size = image_size;
}

static int find_region(uint32_t va) {
    int lo = 0, hi = g_nreg - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (va < g_reg[mid].base) hi = mid - 1;
        else if (va - g_reg[mid].base >= g_reg[mid].span) lo = mid + 1;
        else return mid;
    }
    return -1;
}

/* What a committed page's protection lets the host do. A guard page is no
 * access until its first touch (the game sets none on NT). */
static int host_access(uint16_t p) {
    if (!p || (p & PAGE_GUARD)) return PROT_NONE;
    switch (p & 0xFF) {
    case 0x02: case 0x10: case 0x20: return PROT_READ;              /* READONLY, EXECUTE, EXECUTE_READ */
    case 0x04: case 0x08: case 0x40: case 0x80: return PROT_READ | PROT_WRITE;
    default: return PROT_NONE;                                        /* NOACCESS */
    }
}

/* The host pages over [lo, hi) of region r get the union of their pages. */
static void apply(const vregion *r, uint32_t lo, uint32_t hi) {
    uint32_t hp = lo & ~(g_hpage - 1);
    for (; hp < hi && hp >= (lo & ~(g_hpage - 1)); hp += g_hpage) {
        int acc = PROT_NONE;
        for (uint32_t a = hp; a < hp + g_hpage; a += GPAGE)
            if (a >= r->base && a - r->base < r->size) acc |= host_access(r->prot[(a - r->base) / GPAGE]);
        if (hle_vm_protect(hp, g_hpage, acc))
            fprintf(stderr, "[vm] mprotect 0x%08X failed\n", hp);
        if (hp + g_hpage < hp) break;
    }
}

static int add_region(uint32_t base, uint32_t size, uint32_t span, uint32_t alloc_prot) {
    if (g_nreg == g_capreg) {
        int cap = g_capreg ? g_capreg * 2 : 256;
        vregion *n = (vregion *)realloc(g_reg, sizeof *n * (size_t)cap);
        if (!n) return -1;
        g_reg = n, g_capreg = cap;
    }
    uint16_t *prot = (uint16_t *)calloc(size / GPAGE ? size / GPAGE : 1, sizeof *prot);
    if (!prot) return -1;
    int i = g_nreg;
    while (i > 0 && g_reg[i - 1].base > base) { g_reg[i] = g_reg[i - 1]; i--; }
    g_reg[i].base = base, g_reg[i].size = size, g_reg[i].span = span;
    g_reg[i].alloc_prot = alloc_prot, g_reg[i].prot = prot;
    g_nreg++;
    return i;
}

static void commit(vregion *r, uint32_t lo, uint32_t hi, uint32_t prot) {
    uint32_t p = prot ? prot : PAGE_READWRITE;
    for (uint32_t a = lo; a < hi; a += GPAGE) {
        uint32_t i = (a - r->base) / GPAGE;
        /* Windows zeroes a page that goes from reserved to committed: a
         * program may commit over its own reservation and read what it wrote
         * back, or expect a fresh page to read as zero. A page already
         * committed keeps what it had. */
        if (!r->prot[i]) {
            uint32_t hp = a & ~(g_hpage - 1u);
            if (hle_vm_protect(hp, g_hpage, PROT_READ | PROT_WRITE) == 0) hle_vm_zero(a, GPAGE);
        }
        r->prot[i] = (uint16_t)p;
    }
    apply(r, lo, hi);
}

/* Decommitted pages read as zero when committed again. */
static void decommit(vregion *r, uint32_t lo, uint32_t hi) {
    hle_vm_protect(lo, hi - lo, PROT_READ | PROT_WRITE);
    hle_vm_zero(lo, hi - lo);
    for (uint32_t a = lo; a < hi; a += GPAGE) r->prot[(a - r->base) / GPAGE] = 0;
    apply(r, lo, hi);
}

/* DS_VMTRACE=1: every call and fault */
static int g_vtrace = -1;
static int vtrace(void) { if (g_vtrace < 0) g_vtrace = getenv("DS_VMTRACE") != NULL; return g_vtrace; }
#define VT(...) do { if (vtrace()) fprintf(stderr, "[vm] " __VA_ARGS__); } while (0)

/* ------------------------------------------------------------- the imports */

static void v_VirtualAlloc(void) {                     /* (addr, size, type, protect) */
    uint32_t addr = A32(0), size = A32(1), type = A32(2), prot = A32(3);
    if (!size) { hle_set_last_error(ERROR_INVALID_PARAMETER); RET(0, 4); }
    if (type & MEM_RESET) RET(addr & ~(GPAGE - 1), 4);  /* the contents may go: they stay */
    pthread_mutex_lock(&g_vm_lock);
    uint32_t ret = 0, err = 0;
    if ((type & MEM_RESERVE) || !addr) {
        uint32_t lo = addr & ~(GRAN - 1);
        uint32_t len = addr ? up((uint64_t)addr + size, GPAGE) - lo : up(size, GPAGE);
        if (addr && (uint64_t)addr + size > 0xFFFFFFFFull) err = ERROR_INVALID_PARAMETER;
        uint32_t base = err ? 0 : hle_vm_reserve(lo, len);
        if (!base) err = err ? err : addr ? ERROR_INVALID_ADDRESS : ERROR_NOT_ENOUGH_MEMORY;
        else {
            uint32_t span = up(len, GRAN);
            hle_vm_protect(base, span, PROT_NONE);
            int i = add_region(base, len, span, prot);
            if (i < 0) { hle_vm_release(base, span); err = ERROR_NOT_ENOUGH_MEMORY; }
            else {
                if (type & MEM_COMMIT) {
                    uint32_t clo = addr ? addr & ~(GPAGE - 1) : base;
                    commit(&g_reg[i], clo, addr ? up((uint64_t)addr + size, GPAGE) : base + len, prot);
                }
                ret = base;
            }
        }
    } else {                                           /* commit in a reservation */
        int i = find_region(addr);
        uint32_t lo = addr & ~(GPAGE - 1), hi = up((uint64_t)addr + size, GPAGE);
        if (i < 0 || hi > g_reg[i].base + g_reg[i].size || hi <= lo) err = ERROR_INVALID_ADDRESS;
        else if (type & MEM_COMMIT) { commit(&g_reg[i], lo, hi, prot); ret = lo; }
        else err = ERROR_INVALID_PARAMETER;
    }
    pthread_mutex_unlock(&g_vm_lock);
    if (!ret) hle_set_last_error(err);
    VT("VirtualAlloc(%08X, %X, %X, %X) from sub_%08X -> %08X (err %u)\n", addr, size, type, prot, g_cur_func, ret, err);
    RET(ret, 4);
}

static void v_VirtualFree(void) {                      /* (addr, size, type) */
    uint32_t addr = A32(0), size = A32(1), type = A32(2);
    pthread_mutex_lock(&g_vm_lock);
    int i = find_region(addr), ok = 0;
    uint32_t err = ERROR_INVALID_ADDRESS;
    if (i >= 0) {
        vregion *r = &g_reg[i];
        if (type & MEM_RELEASE) {
            if (addr != r->base || size) err = ERROR_INVALID_PARAMETER;
            else {
                hle_vm_release(r->base, r->span);
                free(r->prot);
                memmove(&g_reg[i], &g_reg[i + 1], sizeof *g_reg * (size_t)(g_nreg - i - 1));
                g_nreg--;
                ok = 1;
            }
        } else if (type & MEM_DECOMMIT) {
            uint32_t lo = addr & ~(GPAGE - 1), hi;
            if (size) hi = up((uint64_t)addr + size, GPAGE);
            else hi = addr == r->base ? r->base + r->size : 0;
            if (!hi || hi > r->base + r->size || hi <= lo) err = ERROR_INVALID_PARAMETER;
            else { decommit(r, lo, hi); ok = 1; }
        } else err = ERROR_INVALID_PARAMETER;
    }
    pthread_mutex_unlock(&g_vm_lock);
    if (!ok) hle_set_last_error(err);
    VT("VirtualFree(%08X, %X, %X) -> %d\n", addr, size, type, ok);
    RET(ok, 3);
}

static void v_VirtualProtect(void) {                   /* (addr, size, new, &old) */
    uint32_t addr = A32(0), size = A32(1), prot = A32(2), oldp = A32(3);
    pthread_mutex_lock(&g_vm_lock);
    int i = find_region(addr), ok = 1;
    uint32_t old = PAGE_READWRITE;
    if (i >= 0) {
        vregion *r = &g_reg[i];
        uint32_t lo = addr & ~(GPAGE - 1), hi = up((uint64_t)addr + (size ? size : 1), GPAGE);
        if (hi > r->base + r->size) ok = 0;
        for (uint32_t a = lo; ok && a < hi; a += GPAGE)
            if (!r->prot[(a - r->base) / GPAGE]) ok = 0;   /* only committed pages */
        if (ok) {
            old = r->prot[(lo - r->base) / GPAGE];
            for (uint32_t a = lo; a < hi; a += GPAGE) r->prot[(a - r->base) / GPAGE] = (uint16_t)prot;
            apply(r, lo, hi);
        }
    } else if (!hle_vm_mapped(addr, size ? size : 1)) ok = 0;
    else if (addr - g_image_base < g_image_size) old = PAGE_EXECUTE_READWRITE;
    pthread_mutex_unlock(&g_vm_lock);
    if (!ok) { hle_set_last_error(ERROR_INVALID_ADDRESS); RET(0, 4); }
    if (oldp) MEM32(oldp) = old;
    RET(1, 4);
}

/* MEMORY_BASIC_INFORMATION: base, allocation base, allocation protect, region
 * size, state, protect, type (28 bytes). */
static uint32_t query(uint32_t a, uint32_t m) {
    uint32_t page = a & ~(GPAGE - 1);
    pthread_mutex_lock(&g_vm_lock);
    int i = find_region(a);
    uint32_t abase, aprot, rsize, state, prot, type;
    if (i >= 0 && page - g_reg[i].base < g_reg[i].size) {
        vregion *r = &g_reg[i];
        uint16_t p = r->prot[(page - r->base) / GPAGE];
        uint32_t end = page;
        while (end - r->base < r->size && r->prot[(end - r->base) / GPAGE] == p) end += GPAGE;
        abase = r->base, aprot = r->alloc_prot, rsize = end - page;
        state = p ? MEM_COMMIT : MEM_RESERVE, prot = p, type = MEM_PRIVATE;
    } else if (i >= 0) {                               /* past the pages, inside the 64 KB unit */
        abase = 0, aprot = 0, rsize = g_reg[i].base + g_reg[i].span - page;
        state = MEM_FREE, prot = PAGE_NOACCESS, type = 0;
    } else if (a - g_image_base < g_image_size) {
        abase = g_image_base, aprot = PAGE_EXECUTE_READWRITE, rsize = g_image_base + g_image_size - page;
        state = MEM_COMMIT, prot = PAGE_EXECUTE_READWRITE, type = MEM_IMAGE;
    } else if (a >= 0x10000u && hle_vm_mapped(page, GPAGE)) {
        uint32_t end = page + GPAGE;
        while (end && end - page < 0x01000000u && hle_vm_mapped(end, GPAGE)) end += GPAGE;
        abase = a & ~(GRAN - 1), aprot = PAGE_READWRITE, rsize = end - page;
        state = MEM_COMMIT, prot = PAGE_READWRITE, type = MEM_PRIVATE;
    } else {
        /* Windows reports the whole free run up to the next reservation, and
         * an allocator sizes its VirtualAlloc from this (Dungeon Siege's
         * sub_00406A20 compares it with what it needs). Reporting only the
         * rest of the 64 KB granule makes every gap look at most 64 KB. */
        uint32_t end = 0xFFFF0000u;
        int lo = 0, hi = g_nreg - 1, at = g_nreg;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (g_reg[mid].base <= page) lo = mid + 1;
            else { at = mid; hi = mid - 1; }
        }
        if (at < g_nreg && g_reg[at].base > page) end = g_reg[at].base;
        if (page < g_image_base && g_image_base < end) end = g_image_base;
        if (end <= page) end = page + GRAN;
        rsize = end - page;
        if (rsize > 0x20000000u) rsize = 0x20000000u;
        abase = 0, aprot = 0;
        state = MEM_FREE, prot = PAGE_NOACCESS, type = 0;
    }
    pthread_mutex_unlock(&g_vm_lock);
    MEM32(m) = page, MEM32(m + 4) = abase, MEM32(m + 8) = aprot, MEM32(m + 12) = rsize;
    MEM32(m + 16) = state, MEM32(m + 20) = prot, MEM32(m + 24) = type;
    return 28;
}
static void v_VirtualQuery(void) {                     /* (addr, mbi, len) */
    if (!A32(1) || A32(2) < 28) { hle_set_last_error(24); RET(0, 3); }   /* ERROR_BAD_LENGTH */
    RET(query(A32(0), A32(1)), 3);
}
static void v_VirtualQueryEx(void) {                   /* (process, addr, mbi, len) */
    if (!A32(2) || A32(3) < 28) { hle_set_last_error(24); RET(0, 4); }
    RET(query(A32(1), A32(2)), 4);
}
static void v_VirtualLock(void)   { RET(1, 2); }
static void v_VirtualUnlock(void) { RET(1, 2); }

/* Whether the guest may touch [va, va+n): committed with the access asked,
 * or other guest memory (the image, the heap, stacks). */
int ds_vm_accessible(uint32_t va, uint32_t n, int write) {
    if (va < 0x10000u) return 0;
    if (!n) return 1;
    uint64_t end = (uint64_t)va + n;
    pthread_mutex_lock(&g_vm_lock);
    int ok = 1;
    for (uint64_t p = va & ~(uint64_t)(GPAGE - 1); ok && p < end; p += GPAGE) {
        int i = find_region((uint32_t)p);
        if (i >= 0) {
            vregion *r = &g_reg[i];
            int acc = (uint32_t)p - r->base < r->size ? host_access(r->prot[((uint32_t)p - r->base) / GPAGE]) : PROT_NONE;
            if (!(acc & (write ? PROT_WRITE : PROT_READ))) ok = 0;
        } else if (!hle_vm_mapped((uint32_t)p, GPAGE)) ok = 0;
    }
    pthread_mutex_unlock(&g_vm_lock);
    return ok;
}
static void v_IsBadReadPtr(void)  { RET(!ds_vm_accessible(A32(0), A32(1), 0), 2); }
static void v_IsBadWritePtr(void) { RET(!ds_vm_accessible(A32(0), A32(1), 1), 2); }
static void v_IsBadCodePtr(void)  { RET(!ds_vm_accessible(A32(0), 1, 0), 1); }
static void v_IsBadStringPtrA(void) {                  /* (str, max) */
    uint32_t s = A32(0), max = A32(1);
    for (uint32_t k = 0; k < max; k++) {
        if (((s + k) & (GPAGE - 1)) == 0 || k == 0)
            if (!ds_vm_accessible(s + k, 1, 0)) RET(1, 2);
        if (!MEM8(s + k)) break;
    }
    RET(0, 2);
}

/* SYSTEM_INFO, as win32hle gives it, but the tank's own cache of it
 * (sub_0041F078) is told the host's page: its views page a host page at a
 * time. The other readers of that cache round to the page or take the
 * processor count; none assumes 4 KB. */
#define SYSINFO_CACHE_FN 0x0041F078u
static void v_GetSystemInfo(void) {
    uint32_t s = A32(0);
    if (s) {
        memset(hle_ptr(s), 0, 36);
        MEM32(s + 4) = g_cur_func == SYSINFO_CACHE_FN ? g_hpage : GPAGE;
        MEM32(s + 8) = 0x10000u, MEM32(s + 12) = 0x7FFEFFFFu;
        MEM32(s + 16) = 1, MEM32(s + 20) = 1, MEM32(s + 24) = 586, MEM32(s + 28) = GRAN;
        MEM16(s + 32) = 6;
    }
    RETV(1);
}

const win32hle_shim ds_vm_shims[] = {
    { "VirtualAlloc", v_VirtualAlloc },     { "VirtualFree", v_VirtualFree },
    { "VirtualProtect", v_VirtualProtect }, { "VirtualQuery", v_VirtualQuery },
    { "VirtualQueryEx", v_VirtualQueryEx }, { "VirtualLock", v_VirtualLock },
    { "VirtualUnlock", v_VirtualUnlock },   { "IsBadReadPtr", v_IsBadReadPtr },
    { "IsBadWritePtr", v_IsBadWritePtr },   { "IsBadCodePtr", v_IsBadCodePtr },
    { "IsBadStringPtrA", v_IsBadStringPtrA }, { "GetSystemInfo", v_GetSystemInfo },
    { NULL, NULL }
};

/* ------------------------------------------------------------- the pager */

#define TANK_PAGE_FILTER 0x0064AC83u
#define PAGER_STACK      (256u * 1024u)
static __thread uint32_t t_pager_stack;
static __thread int t_pager_depth;

/* Whether the 4 KB page at va is reserved and not committed (or committed
 * with no access): what faults on Windows. */
static int page_unread(uint32_t va) {
    pthread_mutex_lock(&g_vm_lock);
    int i = find_region(va), r = 0;
    if (i >= 0 && va - g_reg[i].base < g_reg[i].size)
        r = host_access(g_reg[i].prot[(va - g_reg[i].base) / GPAGE]) == PROT_NONE;
    pthread_mutex_unlock(&g_vm_lock);
    return r;
}

/* The game's filter, asked about an access violation at va (EXCEPTION_POINTERS
 * on a stack of its own: the faulting function's esp is a register local,
 * ahead of g_esp). EXCEPTION_CONTINUE_EXECUTION (-1) if it read the page. */
static int32_t ask_filter(uint32_t va, int write, uint32_t at) {
    if (!t_pager_stack && !(t_pager_stack = hle_vm_reserve(0, PAGER_STACK))) return 0;
    uint32_t save[8] = { g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi };
    uint32_t cur = g_cur_func;
    const char *imp = g_cur_import;
    /* nested faults (a page read that itself pages) each get a lower part */
    uint32_t sp = (t_pager_stack + PAGER_STACK - 4096u - (uint32_t)t_pager_depth * 0x8000u) & ~15u;
    t_pager_depth++;
    uint32_t er = sp - 0x100u, ep = er - 16u;        /* EXCEPTION_RECORD, then EXCEPTION_POINTERS */
    memset(hle_ptr(ep), 0, 0x110u);
    MEM32(er) = 0xC0000005u;                         /* EXCEPTION_ACCESS_VIOLATION */
    MEM32(er + 12) = at;
    MEM32(er + 16) = 2;
    MEM32(er + 20) = write ? 1u : 0u;
    MEM32(er + 24) = va;
    MEM32(ep) = er, MEM32(ep + 4) = 0;
    g_esp = ep - 16u;
    uint32_t arg = ep;
    int32_t res = (int32_t)hle_call_guest(TANK_PAGE_FILTER, 1, &arg);
    t_pager_depth--;
    g_eax = save[0], g_ecx = save[1], g_edx = save[2], g_ebx = save[3];
    g_esp = save[4], g_ebp = save[5], g_esi = save[6], g_edi = save[7];
    g_cur_func = cur, g_cur_import = imp;
    return res;
}

/* An access fault in guest memory at va. 1: the page was read, retry. */
int ds_vm_fault(uint32_t va, int write) {
    if (!page_unread(va)) { VT("fault at %08X (%s) in sub_%08X: not a reserved page\n", va, write ? "write" : "read", g_cur_func); return 0; }
    int32_t res = ask_filter(va, write, g_cur_func);
    VT("fault at %08X (%s) in sub_%08X: filter %d%s\n", va, write ? "write" : "read", g_cur_func, res, page_unread(va) ? ", still unread" : "");
    if (res != -1 || page_unread(va)) return 0;
    /* the rest of the host page, if the view's page was smaller */
    uint32_t hp = va & ~(g_hpage - 1);
    for (uint32_t a = hp; a < hp + g_hpage; a += GPAGE)
        if (a != (va & ~(GPAGE - 1)) && page_unread(a)) ask_filter(a, 0, g_cur_func);
    __sync_fetch_and_add(&ds_pager_pages, 1);
    return 1;
}
