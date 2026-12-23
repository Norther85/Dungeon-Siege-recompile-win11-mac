/*
 * dbghelp_mac.c - DBGHELP.DLL for Dungeon Siege on the Mac.
 *
 * The game loads it itself (LoadLibraryExA + GetProcAddress, sub_0041FF0A)
 * for two things: FuBi undecorates the exe's exports with
 * UnDecorateSymbolName (undname.c), and its crash and assert reports walk the
 * stack with StackWalk and name addresses with SymGetSymFromAddr. There are
 * no symbols here and the guest's stack is not one dbghelp could walk (the
 * lifted code's frames are the host's), so the walk and the lookups find
 * nothing, as with a stripped exe; the host's own crash report has the stack.
 * host_mac.c declares the DLL a system one, so GetProcAddress lands here.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "win32hle.h"
#include "ds_mac.h"

static uint32_t g_sym_options;

static void d_SymInitialize(void)          { RET(1, 3); }           /* (process, path, invade) */
static void d_SymCleanup(void)             { RET(1, 1); }
static void d_SymSetOptions(void)          { g_sym_options = A32(0); RET(g_sym_options, 1); }
static void d_SymGetOptions(void)          { RET(g_sym_options, 0); }
static void d_SymFunctionTableAccess(void) { RET(0, 2); }           /* (process, addr) */
static void d_SymGetModuleBase(void) {                              /* (process, addr) */
    uint32_t a = A32(1);
    RET(a >= 0x00400000u && a < 0x00800000u ? 0x00400000u : 0, 2);
}
static void d_StackWalk(void) { RET(0, 9); }                         /* no frames to give */
static void d_SymGetModuleInfo(void) { hle_set_last_error(126); RET(0, 3); }
static void d_SymGetSymFromAddr(void) { hle_set_last_error(487); RET(0, 4); }
static void d_SymGetLineFromAddr(void) { hle_set_last_error(487); RET(0, 4); }
static void d_SymLoadModule(void) { RET(A32(4) ? A32(4) : 0x00400000u, 6); }   /* (process, file, image, module, base, size) */
static void d_MiniDumpWriteDump(void) { hle_set_last_error(50); RET(0, 7); }   /* ERROR_NOT_SUPPORTED */

/* UnDecorateSymbolName(name, out, size, flags): the length, 0 if it is no
 * name this undecorates (FuBi then passes over that export). */
static void d_UnDecorateSymbolName(void) {
    const char *name = ASTR(0);
    char *out = ASTR(1);
    uint32_t size = A32(2), flags = A32(3);
    int n = ds_undname(name, out, (int)(size > 0x10000u ? 0x10000u : size), flags);
    if (!n) hle_set_last_error(87);
    RET((uint32_t)n, 4);
}

const win32hle_shim ds_dbghelp_shims[] = {
    { "SymInitialize", d_SymInitialize },           { "SymCleanup", d_SymCleanup },
    { "SymSetOptions", d_SymSetOptions },           { "SymGetOptions", d_SymGetOptions },
    { "SymFunctionTableAccess", d_SymFunctionTableAccess }, { "SymGetModuleBase", d_SymGetModuleBase },
    { "StackWalk", d_StackWalk },                   { "SymGetModuleInfo", d_SymGetModuleInfo },
    { "SymGetSymFromAddr", d_SymGetSymFromAddr },   { "SymGetLineFromAddr", d_SymGetLineFromAddr },
    { "SymLoadModule", d_SymLoadModule },           { "MiniDumpWriteDump", d_MiniDumpWriteDump },
    { "UnDecorateSymbolName", d_UnDecorateSymbolName },
    { NULL, NULL }
};
