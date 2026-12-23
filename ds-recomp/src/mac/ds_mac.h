/*
 * ds_mac.h - the pieces of the Dungeon Siege macOS host (src/mac/).
 */
#ifndef DS_MAC_H
#define DS_MAC_H
#include <stdint.h>
#include "win32hle.h"

/* vm_mac.c: Windows reserve/commit/protect, and the tank pager */
void ds_vm_init(uint32_t image_base, uint32_t image_size);
int  ds_vm_fault(uint32_t va, int write);            /* 1: the page was read in, retry */
int  ds_vm_accessible(uint32_t va, uint32_t n, int write);
extern const win32hle_shim ds_vm_shims[];
extern volatile uint32_t ds_pager_pages;

/* dbghelp_mac.c: DBGHELP.DLL, which FuBi binds the exe's exports through */
extern const win32hle_shim ds_dbghelp_shims[];
/* MSVC's undecorated form of a decorated name (UnDecorateSymbolName with
 * flags), into out (n bytes). Returns the length, 0 if it is not one. */
int ds_undname(const char *mangled, char *out, int n, uint32_t flags);

/* misc_mac.c: the small Win32 calls win32hle does not answer yet */
extern const win32hle_shim ds_misc_shims[];

/* ctl_mac.c: a remote control for automated tests, on when DS_CTL_PORT is set */
void ds_ctl_init(void);

/* probe_mac.c (a DS_PROBES build): the world clock and the probes' counts */
void ds_probe_report(int routes);

/* host_mac.c */
extern char ds_game_dir[1024];     /* the game's folder (C:) */
extern char ds_user_dir[1024];     /* this port's folder in Application Support */
#endif
