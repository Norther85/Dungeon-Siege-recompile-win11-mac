/*
 * d3dhook.c: Dungeon Siege's picture, scaled and colored as the Desperados
 * port does it (pcrecomp's presenter look, in Direct3D 9).
 *
 * GOG's ddraw.dll ("GOG.com DirectX 1-7 wrapper") turns the game's Direct3D 7
 * into Direct3D 9. Its dxcfg.ini, beside this program, is written to render at
 * the game's own resolution in a window (display=application,
 * presentation=windowed). Every frame ends in the wrapper's swap chain Present:
 * there the picture is copied to a texture and drawn into a swap chain of the
 * window's size with the presenter's shader: five scalings and the vivid look.
 * The window is ours from the first such frame (a native subclass): borderless
 * fullscreen on its monitor or a framed, resizable window, and the game sees a
 * window of its picture's size; the mouse is mapped back to the picture
 * (messages here, cursor and window functions through the shims below).
 *
 * Keys (first press; not passed to the game):
 *   F11, Alt+Enter  fullscreen and back
 *   F12             scaling: sharp, smooth, crt, nearest, integer
 *   F9              color: natural or vivid
 * Settings: DungeonSiege_recomp.ini beside the program, [display]:
 *   scale = sharp|smooth|crt|nearest|integer, vivid = 0|1, fullscreen = 0|1,
 *   presenter = 0 turns all of this off (the wrapper presents as GOG set it).
 * Command line: --scale NAME, --look natural|vivid, --windowed, --fullscreen,
 * --no-presenter.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <d3dcommon.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

#include "native32.h"
#include "d3dhook.h"

#define ARG(n) MEM32(g_esp + 4 + 4 * (n))

/* ---- settings ------------------------------------------------------------ */
enum { S_SHARP, S_SMOOTH, S_CRT, S_NEAREST, S_INTEGER, S_COUNT };
static const char* k_scale[S_COUNT] = { "sharp", "smooth", "crt", "nearest", "integer" };
static int g_scale = S_SHARP, g_vivid = 0, g_fullscreen = 1, g_enabled = 1;
static int g_cl_scale = -1, g_cl_vivid = -1, g_cl_fs = -1, g_cl_off = 0;
static char g_ini[MAX_PATH];

static int scale_by_name(const char* s) {
    for (int i = 0; i < S_COUNT; i++) if (!_stricmp(s, k_scale[i])) return i;
    return -1;
}

int d3dh_arg(int argc, char** argv, int* i) {
    const char* a = argv[*i];
    if (!strcmp(a, "--scale") && *i + 1 < argc) {
        int s = scale_by_name(argv[++*i]);
        if (s < 0) fprintf(stderr, "[display] unknown scaling %s (sharp, smooth, crt, nearest, integer)\n", argv[*i]);
        else g_cl_scale = s;
        return 1;
    }
    if (!strcmp(a, "--look") && *i + 1 < argc) { g_cl_vivid = !_stricmp(argv[++*i], "vivid"); return 1; }
    if (!strcmp(a, "--windowed")) { g_cl_fs = 0; return 1; }
    if (!strcmp(a, "--fullscreen")) { g_cl_fs = 1; return 1; }
    if (!strcmp(a, "--no-presenter")) { g_cl_off = 1; return 1; }
    return 0;
}

static void save_settings(void) {
    WritePrivateProfileStringA("display", "scale", k_scale[g_scale], g_ini);
    WritePrivateProfileStringA("display", "vivid", g_vivid ? "1" : "0", g_ini);
    WritePrivateProfileStringA("display", "fullscreen", g_fullscreen ? "1" : "0", g_ini);
    WritePrivateProfileStringA("display", "presenter", g_enabled ? "1" : "0", g_ini);
}

/* The wrapper's own settings, beside this program (it reads them from the
 * directory of the running executable as it starts). */
static void write_dxcfg(const char* dir) {
    char p[MAX_PATH];
    snprintf(p, sizeof p, "%s\\dxcfg.ini", dir);
    const char* display = g_enabled ? "application" : "desktop";
    char cur[64] = "";
    GetPrivateProfileStringA("dxcfg", "display", "", cur, sizeof cur, p);
    if (!_stricmp(cur, display) && GetPrivateProfileStringA("dxcfg", "presentation", "", cur, sizeof cur, p) &&
        !_stricmp(cur, "windowed"))
        return;
    FILE* f = fopen(p, "w");
    if (!f) { fprintf(stderr, "[display] cannot write %s\n", p); return; }
    fprintf(f, "[dxcfg]\ndisplay=%s\npresentation=windowed\naspect=enabled\nscaling=fit\n"
               "vsync=application\ngamma=1.0\nanisotropic=application\nantialiasing=application\n", display);
    fclose(f);
}

void d3dh_load_settings(const char* dir) {
    char v[64];
    snprintf(g_ini, sizeof g_ini, "%s\\DungeonSiege_recomp.ini", dir);
    GetPrivateProfileStringA("display", "scale", "sharp", v, sizeof v, g_ini);
    int s = scale_by_name(v);
    if (s >= 0) g_scale = s;
    g_vivid = GetPrivateProfileIntA("display", "vivid", 0, g_ini) != 0;
    g_fullscreen = GetPrivateProfileIntA("display", "fullscreen", 1, g_ini) != 0;
    g_enabled = GetPrivateProfileIntA("display", "presenter", 1, g_ini) != 0;
    if (g_cl_scale >= 0) g_scale = g_cl_scale;
    if (g_cl_vivid >= 0) g_vivid = g_cl_vivid;
    if (g_cl_fs >= 0) g_fullscreen = g_cl_fs;
    if (g_cl_off) g_enabled = 0;
    if (GetFileAttributesA(g_ini) == INVALID_FILE_ATTRIBUTES) save_settings();   /* a file to edit */
    write_dxcfg(dir);
    printf("  display: %s, %s, %s%s\n", k_scale[g_scale], g_vivid ? "vivid" : "natural",
           g_fullscreen ? "fullscreen" : "windowed", g_enabled ? "" : " (presenter off: GOG's own)");
}

/* user32 as it is: GOG's ddraw.dll patches this program's own imports of the
 * window functions (SetWindowLongA, SetWindowPos...) to keep the window its
 * size, so the presenter calls user32's exports directly. */
static LONG (WINAPI* u_SetWindowLongA)(HWND, int, LONG);
static LONG (WINAPI* u_GetWindowLongA)(HWND, int);
static BOOL (WINAPI* u_SetWindowPos)(HWND, HWND, int, int, int, int, UINT);
static BOOL (WINAPI* u_MoveWindow)(HWND, int, int, int, int, BOOL);
static BOOL (WINAPI* u_GetClientRect)(HWND, LPRECT);
static BOOL (WINAPI* u_GetWindowRect)(HWND, LPRECT);
static BOOL (WINAPI* u_ClientToScreen)(HWND, LPPOINT);
static BOOL (WINAPI* u_ScreenToClient)(HWND, LPPOINT);
static BOOL (WINAPI* u_GetCursorPos)(LPPOINT);
static BOOL (WINAPI* u_SetCursorPos)(int, int);
static LRESULT (WINAPI* u_CallWindowProcA)(WNDPROC, HWND, UINT, WPARAM, LPARAM);
static LRESULT (WINAPI* u_DefWindowProcA)(HWND, UINT, WPARAM, LPARAM);
static int (WINAPI* u_MapWindowPoints)(HWND, HWND, LPPOINT, UINT);
static BOOL (WINAPI* u_IsIconic)(HWND);
static BOOL (WINAPI* u_AdjustWindowRectEx)(LPRECT, DWORD, BOOL, DWORD);
static BOOL (WINAPI* u_GetMonitorInfoA)(HMONITOR, LPMONITORINFO);
static HMONITOR (WINAPI* u_MonitorFromWindow)(HWND, DWORD);
static void user32_real(void) {
    HMODULE u = GetModuleHandleA("user32.dll");
    u_SetWindowLongA = (LONG (WINAPI*)(HWND, int, LONG))GetProcAddress(u, "SetWindowLongA");
    u_GetWindowLongA = (LONG (WINAPI*)(HWND, int))GetProcAddress(u, "GetWindowLongA");
    u_SetWindowPos = (BOOL (WINAPI*)(HWND, HWND, int, int, int, int, UINT))GetProcAddress(u, "SetWindowPos");
    u_MoveWindow = (BOOL (WINAPI*)(HWND, int, int, int, int, BOOL))GetProcAddress(u, "MoveWindow");
    u_GetClientRect = (BOOL (WINAPI*)(HWND, LPRECT))GetProcAddress(u, "GetClientRect");
    u_GetWindowRect = (BOOL (WINAPI*)(HWND, LPRECT))GetProcAddress(u, "GetWindowRect");
    u_ClientToScreen = (BOOL (WINAPI*)(HWND, LPPOINT))GetProcAddress(u, "ClientToScreen");
    u_ScreenToClient = (BOOL (WINAPI*)(HWND, LPPOINT))GetProcAddress(u, "ScreenToClient");
    u_GetCursorPos = (BOOL (WINAPI*)(LPPOINT))GetProcAddress(u, "GetCursorPos");
    u_SetCursorPos = (BOOL (WINAPI*)(int, int))GetProcAddress(u, "SetCursorPos");
    u_CallWindowProcA = (LRESULT (WINAPI*)(WNDPROC, HWND, UINT, WPARAM, LPARAM))GetProcAddress(u, "CallWindowProcA");
    u_DefWindowProcA = (LRESULT (WINAPI*)(HWND, UINT, WPARAM, LPARAM))GetProcAddress(u, "DefWindowProcA");
    u_MapWindowPoints = (int (WINAPI*)(HWND, HWND, LPPOINT, UINT))GetProcAddress(u, "MapWindowPoints");
    u_IsIconic = (BOOL (WINAPI*)(HWND))GetProcAddress(u, "IsIconic");
    u_AdjustWindowRectEx = (BOOL (WINAPI*)(LPRECT, DWORD, BOOL, DWORD))GetProcAddress(u, "AdjustWindowRectEx");
    u_GetMonitorInfoA = (BOOL (WINAPI*)(HMONITOR, LPMONITORINFO))GetProcAddress(u, "GetMonitorInfoA");
    u_MonitorFromWindow = (HMONITOR (WINAPI*)(HWND, DWORD))GetProcAddress(u, "MonitorFromWindow");
}

/* ---- the presenter ------------------------------------------------------- */
typedef IDirect3D9* (WINAPI *create9_fn)(UINT);
typedef HRESULT (STDMETHODCALLTYPE *createdev_fn)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD,
                                                  D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
typedef HRESULT (STDMETHODCALLTYPE *reset_fn)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
typedef HRESULT (STDMETHODCALLTYPE *scpresent_fn)(IDirect3DSwapChain9*, const RECT*, const RECT*, HWND,
                                                  const RGNDATA*, DWORD);
typedef HRESULT (STDMETHODCALLTYPE *present_fn)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
typedef HRESULT (WINAPI *compile_fn)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR,
                                     UINT, UINT, ID3DBlob**, ID3DBlob**);

static create9_fn real_create9;
static createdev_fn real_createdev;
static reset_fn real_reset;
static scpresent_fn real_scpresent;
static present_fn real_present;

static struct {
    IDirect3DDevice9* dev;
    HWND hwnd;
    UINT interval;                       /* the wrapper's presentation interval */
    IDirect3DSwapChain9* sc; int scw, sch;
    IDirect3DTexture9* tex; int tw, th; D3DFORMAT tf;
    IDirect3DVertexShader9* vs;
    IDirect3DPixelShader9* ps;
    IDirect3DVertexDeclaration9* decl;
    IDirect3DStateBlock9* sb;
    int shaders_tried, failed;
    volatile int owned;                  /* the window is ours: layout, keys, mapping */
    volatile int gw, gh;                 /* the game's picture */
    volatile int rx, ry, rw, rh;         /* where it is in the client area */
    WNDPROC orig;
    int in_layout;
} P;

static const char k_hlsl[] =
"float4 sd : register(c0);\n"          /* src.xy, dst.xy */
"float4 ml : register(c1);\n"          /* mode, look */
"sampler2D s_lin : register(s0);\n"
"sampler2D s_pt : register(s1);\n"
"struct V { float4 pos : POSITION; float2 uv : TEXCOORD0; };\n"
"V vs(float4 p : POSITION, float2 uv : TEXCOORD0) { V o; o.pos = p; o.uv = uv; return o; }\n"
"float3 nearest(float2 u) { float2 src = sd.xy; return tex2Dlod(s_pt, float4((floor(u * src) + 0.5) / src, 0, 0)).rgb; }\n"
"float3 sharp(float2 u) {\n"
"  float2 src = sd.xy, dst = sd.zw;\n"
"  float2 scale = max(dst / src, 1.0);\n"
"  float2 texel = u * src, fl = floor(texel), c = frac(texel) - 0.5;\n"
"  float2 range = 0.5 - 0.5 / scale;\n"
"  float2 f = (c - clamp(c, -range, range)) * scale + 0.5;\n"
"  return tex2Dlod(s_lin, float4((fl + f) / src, 0, 0)).rgb;\n"
"}\n"
"float3 crt(float2 u, float2 px) {\n"
"  float2 src = sd.xy, dst = sd.zw;\n"
"  float k = saturate((dst.y / src.y - 1.5) / 1.5);\n"
"  float3 col = sharp(u);\n"
"  float d = frac(u.y * src.y) - 0.5;\n"
"  float beam = lerp(1.0, exp(-d * d * 8.0) * 1.6, k);\n"
"  float m = fmod(floor(px.x), 3.0);\n"
"  float3 mask = m < 0.5 ? float3(1.25, 0.87, 0.87) : m < 1.5 ? float3(0.87, 1.25, 0.87) : float3(0.87, 0.87, 1.25);\n"
"  return col * beam * lerp(float3(1, 1, 1), mask, k);\n"
"}\n"
"float4 ps(float2 uv : TEXCOORD0, float2 px : VPOS) : COLOR {\n"
"  float3 c;\n"
"  if (ml.x < 0.5) c = sharp(uv);\n"
"  else if (ml.x < 1.5) c = tex2Dlod(s_lin, float4(uv, 0, 0)).rgb;\n"
"  else if (ml.x < 2.5) c = crt(uv, px);\n"
"  else c = nearest(uv);\n"
"  if (ml.y > 0.5) {\n"
"    float l = dot(c, float3(0.299, 0.587, 0.114));\n"
"    c = lerp(float3(l, l, l), c, 1.3);\n"
"    c = saturate((c - 0.5) * 1.08 + 0.5);\n"
"  }\n"
"  return float4(saturate(c), 1.0);\n"
"}\n";

static int make_shaders(IDirect3DDevice9* dev) {
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    compile_fn compile = dc ? (compile_fn)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!compile) { fprintf(stderr, "[display] no d3dcompiler_47.dll: GOG's presentation\n"); return 0; }
    ID3DBlob *vb = NULL, *pb = NULL, *err = NULL;
    if (FAILED(compile(k_hlsl, sizeof k_hlsl - 1, "present", NULL, NULL, "vs", "vs_3_0", 0, 0, &vb, &err)) ||
        FAILED(compile(k_hlsl, sizeof k_hlsl - 1, "present", NULL, NULL, "ps", "ps_3_0", 0, 0, &pb, &err))) {
        fprintf(stderr, "[display] shader: %s\n", err ? (const char*)ID3D10Blob_GetBufferPointer(err) : "?");
        return 0;
    }
    HRESULT h1 = IDirect3DDevice9_CreateVertexShader(dev, (const DWORD*)ID3D10Blob_GetBufferPointer(vb), &P.vs);
    HRESULT h2 = IDirect3DDevice9_CreatePixelShader(dev, (const DWORD*)ID3D10Blob_GetBufferPointer(pb), &P.ps);
    ID3D10Blob_Release(vb);
    ID3D10Blob_Release(pb);
    static const D3DVERTEXELEMENT9 el[] = {
        { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
        { 0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
        D3DDECL_END()
    };
    HRESULT h3 = IDirect3DDevice9_CreateVertexDeclaration(dev, el, &P.decl);
    HRESULT h4 = IDirect3DDevice9_CreateStateBlock(dev, D3DSBT_ALL, &P.sb);
    if (FAILED(h1) || FAILED(h2) || FAILED(h3) || FAILED(h4)) {
        fprintf(stderr, "[display] shaders %08lX %08lX %08lX %08lX: GOG's presentation\n", h1, h2, h3, h4);
        return 0;
    }
    return 1;
}

static void release_default(void) {     /* D3DPOOL_DEFAULT: before a Reset */
    if (P.sc) { IDirect3DSwapChain9_Release(P.sc); P.sc = NULL; }
    if (P.tex) { IDirect3DTexture9_Release(P.tex); P.tex = NULL; }
    if (P.sb) { IDirect3DStateBlock9_Release(P.sb); P.sb = NULL; }
    P.scw = P.sch = P.tw = P.th = 0;
}

static void place_picture(int cw, int ch) {
    int sw = P.gw, sh = P.gh, w, h;
    if (g_scale == S_INTEGER && sw <= cw && sh <= ch) {
        int k = cw / sw < ch / sh ? cw / sw : ch / sh;
        w = sw * k; h = sh * k;
    } else if ((long long)cw * sh > (long long)ch * sw) {
        h = ch; w = (int)((long long)ch * sw / sh);
    } else {
        w = cw; h = (int)((long long)cw * sh / sw);
    }
    P.rw = w; P.rh = h; P.rx = (cw - w) / 2; P.ry = (ch - h) / 2;
}

/* ---- the window: layout and messages ------------------------------------ */
static LRESULT CALLBACK my_wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp);

static void apply_layout(void) {
    HWND w = P.hwnd;
    MONITORINFO mi = { sizeof mi };
    u_GetMonitorInfoA(u_MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi);
    P.in_layout = 1;
    LONG ex = u_GetWindowLongA(w, GWL_EXSTYLE) & ~WS_EX_TOPMOST;
    if (g_fullscreen) {
        RECT m = mi.rcMonitor;
        u_SetWindowLongA(w, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        u_SetWindowLongA(w, GWL_EXSTYLE, ex & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME));
        u_SetWindowPos(w, HWND_NOTOPMOST, m.left, m.top, m.right - m.left, m.bottom - m.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    } else {
        RECT a = mi.rcWork;
        int aw = a.right - a.left, ah = a.bottom - a.top;
        int gw = P.gw > 0 ? P.gw : 800, gh = P.gh > 0 ? P.gh : 600;
        int k = 1;                        /* the largest whole multiple in 90% of the work area */
        while (gw * (k + 1) <= aw * 9 / 10 && gh * (k + 1) <= ah * 9 / 10) k++;
        RECT r = { 0, 0, gw * k, gh * k };
        DWORD st = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
        u_AdjustWindowRectEx(&r, st, FALSE, ex);
        int ww = r.right - r.left, wh = r.bottom - r.top;
        u_SetWindowLongA(w, GWL_STYLE, st);
        u_SetWindowLongA(w, GWL_EXSTYLE, ex);
        u_SetWindowPos(w, HWND_NOTOPMOST, a.left + (aw - ww) / 2, a.top + (ah - wh) / 2, ww, wh,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    }
    P.in_layout = 0;
    RECT wr, cr;
    u_GetWindowRect(w, &wr);
    u_GetClientRect(w, &cr);
        fprintf(stderr, "[display] %s: window %ld,%ld %ldx%ld, picture area %ldx%ld\n", g_fullscreen ? "fullscreen" : "windowed",
            wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top, cr.right, cr.bottom);
}

static void client_to_game(int cx, int cy, int* gx, int* gy) {
    if (!P.rw || !P.rh) { *gx = cx; *gy = cy; return; }
    int x = (int)((long long)(cx - P.rx) * P.gw / P.rw);
    int y = (int)((long long)(cy - P.ry) * P.gh / P.rh);
    *gx = x < 0 ? 0 : x >= P.gw ? P.gw - 1 : x;
    *gy = y < 0 ? 0 : y >= P.gh ? P.gh - 1 : y;
}

static void game_to_client(int gx, int gy, int* cx, int* cy) {
    if (!P.gw || !P.gh) { *cx = gx; *cy = gy; return; }
    *cx = P.rx + (int)(((long long)gx * 2 + 1) * P.rw / (2 * P.gw));
    *cy = P.ry + (int)(((long long)gy * 2 + 1) * P.rh / (2 * P.gh));
}

static POINT client_origin(void) {
    POINT o = { 0, 0 };
    u_ClientToScreen(P.hwnd, &o);
    return o;
}

/* Focus and mouse, for the log: what the game is told and what it asks. */
static volatile LONG g_mmoves, g_gcp;
static volatile int g_last_gx, g_last_gy, g_gcp_x, g_gcp_y;

static void focus_log(UINT m, WPARAM wp, LPARAM lp) {
    const char* n = NULL;
    switch (m) {
    case WM_ACTIVATE: n = "WM_ACTIVATE"; break;
    case WM_ACTIVATEAPP: n = "WM_ACTIVATEAPP"; break;
    case WM_SETFOCUS: n = "WM_SETFOCUS"; break;
    case WM_KILLFOCUS: n = "WM_KILLFOCUS"; break;
    case WM_CAPTURECHANGED: n = "WM_CAPTURECHANGED"; break;
    case WM_ENABLE: n = "WM_ENABLE"; break;
    case WM_SHOWWINDOW: n = "WM_SHOWWINDOW"; break;
    case WM_CANCELMODE: n = "WM_CANCELMODE"; break;
    case WM_MOUSEACTIVATE: n = "WM_MOUSEACTIVATE"; break;
    }
    if (n) fprintf(stderr, "[focus] %s %u %08lX (foreground %s, enabled %d, capture %p)\n", n, (unsigned)wp, (long)lp,
                   GetForegroundWindow() == P.hwnd ? "game" : "other", IsWindowEnabled(P.hwnd), (void*)GetCapture());
}

/* every 3 s while running, when something changed */
static void mouse_report(void) {
    static DWORD next; static LONG lm, lg; static int lfg = -1;
    DWORD now = GetTickCount();
    if ((int)(now - next) < 0) return;
    next = now + 3000;
    int fg = GetForegroundWindow() == P.hwnd;
    LONG mm = g_mmoves, gc = g_gcp;
    if (mm == lm && gc == lg && fg == lfg) return;
    POINT c; u_GetCursorPos(&c);
    POINT o = client_origin();
    RECT cl; GetClipCursor(&cl);
    fprintf(stderr, "[mouse] moves %ld, GetCursorPos %ld (last %d,%d), last move %d,%d; cursor at client %ld,%ld; "
                    "foreground %s, enabled %d, capture %p, clip %ld,%ld-%ld,%ld\n",
            mm - lm, gc - lg, g_gcp_x, g_gcp_y, g_last_gx, g_last_gy, c.x - o.x, c.y - o.y, fg ? "game" : "other",
            IsWindowEnabled(P.hwnd), (void*)GetCapture(), cl.left, cl.top, cl.right, cl.bottom);
    lm = mm; lg = gc; lfg = fg;
}

static LRESULT CALLBACK my_wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (!P.owned) return u_CallWindowProcA(P.orig, w, m, wp, lp);
    focus_log(m, wp, lp);
    switch (m) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
        int down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN, first = down && !(lp & 0x40000000);
        int alt_enter = wp == VK_RETURN && (lp & 0x20000000);
        if ((wp == VK_F11 && !(GetKeyState(VK_CONTROL) & 0x8000)) || alt_enter) {   /* Ctrl+F11: the host's dump */
            if (first) {
                g_fullscreen = !g_fullscreen;
                save_settings();
                apply_layout();
                printf("[display] %s\n", g_fullscreen ? "fullscreen" : "windowed");
            }
            return 0;
        }
        if (wp == VK_F12 || wp == VK_F9) {
            if (first) {
                if (wp == VK_F12) g_scale = (g_scale + 1) % S_COUNT;
                else g_vivid = !g_vivid;
                save_settings();
                printf("[display] %s, %s\n", k_scale[g_scale], g_vivid ? "vivid" : "natural");
            }
            return 0;
        }
        break;
    }
    case WM_SYSCHAR:
        if (wp == VK_RETURN) return 0;    /* Alt+Enter's beep */
        break;
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK: case WM_MBUTTONDOWN:
    case WM_MBUTTONUP: case WM_MBUTTONDBLCLK: case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK: {
        int gx, gy;
        client_to_game((short)LOWORD(lp), (short)HIWORD(lp), &gx, &gy);
        lp = MAKELPARAM(gx, gy);
        InterlockedIncrement(&g_mmoves);
        g_last_gx = gx; g_last_gy = gy;
        break;
    }
    /* The frame is ours: the game sees neither its size nor its moves. */
    case WM_SIZE: case WM_MOVE: case WM_WINDOWPOSCHANGING: case WM_WINDOWPOSCHANGED:
    case WM_GETMINMAXINFO: case WM_STYLECHANGING: case WM_STYLECHANGED:
    case WM_ENTERSIZEMOVE: case WM_EXITSIZEMOVE: case WM_SIZING: case WM_MOVING:
        return u_DefWindowProcA(w, m, wp, lp);
    case WM_SETCURSOR:
        if (LOWORD(lp) != HTCLIENT) return u_DefWindowProcA(w, m, wp, lp);
        break;
    case WM_SYSCOMMAND:
        switch (wp & 0xFFF0) {
        case SC_SIZE: case SC_MOVE: case SC_MAXIMIZE: case SC_RESTORE: case SC_MINIMIZE:
            return u_DefWindowProcA(w, m, wp, lp);
        }
        break;
    default:
        if (m >= WM_NCCREATE && m <= WM_NCMBUTTONDBLCLK && m != WM_NCACTIVATE && !g_fullscreen)
            return u_DefWindowProcA(w, m, wp, lp);
        break;
    }
    return u_CallWindowProcA(P.orig, w, m, wp, lp);
}

static void take_window(void) {
    P.orig = (WNDPROC)(LONG_PTR)u_GetWindowLongA(P.hwnd, GWLP_WNDPROC);
    u_SetWindowLongA(P.hwnd, GWLP_WNDPROC, (LONG_PTR)my_wndproc);
    P.owned = 1;
    apply_layout();
}

/* ---- the frame ----------------------------------------------------------- */
static int ensure(IDirect3DDevice9* dev, int gw, int gh, D3DFORMAT fmt, int cw, int ch) {
    if (!P.shaders_tried) {
        P.shaders_tried = 1;
        if (!make_shaders(dev)) { P.failed = 1; return 0; }
    }
    if (P.failed || !P.vs || !P.ps) return 0;
    if (!P.sb && FAILED(IDirect3DDevice9_CreateStateBlock(dev, D3DSBT_ALL, &P.sb))) return 0;
    if (!P.tex || P.tw != gw || P.th != gh || P.tf != fmt) {
        if (P.tex) { IDirect3DTexture9_Release(P.tex); P.tex = NULL; }
        if (FAILED(IDirect3DDevice9_CreateTexture(dev, gw, gh, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT,
                                                  &P.tex, NULL))) {
            fprintf(stderr, "[display] no %dx%d render texture (format %d): GOG's presentation\n", gw, gh, fmt);
            P.failed = 1;
            return 0;
        }
        P.tw = gw; P.th = gh; P.tf = fmt;
    }
    if (!P.sc || P.scw != cw || P.sch != ch) {
        if (P.sc) { IDirect3DSwapChain9_Release(P.sc); P.sc = NULL; }
        D3DPRESENT_PARAMETERS pp = { 0 };
        pp.BackBufferWidth = cw;
        pp.BackBufferHeight = ch;
        pp.BackBufferFormat = D3DFMT_X8R8G8B8;
        pp.BackBufferCount = 1;
        pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
        pp.hDeviceWindow = P.hwnd;
        pp.Windowed = TRUE;
        pp.PresentationInterval = P.interval;
        HRESULT hr = IDirect3DDevice9_CreateAdditionalSwapChain(dev, &pp, &P.sc);
        if (FAILED(hr)) {
            fprintf(stderr, "[display] no %dx%d swap chain (%08lX): GOG's presentation\n", cw, ch, hr);
            P.failed = 1;
            return 0;
        }
        P.scw = cw; P.sch = ch;
    }
    return 1;
}

/* 1: our picture went to the window; 0: the wrapper's present should run. */
static int draw_frame(IDirect3DDevice9* dev, IDirect3DSurface9* bb) {
    D3DSURFACE_DESC bd;
    IDirect3DSurface9_GetDesc(bb, &bd);
    RECT cr;
    if (!u_GetClientRect(P.hwnd, &cr) || cr.right <= 0 || cr.bottom <= 0 || u_IsIconic(P.hwnd)) return 0;
    int cw = cr.right, ch = cr.bottom;
    if (!ensure(dev, bd.Width, bd.Height, bd.Format, cw, ch)) return 0;
    P.gw = bd.Width; P.gh = bd.Height;
    place_picture(cw, ch);

    IDirect3DSurface9 *ts = NULL, *scb = NULL, *rt0 = NULL, *ds = NULL;
    IDirect3DTexture9_GetSurfaceLevel(P.tex, 0, &ts);
    HRESULT hr = IDirect3DDevice9_StretchRect(dev, bb, NULL, ts, NULL, D3DTEXF_NONE);
    IDirect3DSurface9_Release(ts);
    if (FAILED(hr)) return 0;
    if (FAILED(IDirect3DSwapChain9_GetBackBuffer(P.sc, 0, D3DBACKBUFFER_TYPE_MONO, &scb))) return 0;

    IDirect3DStateBlock9_Capture(P.sb);
    IDirect3DDevice9_GetRenderTarget(dev, 0, &rt0);
    IDirect3DDevice9_GetDepthStencilSurface(dev, &ds);

    IDirect3DDevice9_SetRenderTarget(dev, 0, scb);
    IDirect3DDevice9_SetDepthStencilSurface(dev, NULL);
    D3DVIEWPORT9 full = { 0, 0, (DWORD)cw, (DWORD)ch, 0.0f, 1.0f };
    IDirect3DDevice9_SetViewport(dev, &full);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0, 0, 0), 1.0f, 0);
    D3DVIEWPORT9 vp = { (DWORD)P.rx, (DWORD)P.ry, (DWORD)P.rw, (DWORD)P.rh, 0.0f, 1.0f };
    IDirect3DDevice9_SetViewport(dev, &vp);

    static const struct { D3DRENDERSTATETYPE s; DWORD v; } rs[] = {
        { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_ALPHABLENDENABLE, FALSE },
        { D3DRS_ALPHATESTENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_STENCILENABLE, FALSE },
        { D3DRS_COLORWRITEENABLE, 0xF }, { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_FOGENABLE, FALSE },
        { D3DRS_FILLMODE, D3DFILL_SOLID }, { D3DRS_CLIPPING, TRUE }, { D3DRS_CLIPPLANEENABLE, 0 },
    };
    for (unsigned i = 0; i < sizeof rs / sizeof rs[0]; i++) IDirect3DDevice9_SetRenderState(dev, rs[i].s, rs[i].v);
    for (int s = 0; s < 2; s++) {
        IDirect3DDevice9_SetTexture(dev, s, (IDirect3DBaseTexture9*)P.tex);
        DWORD f = s == 0 ? D3DTEXF_LINEAR : D3DTEXF_POINT;
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MINFILTER, f);
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MAGFILTER, f);
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        IDirect3DDevice9_SetSamplerState(dev, s, D3DSAMP_SRGBTEXTURE, FALSE);
    }
    IDirect3DDevice9_SetVertexDeclaration(dev, P.decl);
    IDirect3DDevice9_SetVertexShader(dev, P.vs);
    IDirect3DDevice9_SetPixelShader(dev, P.ps);
    float c[8] = { (float)P.gw, (float)P.gh, (float)P.rw, (float)P.rh,
                   (float)(g_scale == S_INTEGER ? S_NEAREST : g_scale), (float)g_vivid, 0, 0 };
    IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, c, 2);
    /* a quad over the viewport, half a pixel up-left (Direct3D 9's texel centers) */
    float hx = 1.0f / P.rw, hy = 1.0f / P.rh;
    float v[4][6] = {
        { -1 - hx,  1 + hy, 0, 1, 0, 0 }, { 1 - hx,  1 + hy, 0, 1, 1, 0 },
        { -1 - hx, -1 + hy, 0, 1, 0, 1 }, { 1 - hx, -1 + hy, 0, 1, 1, 1 },
    };
    int began = SUCCEEDED(IDirect3DDevice9_BeginScene(dev));
    IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof v[0]);
    if (began) IDirect3DDevice9_EndScene(dev);

    IDirect3DDevice9_SetRenderTarget(dev, 0, rt0);
    IDirect3DDevice9_SetDepthStencilSurface(dev, ds);
    IDirect3DStateBlock9_Apply(P.sb);
    if (rt0) IDirect3DSurface9_Release(rt0);
    if (ds) IDirect3DSurface9_Release(ds);
    IDirect3DSurface9_Release(scb);
    return 1;
}

/* DSP_SHOT=seconds,file.bmp (testing): the presented picture, once, as a BMP. */
static void save_rt(IDirect3DDevice9* dev, IDirect3DSurface9* rt, const char* file) {
    IDirect3DSurface9* mem = NULL;
    D3DSURFACE_DESC d;
    IDirect3DSurface9_GetDesc(rt, &d);
    if (SUCCEEDED(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &mem, NULL)) &&
        SUCCEEDED(IDirect3DDevice9_GetRenderTargetData(dev, rt, mem))) {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(IDirect3DSurface9_LockRect(mem, &lr, NULL, D3DLOCK_READONLY))) {
            FILE* f = fopen(file, "wb");
            if (f) {
                BITMAPFILEHEADER fh = { 0x4D42 };
                BITMAPINFOHEADER ih = { sizeof ih, (LONG)d.Width, -(LONG)d.Height, 1, 32, BI_RGB };
                fh.bfOffBits = sizeof fh + sizeof ih;
                fh.bfSize = fh.bfOffBits + d.Width * d.Height * 4;
                fwrite(&fh, sizeof fh, 1, f);
                fwrite(&ih, sizeof ih, 1, f);
                for (UINT y = 0; y < d.Height; y++) fwrite((uint8_t*)lr.pBits + y * lr.Pitch, d.Width * 4, 1, f);
                fclose(f);
                fprintf(stderr, "[display] shot %ux%u fmt %d -> %s\n", d.Width, d.Height, d.Format, file);
            }
            IDirect3DSurface9_UnlockRect(mem);
        }
    } else fprintf(stderr, "[display] shot of %s failed\n", file);
    if (mem) IDirect3DSurface9_Release(mem);
}

/* DSP_SHOT=seconds,file.bmp (testing): the presented picture, once, as a BMP,
 * and the game's picture as copied (file.src.bmp). */
static void maybe_shot(IDirect3DDevice9* dev) {
    static DWORD at; static char file[MAX_PATH]; static int state;
    if (state == 0) {
        const char* e = getenv("DSP_SHOT");
        const char* c = e ? strchr(e, ',') : NULL;
        if (!c) { state = 2; return; }
        at = GetTickCount() + (DWORD)(atof(e) * 1000);
        snprintf(file, sizeof file, "%s", c + 1);
        state = 1;
    }
    if (state != 1 || (int)(GetTickCount() - at) < 0) return;
    state = 2;
    IDirect3DSurface9* bb = NULL;
    if (SUCCEEDED(IDirect3DSwapChain9_GetBackBuffer(P.sc, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) {
        save_rt(dev, bb, file);
        IDirect3DSurface9_Release(bb);
    }
    IDirect3DSurface9* ts = NULL;
    if (SUCCEEDED(IDirect3DTexture9_GetSurfaceLevel(P.tex, 0, &ts))) {
        char f2[MAX_PATH];
        snprintf(f2, sizeof f2, "%s.src.bmp", file);
        save_rt(dev, ts, f2);
        IDirect3DSurface9_Release(ts);
    }
}

static int g_in_present;

/* sc: the swap chain the wrapper presents (NULL: the device's implicit one). */
static HRESULT our_present(IDirect3DDevice9* dev, IDirect3DSwapChain9* sc, int* done) {
    *done = 0;
    if (!g_enabled || P.failed || !P.hwnd || g_in_present) return S_OK;
    IDirect3DSurface9* bb = NULL;
    HRESULT hr = sc ? IDirect3DSwapChain9_GetBackBuffer(sc, 0, D3DBACKBUFFER_TYPE_MONO, &bb)
                    : IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    if (FAILED(hr) || !bb) return S_OK;
    g_in_present = 1;
    int ok = draw_frame(dev, bb);
    IDirect3DSurface9_Release(bb);
    if (!ok) { g_in_present = 0; return S_OK; }
    if (!P.owned) {
        take_window();
        fprintf(stderr, "[display] the game draws at %dx%d, presented into the window (%s, %s, %s)\n", P.gw, P.gh,
                k_scale[g_scale], g_vivid ? "vivid" : "natural", g_fullscreen ? "fullscreen" : "windowed");
    }
    *done = 1;
    maybe_shot(dev);
    mouse_report();
    hr = real_scpresent(P.sc, NULL, NULL, NULL, NULL, 0);
    g_in_present = 0;
    return hr;
}

static HRESULT STDMETHODCALLTYPE my_scpresent(IDirect3DSwapChain9* sc, const RECT* src, const RECT* dst,
                                              HWND win, const RGNDATA* dirty, DWORD fl) {
    if (sc != P.sc && !g_in_present) {
        IDirect3DDevice9* dev = NULL;
        if (SUCCEEDED(IDirect3DSwapChain9_GetDevice(sc, &dev)) && dev) {
            int done = 0;
            HRESULT hr = dev == P.dev ? our_present(dev, sc, &done) : S_OK;
            IDirect3DDevice9_Release(dev);
            if (done) return hr;
        }
    }
    return real_scpresent(sc, src, dst, win, dirty, fl);
}

static HRESULT STDMETHODCALLTYPE my_present(IDirect3DDevice9* dev, const RECT* src, const RECT* dst,
                                            HWND win, const RGNDATA* dirty) {
    int done = 0;
    HRESULT hr = dev == P.dev ? our_present(dev, NULL, &done) : S_OK;
    return done ? hr : real_present(dev, src, dst, win, dirty);
}

static HRESULT STDMETHODCALLTYPE my_reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
    if (dev == P.dev) release_default();
    HRESULT hr = real_reset(dev, pp);
    if (pp) fprintf(stderr, "[d3d9] Reset %ux%u windowed %d -> %08lX\n", pp->BackBufferWidth, pp->BackBufferHeight,
                    pp->Windowed, hr);
    return hr;
}

static void* patch_slot(void** vtbl, int i, void* fn) {
    DWORD old;
    void* prev = vtbl[i];
    if (prev == fn) return NULL;
    VirtualProtect(&vtbl[i], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    vtbl[i] = fn;
    VirtualProtect(&vtbl[i], sizeof(void*), old, &old);
    return prev;
}

static HRESULT STDMETHODCALLTYPE my_createdev(IDirect3D9* d3d, UINT ad, D3DDEVTYPE t, HWND focus, DWORD fl,
                                              D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
    HRESULT hr = real_createdev(d3d, ad, t, focus, fl, pp, out);
    if (pp) fprintf(stderr, "[d3d9] CreateDevice %ux%u windowed %d -> %08lX\n", pp->BackBufferWidth,
                    pp->BackBufferHeight, pp->Windowed, hr);
    if (SUCCEEDED(hr) && out && *out && pp) {
        if (P.dev && P.dev != *out) {     /* a new device: start over (the window stays ours) */
            release_default();
            if (P.vs) { IDirect3DVertexShader9_Release(P.vs); P.vs = NULL; }
            if (P.ps) { IDirect3DPixelShader9_Release(P.ps); P.ps = NULL; }
            if (P.decl) { IDirect3DVertexDeclaration9_Release(P.decl); P.decl = NULL; }
            P.shaders_tried = 0;
        }
        P.dev = *out;
        P.hwnd = pp->hDeviceWindow ? pp->hDeviceWindow : focus;
        P.interval = pp->PresentationInterval;
        if (!pp->Windowed) {
            fprintf(stderr, "[display] the wrapper went fullscreen (dxcfg.ini beside the program?): GOG's presentation\n");
            P.failed = 1;
        }
        void** vt = *(void***)*out;
        void* p = patch_slot(vt, 17, (void*)my_present);   /* IDirect3DDevice9::Present */
        if (p) real_present = (present_fn)p;
        p = patch_slot(vt, 16, (void*)my_reset);           /* IDirect3DDevice9::Reset */
        if (p) real_reset = (reset_fn)p;
        IDirect3DSwapChain9* sc = NULL;
        if (SUCCEEDED(IDirect3DDevice9_GetSwapChain(*out, 0, &sc)) && sc) {
            p = patch_slot(*(void***)sc, 3, (void*)my_scpresent);   /* IDirect3DSwapChain9::Present */
            if (p) real_scpresent = (scpresent_fn)p;
            IDirect3DSwapChain9_Release(sc);
        }
    }
    return hr;
}

static IDirect3D9* WINAPI my_create9(UINT sdk) {
    IDirect3D9* d3d = real_create9(sdk);
    if (d3d) {
        void* p = patch_slot(*(void***)d3d, 16, (void*)my_createdev);   /* IDirect3D9::CreateDevice */
        if (p) real_createdev = (createdev_fn)p;
    }
    return d3d;
}

static void* patch_import(HMODULE m, const char* dll, const char* name, void* fn) {
    uint8_t* base = (uint8_t*)m;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dd.VirtualAddress) return NULL;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dd.VirtualAddress); d->Name; d++) {
        if (_stricmp((const char*)(base + d->Name), dll)) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA* iat = (IMAGE_THUNK_DATA*)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, name)) continue;
            DWORD old;
            void* prev = (void*)iat->u1.Function;
            VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
            iat->u1.Function = (uintptr_t)fn;
            VirtualProtect(&iat->u1.Function, sizeof(void*), old, &old);
            return prev;
        }
    }
    return NULL;
}

void d3dh_install(void) {
    if (!g_enabled) return;
    user32_real();
    HMODULE dd = GetModuleHandleA("ddraw.dll");
    if (!dd) { fprintf(stderr, "[display] ddraw.dll not loaded: GOG's presentation\n"); return; }
    void* p = patch_import(dd, "d3d9.dll", "Direct3DCreate9", (void*)my_create9);
    if (p) real_create9 = (create9_fn)p;
    else fprintf(stderr, "[display] ddraw.dll does not import Direct3DCreate9: GOG's presentation\n");
}

/* ---- the game's view of its window and the mouse (shims) ---------------- */
static int mapping(uint32_t hwnd) { return P.owned && P.gw > 0 && (HWND)(uintptr_t)hwnd == P.hwnd; }

/* The game's screen: its picture at 0,0 and of the picture's size, wherever
 * the window really is. The game keeps its window's rectangle and refreshes it
 * only on WM_MOVE/WM_SIZE, which it no longer sees (the frame is ours), so a
 * fixed place is the only one its rectangle stays right for. Its window was at
 * 0,0 and of its picture's size before the frame became ours, too. */
#define VX 0
#define VY 0

static void shim_GetCursorPos(void) {
    POINT* p = (POINT*)(uintptr_t)ARG(0);
    POINT s;
    BOOL ok = u_GetCursorPos(&s);
    if (ok && P.owned && P.gw > 0) {
        POINT o = client_origin();
        int gx, gy;
        client_to_game(s.x - o.x, s.y - o.y, &gx, &gy);
        s.x = VX + gx; s.y = VY + gy;
    }
    InterlockedIncrement(&g_gcp);
    g_gcp_x = s.x; g_gcp_y = s.y;
    if (p) *p = s;
    g_eax = ok;
    g_esp += 4 + 4;
}

static void shim_SetCursorPos(void) {
    int x = (int)ARG(0), y = (int)ARG(1);
    if (P.owned && P.gw > 0) {
        POINT o = client_origin();
        int cx, cy;
        game_to_client(x - VX, y - VY, &cx, &cy);
        x = o.x + cx; y = o.y + cy;
    }
    g_eax = u_SetCursorPos(x, y);
    g_esp += 4 + 8;
}

static void shim_ScreenToClient(void) {
    uint32_t h = ARG(0);
    POINT* p = (POINT*)(uintptr_t)ARG(1);
    if (mapping(h) && p) {
        POINT o = { VX, VY };
        p->x -= o.x; p->y -= o.y;
        g_eax = 1;
    } else g_eax = u_ScreenToClient((HWND)(uintptr_t)h, p);
    g_esp += 4 + 8;
}

static void shim_ClientToScreen(void) {
    uint32_t h = ARG(0);
    POINT* p = (POINT*)(uintptr_t)ARG(1);
    if (mapping(h) && p) {
        POINT o = { VX, VY };
        p->x += o.x; p->y += o.y;
        g_eax = 1;
    } else g_eax = u_ClientToScreen((HWND)(uintptr_t)h, p);
    g_esp += 4 + 8;
}

static void shim_GetClientRect(void) {
    uint32_t h = ARG(0);
    RECT* r = (RECT*)(uintptr_t)ARG(1);
    if (mapping(h) && r) { r->left = r->top = 0; r->right = P.gw; r->bottom = P.gh; g_eax = 1; }
    else g_eax = u_GetClientRect((HWND)(uintptr_t)h, r);
    g_esp += 4 + 8;
}

static void shim_GetWindowRect(void) {
    uint32_t h = ARG(0);
    RECT* r = (RECT*)(uintptr_t)ARG(1);
    if (mapping(h) && r) {
        POINT o = { VX, VY };
        r->left = o.x; r->top = o.y; r->right = o.x + P.gw; r->bottom = o.y + P.gh;
        g_eax = 1;
    } else g_eax = u_GetWindowRect((HWND)(uintptr_t)h, r);
    g_esp += 4 + 8;
}

static void shim_MapWindowPoints(void) {
    uint32_t from = ARG(0), to = ARG(1);
    POINT* pts = (POINT*)(uintptr_t)ARG(2);
    UINT n = ARG(3);
    int f = mapping(from), t = mapping(to);
    if ((f || t) && (f ? (!to || (HWND)(uintptr_t)to == GetDesktopWindow()) : (!from || (HWND)(uintptr_t)from == GetDesktopWindow()))) {
        POINT o = { VX, VY };
        int dx = f ? o.x : -o.x, dy = f ? o.y : -o.y;
        for (UINT i = 0; pts && i < n; i++) { pts[i].x += dx; pts[i].y += dy; }
        g_eax = (uint32_t)MAKELONG((WORD)dx, (WORD)dy);
    } else g_eax = (uint32_t)u_MapWindowPoints((HWND)(uintptr_t)from, (HWND)(uintptr_t)to, pts, n);
    g_esp += 4 + 16;
}

/* The game placing its own window: ignored once the frame is ours. */
static void shim_SetWindowPos(void) {
    if (P.owned && (HWND)(uintptr_t)ARG(0) == P.hwnd) g_eax = 1;
    else g_eax = u_SetWindowPos((HWND)(uintptr_t)ARG(0), (HWND)(uintptr_t)ARG(1), (int)ARG(2), (int)ARG(3),
                              (int)ARG(4), (int)ARG(5), ARG(6));
    g_esp += 4 + 28;
}

static void shim_MoveWindow(void) {
    if (P.owned && (HWND)(uintptr_t)ARG(0) == P.hwnd) g_eax = 1;
    else g_eax = u_MoveWindow((HWND)(uintptr_t)ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), ARG(5));
    g_esp += 4 + 24;
}

static void shim_SetWindowLongA(void) {
    HWND h = (HWND)(uintptr_t)ARG(0);
    int idx = (int)ARG(1);
    LONG v = (LONG)ARG(2);
    if (P.owned && h == P.hwnd && (idx == GWL_STYLE || idx == GWL_EXSTYLE)) g_eax = (uint32_t)u_GetWindowLongA(h, idx);
    else if (P.owned && h == P.hwnd && idx == GWL_WNDPROC) { g_eax = (uint32_t)(uintptr_t)P.orig; P.orig = (WNDPROC)(uintptr_t)(uint32_t)v; }
    else g_eax = (uint32_t)u_SetWindowLongA(h, idx, v);
    g_esp += 4 + 12;
}

static void shim_GetWindowLongA(void) {
    HWND h = (HWND)(uintptr_t)ARG(0);
    int idx = (int)ARG(1);
    if (P.owned && h == P.hwnd && idx == GWL_WNDPROC) g_eax = (uint32_t)(uintptr_t)P.orig;
    else g_eax = (uint32_t)u_GetWindowLongA(h, idx);
    g_esp += 4 + 8;
}

/* HWND GetForegroundWindow(void). DSP_FOREGROUND=1 (testing from the
 * background): the game's window, as the game draws only when it is in front. */
static void shim_GetForegroundWindow(void) {
    static int fg = -1;
    if (fg < 0) fg = getenv("DSP_FOREGROUND") != NULL;
    HWND h = GetForegroundWindow();
    if (fg && P.hwnd) h = P.hwnd;
    g_eax = (uint32_t)(uintptr_t)h;
    g_esp += 4;
}

native32_shim_t d3dh_shims[] = {
    { "GetForegroundWindow", shim_GetForegroundWindow },
    { "GetCursorPos", shim_GetCursorPos },
    { "SetCursorPos", shim_SetCursorPos },
    { "ScreenToClient", shim_ScreenToClient },
    { "ClientToScreen", shim_ClientToScreen },
    { "GetClientRect", shim_GetClientRect },
    { "GetWindowRect", shim_GetWindowRect },
    { "MapWindowPoints", shim_MapWindowPoints },
    { "SetWindowPos", shim_SetWindowPos },
    { "MoveWindow", shim_MoveWindow },
    { "SetWindowLongA", shim_SetWindowLongA },
    { "GetWindowLongA", shim_GetWindowLongA },
};
const int d3dh_nshims = sizeof d3dh_shims / sizeof d3dh_shims[0];
