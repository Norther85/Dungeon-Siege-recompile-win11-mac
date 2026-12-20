/* d3dhook.c: the picture scaled and colored (Desperados' presenter look) through
 * GOG's ddraw wrapper's Direct3D 9, and the window and mouse that go with it. */
#pragma once
#include "native32.h"

int d3dh_arg(int argc, char** argv, int* i);   /* --scale, --look, --windowed, --fullscreen, --no-presenter */
void d3dh_load_settings(const char* dir);      /* the program's folder: its ini, and dxcfg.ini for the wrapper */
void d3dh_install(void);                       /* after native32_bind: ddraw.dll is loaded */
extern native32_shim_t d3dh_shims[];
extern const int d3dh_nshims;
