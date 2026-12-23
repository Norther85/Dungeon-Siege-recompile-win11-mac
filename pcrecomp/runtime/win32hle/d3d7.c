/*
 * d3d7.c - Direct3D as DirectX 7 has it: IDirect3D7, IDirect3DDevice7 and
 * IDirect3DVertexBuffer7, on the DirectDraw 7 surfaces of ddraw.c.
 *
 * DirectX 7 dropped the viewport, material and light objects (the device
 * holds them) and made a texture a surface; and it does transform and
 * lighting itself, on the card when there is a "T&L HAL". Here the whole
 * fixed-function vertex pipeline is done in C, a draw at a time: world, view
 * and projection (and vertex blending), lights and materials, vertex and
 * table fog, texture coordinate generation and transforms. What comes out
 * is in clip space, mapped onto the render target (gvert_t, d3d_gpu.h), for
 * a GPU renderer's draw(), which clips and rasterises it; without one, the
 * triangles in front of the eye go to d3d_raster.c as d3d.c's do.
 *
 * Three devices are offered, as a GeForce's driver offered them: RGB
 * Emulation, a HAL and a T&L HAL; all three are this code. Two texture
 * stages, as the cards of 2000-2002 had (more go to a second pass).
 *
 * HLE_D3DTRACE=1 prints every call but the draws; =2 the draws too.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
#include "ddraw_int.h"
#include "d3d_raster.h"
#include "d3d_gpu.h"

#define D3D_OK              0u
#define S_FALSE             1u
#define DDERR_INVALIDPARAMS 0x80070057u
#define E_NOINTERFACE       0x80004002u
#define D3DERR_INVALIDSTATEBLOCK 0x88760834u

static int g_trace = -1;
static int trace(void) { if (g_trace < 0) g_trace = getenv("HLE_D3DTRACE") ? atoi(getenv("HLE_D3DTRACE")) : 0; return g_trace; }
#define T(...)  do { if (trace())     fprintf(stderr, "[d3d7] " __VA_ARGS__); } while (0)
#define T2(...) do { if (trace() > 1) fprintf(stderr, "[d3d7] " __VA_ARGS__); } while (0)

static float fl(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

/* ---- the device's state ---- */
#define NRS 256
#define NTSS 32
#define NSTAGES 8
#define NLIGHTS 64
#define NXF 24                                           /* transform states: 1 world .. 3 projection, 4-6 world 1-3, 16-23 texture 0-7 */
typedef struct {
    uint32_t type;                                       /* 1 point, 2 spot, 3 directional */
    float dif[4], spec[4], amb[4], pos[3], dir[3];
    float range, falloff, att0, att1, att2, theta, phi;
    int set, enabled;
} light7_t;
typedef struct { float dif[4], amb[4], spec[4], emi[4], power; } mat7_t;
typedef struct { uint32_t x, y, w, h; float minz, maxz; } vp7_t;

/* A state block: the states it holds, a list of them. */
enum { SB_RS, SB_TSS, SB_XF, SB_TEX, SB_MAT, SB_LIGHT, SB_LIGHTEN, SB_VP, SB_CLIP };
typedef struct { uint8_t kind; uint32_t idx, val; float data[26]; } sbent_t;
typedef struct { sbent_t *e; int n, cap, used; } sblock_t;

typedef struct {
    uint32_t self, target;                               /* the render target's surface object */
    uint32_t rs[NRS];
    uint32_t tss[NSTAGES][NTSS];
    uint32_t tex[NSTAGES];                               /* surface objects, held */
    float xf[NXF][16];
    vp7_t vp;
    mat7_t mat;
    light7_t light[NLIGHTS];
    float clip[6][4];
    int scene;
    sblock_t *recording;                                 /* BeginStateBlock .. EndStateBlock */
    uint32_t draws, tris;
} dev7_t;

#define MAX_DEV 8
static dev7_t *g_devs[MAX_DEV];
#define DEV(o) (g_devs[MEM32((o) + 8)])

typedef struct { uint32_t self, fvf, count, stride, size, data, locks, caps; } vb7_t;   /* in guest memory */
#define VB(o) ((vb7_t *)hle_ptr(MEM32((o) + 8)))

static uint32_t g_vt_d3d7, g_vt_dev7, g_vt_vb7;
static uint32_t g_d3d7;                                  /* the one IDirect3D7 */

static void identity(float *m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }
static void mul(const float *a, const float *b, float *out) {     /* row vectors: a then b */
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    memcpy(out, r, 64);
}

/* ---- the devices offered ----
 * D3DDEVICEDESC7, 236 bytes: dev caps, line and triangle D3DPRIMCAPS (56
 * each), render and z depths, texture limits, guard band, stencil, FVF and
 * texture op caps, stages, lights, max w, the GUID, clip planes, blend
 * matrices, vertex processing caps. */
static const uint8_t IID_RGB[16]   = { 0x60, 0x5C, 0x66, 0xA4, 0x73, 0x26, 0xCF, 0x11, 0xA3, 0x1A, 0x00, 0xAA, 0x00, 0xB9, 0x33, 0x56 };
static const uint8_t IID_HAL[16]   = { 0xE0, 0x3D, 0xE6, 0x84, 0xAA, 0x46, 0xCF, 0x11, 0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E };
static const uint8_t IID_TNL[16]   = { 0x78, 0x9E, 0x04, 0xF5, 0x61, 0x48, 0xD2, 0x11, 0xA4, 0x07, 0x00, 0xA0, 0xC9, 0x06, 0x29, 0xA8 };
static void put_primcaps(uint32_t p) {
    memset(hle_ptr(p), 0, 56);
    MEM32(p) = 56;
    MEM32(p + 4) = 0x02u | 0x04u | 0x08u | 0x10u | 0x20u;                   /* MASKZ LINEPATTERNREP CULLNONE CULLCW CULLCCW */
    MEM32(p + 8) = 0x01u | 0x10u | 0x20u | 0x80u | 0x100u | 0x2000u | 0x4000u | 0x8000u | 0x10000u | 0x100000u | 0x200000u
                 | 0x20000u;                                                 /* DITHER ZTEST SUBPIXEL FOGVERTEX FOGTABLE MIPMAPLODBIAS ZBIAS
                                                                                ZBUFFERLESSHSR FOGRANGE WFOG ZFOG ANISOTROPY */
    MEM32(p + 12) = 0xFF;                                                     /* every z compare */
    MEM32(p + 16) = 0x1FFF, MEM32(p + 20) = 0x1FFF;                          /* every blend */
    MEM32(p + 24) = 0xFF;                                                     /* every alpha compare */
    MEM32(p + 28) = 0x00000008u | 0x00000200u | 0x00004000u | 0x00080000u;  /* gouraud RGB, specular, alpha, fog */
    MEM32(p + 32) = 0x01u | 0x02u | 0x04u | 0x08u | 0x400u;                  /* PERSPECTIVE POW2 ALPHA TRANSPARENCY PROJECTED */
    MEM32(p + 36) = 0x0303033Fu | 0x00000400u | 0x04000000u;                 /* nearest, linear, mipmaps; MIN/MAG anisotropic */
    MEM32(p + 40) = 0xFF;                                                     /* legacy texture blends */
    MEM32(p + 44) = 0x1F;                                                     /* wrap, mirror, clamp, border, independent u/v */
}
static void put_devdesc7(uint32_t d, const uint8_t *guid) {
    memset(hle_ptr(d), 0, 236);
    int hw = guid != IID_RGB, tnl = guid == IID_TNL;
    MEM32(d) = 0x00000001u | 0x00000010u | 0x00000020u | 0x00000040u | 0x00000100u | 0x00000200u | 0x00000400u
             | 0x00000800u | 0x00002000u | 0x00004000u | 0x00008000u | (hw ? 0x00080000u : 0) | (tnl ? 0x00010000u | 0x00020000u : 0)
             | 0x00100000u;                                                  /* float TL, sys/vid memory, execute sys/vid, TL vid, tex
                                                                                sys/vid, drawprimtlvertex, canrenderafterflip, texnonlocal,
                                                                                drawprimitives2(ex), HW raster, HW T&L */
    put_primcaps(d + 4);
    put_primcaps(d + 60);
    MEM32(d + 116) = 0x00000400u | 0x00000100u;                              /* render at 16 and 32 bits */
    MEM32(d + 120) = 0x00000400u | 0x00000200u | 0x00000100u;               /* z at 16, 24, 32 */
    MEM32(d + 124) = 1, MEM32(d + 128) = 1, MEM32(d + 132) = 2048, MEM32(d + 136) = 2048;
    MEM32(d + 140) = 8192, MEM32(d + 144) = 2048, MEM32(d + 148) = 8;       /* repeat, aspect, anisotropy */
    float gb[5] = { -4096, -4096, 4096, 4096, 0 };
    memcpy(hle_ptr(d + 152), gb, 20);
    MEM32(d + 172) = 0;                                                       /* no stencil */
    MEM32(d + 176) = 0x00080008u;                                             /* FVF: eight texture coordinate sets, do not strip elements */
    MEM32(d + 180) = 0x00FFFFFFu & ~(0x00200000u | 0x00400000u);             /* every op but bump mapping */
    MEM16(d + 184) = 2, MEM16(d + 186) = 2;                                   /* two stages, two textures */
    MEM32(d + 188) = tnl ? 8 : 0xFFFFFFFFu;                                   /* active lights */
    uint32_t maxw = 0x47800000u;                                              /* 65536.0 */
    MEM32(d + 192) = maxw;
    memcpy(hle_ptr(d + 196), guid, 16);
    MEM16(d + 212) = 6, MEM16(d + 214) = 4;                                   /* clip planes, blend matrices */
    MEM32(d + 216) = 0x01u | 0x02u | 0x04u | 0x08u | 0x10u | 0x20u;          /* texgen, material source, vertex fog,
                                                                                directional and positional lights, local viewer */
}

/* ---- pixel formats offered ---- */
static void put_pixfmt(uint32_t pf, uint32_t flags, int bits, uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    memset(hle_ptr(pf), 0, 32);
    MEM32(pf) = 32, MEM32(pf + 4) = flags, MEM32(pf + 12) = (uint32_t)bits;
    MEM32(pf + 16) = r, MEM32(pf + 20) = g, MEM32(pf + 24) = b, MEM32(pf + 28) = a;
}

/* ---- IDirect3D7 ---- */
static void d3_QueryInterface(void) {
    uint32_t d1 = MEM32(A32(1));
    if (d1 == 0 || d1 == 0xF5049E77u) { MEM32(A32(2)) = A32(0); MEM32(A32(0) + 4)++; RET(D3D_OK, 3); }
    uint32_t hle_d3d7_query(const uint8_t *iid);
    char s[40];
    hle_guid_string((const uint8_t *)APTR(1), s);
    T("IDirect3D7::QueryInterface %s: not served\n", s);
    MEM32(A32(2)) = 0;
    RET(E_NOINTERFACE, 3);
}
static void d3_Release(void) { uint32_t n = MEM32(A32(0) + 4) ? --MEM32(A32(0) + 4) : 0; RET(n, 1); }
static void d3_EnumDevices(void) {                       /* (this, callback(desc, name, D3DDEVICEDESC7, ctx), ctx) */
    static uint32_t names[3][2];
    static const char *const nm[3][2] = { { "Microsoft Direct3D RGB Software Emulation", "RGB Emulation" },
                                          { "Microsoft Direct3D Hardware acceleration through Direct3D HAL", "Direct3D HAL" },
                                          { "Microsoft Direct3D Hardware Transform and Lighting acceleration capable device",
                                            "Direct3D T&L HAL" } };
    static const uint8_t *const ids[3] = { IID_RGB, IID_HAL, IID_TNL };
    if (!names[0][0])
        for (int i = 0; i < 3; i++) names[i][0] = hle_guest_strdup(nm[i][0]), names[i][1] = hle_guest_strdup(nm[i][1]);
    uint32_t mark = hle_scratch_mark(), desc = hle_scratch(236);
    for (int i = 0; i < 3; i++) {
        put_devdesc7(desc, ids[i]);
        uint32_t a[4] = { names[i][0], names[i][1], desc, A32(2) };
        T("EnumDevices -> %s\n", nm[i][1]);
        if (!hle_call_guest(A32(1), 4, a)) break;        /* D3DENUMRET_CANCEL */
    }
    hle_scratch_release(mark);
    RET(D3D_OK, 3);
}
static void dev_reset(dev7_t *d) {
    memset(d->rs, 0, sizeof d->rs);
    memset(d->tss, 0, sizeof d->tss);
    d->rs[4] = 1;                                        /* TEXTUREPERSPECTIVE */
    d->rs[7] = 1;                                        /* ZENABLE (with a z-buffer) */
    d->rs[8] = 3, d->rs[9] = 2;                          /* FILLMODE solid, SHADEMODE gouraud */
    d->rs[10] = 0x00010000u;                             /* LINEPATTERN */
    d->rs[14] = 1;                                       /* ZWRITEENABLE */
    d->rs[16] = 1;                                       /* LASTPIXEL */
    d->rs[19] = 2, d->rs[20] = 1;                        /* SRCBLEND one, DESTBLEND zero */
    d->rs[22] = 3;                                       /* CULLMODE ccw */
    d->rs[23] = 4;                                       /* ZFUNC lessequal */
    d->rs[25] = 8;                                       /* ALPHAFUNC always */
    d->rs[37] = 0x3F800000u;                             /* FOGEND 1.0 */
    d->rs[38] = 0x3F800000u;                             /* FOGDENSITY 1.0 */
    d->rs[56] = 8, d->rs[58] = d->rs[59] = 0xFFFFFFFFu;  /* STENCILFUNC always, masks */
    d->rs[53] = d->rs[54] = d->rs[55] = 1;               /* STENCIL ops keep */
    d->rs[60] = 0xFFFFFFFFu;                             /* TEXTUREFACTOR */
    d->rs[136] = 1;                                      /* CLIPPING */
    d->rs[137] = 1;                                      /* LIGHTING */
    d->rs[141] = 1;                                      /* COLORVERTEX */
    d->rs[142] = 1;                                      /* LOCALVIEWER */
    d->rs[145] = 1, d->rs[146] = 2;                      /* DIFFUSE from COLOR1, SPECULAR from COLOR2 */
    for (int s = 0; s < NSTAGES; s++) {
        uint32_t *t = d->tss[s];
        t[1] = s == 0 ? 4 : 1;                           /* COLOROP: modulate, then disable */
        t[2] = 2, t[3] = 1;                              /* COLORARG1 texture, COLORARG2 current */
        t[4] = s == 0 ? 2 : 1;                           /* ALPHAOP: select arg1, then disable */
        t[5] = 2, t[6] = 1;
        t[11] = (uint32_t)s;                             /* TEXCOORDINDEX */
        t[12] = t[13] = t[14] = 1;                       /* ADDRESS wrap */
        t[16] = t[17] = 1, t[18] = 1;                    /* MAG/MIN point, MIP none */
        t[21] = 1;                                       /* MAXANISOTROPY */
    }
    for (int i = 0; i < NXF; i++) identity(d->xf[i]);
    memset(&d->mat, 0, sizeof d->mat);
    memset(d->light, 0, sizeof d->light);
    memset(d->clip, 0, sizeof d->clip);
}
static void surf_addref(uint32_t o) { if (o) MEM32(o + 4)++; }
static void surf_release(uint32_t o) {
    if (!o) return;
    uint32_t rel = MEM32(MEM32(o) + 8);                  /* the vtable's Release */
    hle_call_guest(rel, 1, &o);
}
static void d3_CreateDevice(void) {                      /* (this, clsid, surface, &device) */
    int slot = -1;
    for (int i = 0; i < MAX_DEV; i++) if (!g_devs[i]) { slot = i; break; }
    if (slot < 0 || !A32(2)) RET(DDERR_INVALIDPARAMS, 4);
    dev7_t *d = (dev7_t *)calloc(1, sizeof *d);
    dev_reset(d);
    d->target = A32(2);
    surf_addref(A32(2));
    surf_t *t = hle_dd_surf(A32(2));
    if (t && !t->zbuf) d->rs[7] = 0;
    if (t) d->vp.w = (uint32_t)t->w, d->vp.h = (uint32_t)t->h;
    d->vp.maxz = 1;
    g_devs[slot] = d;
    uint32_t o = hle_com_new(g_vt_dev7, 12);
    MEM32(o + 8) = (uint32_t)slot;
    d->self = o;
    if (!hle_d3d_gpu) hle_dd_access_hook = d3d_raster_flush;
    char g[40];
    hle_guid_string((const uint8_t *)APTR(1), g);
    fprintf(stderr, "[d3d7] CreateDevice %s on %dx%dx%d%s\n", g, t ? t->w : 0, t ? t->h : 0, t ? t->bpp : 0,
            t && t->zbuf ? " with a z-buffer" : "");
    MEM32(A32(3)) = o;
    RET(D3D_OK, 4);
}

/* ---- vertex formats ---- */
typedef struct {
    uint32_t stride, nweights, off_normal, off_dif, off_spec, ntex, off_tex[8], dim_tex[8];
    int rhw, normal, dif, spec;
} fvf_t;
static int fvf_parse(uint32_t fvf, fvf_t *f) {
    memset(f, 0, sizeof *f);
    uint32_t off;
    switch (fvf & 0x00E) {
    case 0x002: off = 12; break;                         /* XYZ */
    case 0x004: off = 16, f->rhw = 1; break;             /* XYZRHW */
    case 0x006: off = 16, f->nweights = 1; break;        /* XYZB1..5: x y z and weights */
    case 0x008: off = 20, f->nweights = 2; break;
    case 0x00A: off = 24, f->nweights = 3; break;
    case 0x00C: off = 28, f->nweights = 4; break;
    case 0x00E: off = 32, f->nweights = 5; break;
    default: return 0;
    }
    if (fvf & 0x010) f->normal = 1, f->off_normal = off, off += 12;
    if (fvf & 0x020) off += 4;                           /* RESERVED1 */
    if (fvf & 0x040) f->dif = 1, f->off_dif = off, off += 4;
    if (fvf & 0x080) f->spec = 1, f->off_spec = off, off += 4;
    f->ntex = (fvf >> 8) & 0xF;
    if (f->ntex > 8) f->ntex = 8;
    for (uint32_t i = 0; i < f->ntex; i++) {
        static const uint32_t dims[4] = { 2, 3, 4, 1 };
        f->dim_tex[i] = dims[(fvf >> (16 + 2 * i)) & 3];
        f->off_tex[i] = off, off += 4 * f->dim_tex[i];
    }
    f->stride = off;
    return 1;
}

/* ---- state, recorded into a state block while one is ---- */
static void sb_add(sblock_t *b, uint8_t kind, uint32_t idx, uint32_t val, const void *data, size_t n) {
    for (int i = 0; i < b->n; i++)                       /* a state set twice: the last value */
        if (b->e[i].kind == kind && b->e[i].idx == idx) {
            b->e[i].val = val;
            if (data) memcpy(b->e[i].data, data, n);
            return;
        }
    if (b->n == b->cap) b->cap = b->cap ? b->cap * 2 : 64, b->e = (sbent_t *)realloc(b->e, sizeof *b->e * (size_t)b->cap);
    sbent_t *e = &b->e[b->n++];
    memset(e, 0, sizeof *e);
    e->kind = kind, e->idx = idx, e->val = val;
    if (data) memcpy(e->data, data, n);
}
static void set_rs(dev7_t *d, uint32_t s, uint32_t v) { if (s < NRS) d->rs[s] = v; }
static void set_tss(dev7_t *d, uint32_t st, uint32_t ty, uint32_t v) {
    if (st >= NSTAGES || ty >= NTSS) return;
    d->tss[st][ty] = v;
    if (ty == 12) d->tss[st][13] = d->tss[st][14] = v;   /* ADDRESS: both */
}
static void set_tex(dev7_t *d, uint32_t st, uint32_t o) {
    if (st >= NSTAGES || d->tex[st] == o) return;
    surf_addref(o);
    uint32_t old = d->tex[st];
    d->tex[st] = o;
    surf_release(old);
}
static void set_light(dev7_t *d, uint32_t i, uint32_t p) {
    if (i >= NLIGHTS) return;
    light7_t *l = &d->light[i];
    l->type = MEM32(p);
    for (int k = 0; k < 4; k++) l->dif[k] = fl(MEM32(p + 4 + 4 * k)), l->spec[k] = fl(MEM32(p + 20 + 4 * k)), l->amb[k] = fl(MEM32(p + 36 + 4 * k));
    for (int k = 0; k < 3; k++) l->pos[k] = fl(MEM32(p + 52 + 4 * k)), l->dir[k] = fl(MEM32(p + 64 + 4 * k));
    l->range = fl(MEM32(p + 76)), l->falloff = fl(MEM32(p + 80));
    l->att0 = fl(MEM32(p + 84)), l->att1 = fl(MEM32(p + 88)), l->att2 = fl(MEM32(p + 92));
    l->theta = fl(MEM32(p + 96)), l->phi = fl(MEM32(p + 100));
    l->set = 1;
}
static void get_light(const light7_t *l, uint32_t p) {
    MEM32(p) = l->type;
    memcpy(hle_ptr(p + 4), l->dif, 16), memcpy(hle_ptr(p + 20), l->spec, 16), memcpy(hle_ptr(p + 36), l->amb, 16);
    memcpy(hle_ptr(p + 52), l->pos, 12), memcpy(hle_ptr(p + 64), l->dir, 12);
    float f[7] = { l->range, l->falloff, l->att0, l->att1, l->att2, l->theta, l->phi };
    memcpy(hle_ptr(p + 76), f, 28);
}

/* ---- the device's methods ---- */
static void dv_QueryInterface(void) {
    uint32_t d1 = MEM32(A32(1));
    if (d1 == 0 || d1 == 0xF5049E79u) { MEM32(A32(2)) = A32(0); MEM32(A32(0) + 4)++; RET(D3D_OK, 3); }
    MEM32(A32(2)) = 0;
    RET(E_NOINTERFACE, 3);
}
static void dv_Release(void) {
    uint32_t self = A32(0), n = --MEM32(self + 4);
    if (!n) {
        dev7_t *d = DEV(self);
        if (hle_d3d_gpu) hle_d3d_gpu->sync(); else d3d_raster_flush();
        for (int s = 0; s < NSTAGES; s++) set_tex(d, (uint32_t)s, 0);
        surf_release(d->target);
        g_devs[MEM32(self + 8)] = NULL;
        free(d);
        hle_com_free(self);
    }
    RET(n, 1);
}
static void dv_GetCaps(void) { if (A32(1)) put_devdesc7(A32(1), IID_TNL); RET(D3D_OK, 2); }
static void dv_EnumTextureFormats(void) {                /* (this, callback(DDPIXELFORMAT, ctx), ctx) */
    static const uint32_t f[][6] = {
        { 0x41, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000u },              /* ARGB 8888 */
        { 0x40, 32, 0xFF0000, 0xFF00, 0xFF, 0 },                         /* XRGB 8888 */
        { 0x40, 16, 0xF800, 0x07E0, 0x001F, 0 },                         /* RGB 565 */
        { 0x40, 16, 0x7C00, 0x03E0, 0x001F, 0 },                         /* XRGB 1555 */
        { 0x41, 16, 0x7C00, 0x03E0, 0x001F, 0x8000 },                   /* ARGB 1555 */
        { 0x41, 16, 0x0F00, 0x00F0, 0x000F, 0xF000 },                   /* ARGB 4444 */
    };
    uint32_t mark = hle_scratch_mark(), pf = hle_scratch(32);
    for (size_t i = 0; i < sizeof f / sizeof *f; i++) {
        put_pixfmt(pf, f[i][0], (int)f[i][1], f[i][2], f[i][3], f[i][4], f[i][5]);
        uint32_t a[2] = { pf, A32(2) };
        if (!hle_call_guest(A32(1), 2, a)) break;        /* D3DENUMRET_CANCEL */
    }
    hle_scratch_release(mark);
    RET(D3D_OK, 3);
}
static void dv_BeginScene(void) { DEV(A32(0))->scene = 1; RET(D3D_OK, 1); }
static void dv_EndScene(void) {
    dev7_t *d = DEV(A32(0));
    d->scene = 0;
    surf_t *t = hle_dd_surf(d->target);
    if (hle_d3d_gpu) hle_d3d_gpu->end_scene(t); else { d3d_raster_flush(); if (t) hle_dd_mark(t); }
    static int fps = -1;
    static uint32_t t0, frames, tris0, draws0;
    if (fps < 0) fps = getenv("HLE_D3DFPS") != NULL;
    if (fps) {                                           /* HLE_D3DFPS: scenes a second, every five */
        uint32_t now = hle_ticks_ms();
        frames++;
        if (!t0) t0 = now, tris0 = d->tris, draws0 = d->draws;
        else if (now - t0 >= 5000) {
            fprintf(stderr, "[d3d7] %.1f scenes/s, %u draws and %u triangles a scene\n", frames * 1000.0 / (now - t0),
                    frames ? (d->draws - draws0) / frames : 0, frames ? (d->tris - tris0) / frames : 0);
            t0 = now, frames = 0, tris0 = d->tris, draws0 = d->draws;
        }
    }
    RET(D3D_OK, 1);
}
static void dv_GetDirect3D(void) { MEM32(A32(1)) = g_d3d7; MEM32(g_d3d7 + 4)++; RET(D3D_OK, 2); }
static void dv_SetRenderTarget(void) {                   /* (this, surface, flags) */
    dev7_t *d = DEV(A32(0));
    if (!A32(1)) RET(DDERR_INVALIDPARAMS, 3);
    if (hle_d3d_gpu) hle_d3d_gpu->sync(); else d3d_raster_flush();
    surf_addref(A32(1));
    surf_release(d->target);
    d->target = A32(1);
    surf_t *t = hle_dd_surf(A32(1));
    if (t) d->vp.x = d->vp.y = 0, d->vp.w = (uint32_t)t->w, d->vp.h = (uint32_t)t->h;   /* the viewport becomes the whole target */
    T("SetRenderTarget 0x%08X (%dx%d)\n", A32(1), t ? t->w : 0, t ? t->h : 0);
    RET(D3D_OK, 3);
}
static void dv_GetRenderTarget(void) { uint32_t t = DEV(A32(0))->target; MEM32(A32(1)) = t; surf_addref(t); RET(D3D_OK, 2); }
static void dv_Clear(void) {                             /* (this, count, rects, flags, color, z, stencil) */
    dev7_t *d = DEV(A32(0));
    uint32_t n = A32(1), rects = A32(2), flags = A32(3), argb = A32(4);
    float z = fl(A32(5));
    surf_t *t = hle_dd_surf(d->target);
    T2("Clear %u rects flags %X color %08X z %.3f\n", n, flags, argb, z);
    if (!t || !(flags & 3)) RET(D3D_OK, 7);
    if (!hle_d3d_gpu) d3d_raster_flush();
    int vl = (int)d->vp.x, vt = (int)d->vp.y, vr = vl + (int)d->vp.w, vb = vt + (int)d->vp.h;
    for (uint32_t i = 0; i < (n && rects ? n : 1); i++) {
        int l = vl, tp = vt, r = vr, b = vb;
        if (n && rects) {
            l = (int)MEM32(rects + 16 * i), tp = (int)MEM32(rects + 16 * i + 4);
            r = (int)MEM32(rects + 16 * i + 8), b = (int)MEM32(rects + 16 * i + 12);
            if (l < vl) l = vl;                          /* clipped to the viewport */
            if (tp < vt) tp = vt;
            if (r > vr) r = vr;
            if (b > vb) b = vb;
        }
        if (l < 0) l = 0;
        if (tp < 0) tp = 0;
        if (r > t->w) r = t->w;
        if (b > t->h) b = t->h;
        if (l >= r || tp >= b) continue;
        if (hle_d3d_gpu) { hle_d3d_gpu->clear(t, l, tp, r, b, flags & 3, argb, z); continue; }
        if (flags & 1) {
            uint32_t c = d3d_pack(t, (float)((argb >> 16) & 0xFF) / 255.f, (float)((argb >> 8) & 0xFF) / 255.f,
                                  (float)(argb & 0xFF) / 255.f, (float)(argb >> 24) / 255.f);
            for (int y = tp; y < b; y++) {
                uint8_t *p = t->px + (size_t)y * (size_t)t->pitch;
                for (int x = l; x < r; x++)
                    if (t->bpp == 16) ((uint16_t *)p)[x] = (uint16_t)c; else if (t->bpp == 32) ((uint32_t *)p)[x] = c;
            }
        }
        if ((flags & 2) && t->zbuf && t->zbuf->bpp == 16) {
            surf_t *zb = t->zbuf;
            uint16_t zv = (uint16_t)((z < 0 ? 0 : z > 1 ? 1 : z) * 65535.f);
            for (int y = tp; y < b && y < zb->h; y++)
                for (int x = l; x < r && x < zb->w; x++) ((uint16_t *)(zb->px + (size_t)y * (size_t)zb->pitch))[x] = zv;
        }
    }
    if (!hle_d3d_gpu) hle_dd_mark(t);
    RET(D3D_OK, 7);
}
static float *xform(dev7_t *d, uint32_t type) {
    if (type == 0x100) type = 1;                         /* D3DTS_WORLDMATRIX(0) as DirectX 8 spells it: not in 7, but harmless */
    return type >= 1 && type < NXF ? d->xf[type] : NULL;
}
static void dv_SetTransform(void) {
    dev7_t *d = DEV(A32(0));
    float *m = xform(d, A32(1));
    if (m && A32(2)) {
        memcpy(m, APTR(2), 64);
        if (d->recording) sb_add(d->recording, SB_XF, A32(1), 0, m, 64);
    }
    RET(D3D_OK, 3);
}
static void dv_GetTransform(void) {
    float *m = xform(DEV(A32(0)), A32(1));
    if (m && A32(2)) memcpy(APTR(2), m, 64);
    RET(D3D_OK, 3);
}
static void dv_MultiplyTransform(void) {
    dev7_t *d = DEV(A32(0));
    float *m = xform(d, A32(1));
    if (m && A32(2)) {
        mul((const float *)APTR(2), m, m);
        if (d->recording) sb_add(d->recording, SB_XF, A32(1), 0, m, 64);
    }
    RET(D3D_OK, 3);
}
static void put_vp(dev7_t *d, uint32_t p) {
    d->vp.x = MEM32(p), d->vp.y = MEM32(p + 4), d->vp.w = MEM32(p + 8), d->vp.h = MEM32(p + 12);
    d->vp.minz = fl(MEM32(p + 16)), d->vp.maxz = fl(MEM32(p + 20));
}
static void dv_SetViewport(void) {                       /* D3DVIEWPORT7: x, y, w, h, minz, maxz */
    dev7_t *d = DEV(A32(0));
    uint32_t p = A32(1);
    if (!p) RET(DDERR_INVALIDPARAMS, 2);
    put_vp(d, p);
    if (d->recording) sb_add(d->recording, SB_VP, 0, 0, hle_ptr(p), 24);
    T("SetViewport %u,%u %ux%u z %.2f..%.2f\n", d->vp.x, d->vp.y, d->vp.w, d->vp.h, d->vp.minz, d->vp.maxz);
    RET(D3D_OK, 2);
}
static void dv_GetViewport(void) {
    dev7_t *d = DEV(A32(0));
    uint32_t p = A32(1);
    if (p) MEM32(p) = d->vp.x, MEM32(p + 4) = d->vp.y, MEM32(p + 8) = d->vp.w, MEM32(p + 12) = d->vp.h,
           memcpy(hle_ptr(p + 16), &d->vp.minz, 4), memcpy(hle_ptr(p + 20), &d->vp.maxz, 4);
    RET(D3D_OK, 2);
}
static void dv_SetMaterial(void) {                       /* D3DMATERIAL7: diffuse, ambient, specular, emissive, power */
    dev7_t *d = DEV(A32(0));
    if (!A32(1)) RET(DDERR_INVALIDPARAMS, 2);
    memcpy(&d->mat, APTR(1), 68);
    if (d->recording) sb_add(d->recording, SB_MAT, 0, 0, &d->mat, 68);
    RET(D3D_OK, 2);
}
static void dv_GetMaterial(void) { if (A32(1)) memcpy(APTR(1), &DEV(A32(0))->mat, 68); RET(D3D_OK, 2); }
static void dv_SetLight(void) {                          /* (this, index, D3DLIGHT7) */
    dev7_t *d = DEV(A32(0));
    if (A32(1) >= NLIGHTS || !A32(2)) RET(DDERR_INVALIDPARAMS, 3);
    set_light(d, A32(1), A32(2));
    if (d->recording) sb_add(d->recording, SB_LIGHT, A32(1), 0, hle_ptr(A32(2)), 104);
    RET(D3D_OK, 3);
}
static void dv_GetLight(void) {
    dev7_t *d = DEV(A32(0));
    if (A32(1) >= NLIGHTS || !d->light[A32(1)].set || !A32(2)) RET(DDERR_INVALIDPARAMS, 3);
    get_light(&d->light[A32(1)], A32(2));
    RET(D3D_OK, 3);
}
static void dv_LightEnable(void) {                       /* (this, index, enable): a light never set is a default one */
    dev7_t *d = DEV(A32(0));
    uint32_t i = A32(1);
    if (i >= NLIGHTS) RET(DDERR_INVALIDPARAMS, 3);
    light7_t *l = &d->light[i];
    if (!l->set) {                                       /* white, directional, straight ahead */
        memset(l, 0, sizeof *l);
        l->type = 3, l->dif[0] = l->dif[1] = l->dif[2] = 1, l->dir[2] = 1, l->set = 1;
    }
    l->enabled = A32(2) != 0;
    if (d->recording) sb_add(d->recording, SB_LIGHTEN, i, A32(2) != 0, NULL, 0);
    RET(D3D_OK, 3);
}
static void dv_GetLightEnable(void) {
    dev7_t *d = DEV(A32(0));
    if (A32(1) >= NLIGHTS || !A32(2)) RET(DDERR_INVALIDPARAMS, 3);
    MEM32(A32(2)) = d->light[A32(1)].enabled ? 1u : 0u;
    RET(D3D_OK, 3);
}
static void dv_SetRenderState(void) {
    dev7_t *d = DEV(A32(0));
    set_rs(d, A32(1), A32(2));
    if (d->recording) sb_add(d->recording, SB_RS, A32(1), A32(2), NULL, 0);
    RET(D3D_OK, 3);
}
static void dv_GetRenderState(void) { uint32_t s = A32(1); if (A32(2)) MEM32(A32(2)) = s < NRS ? DEV(A32(0))->rs[s] : 0; RET(D3D_OK, 3); }
static void dv_GetTexture(void) {
    uint32_t t = A32(1) < NSTAGES ? DEV(A32(0))->tex[A32(1)] : 0;
    if (A32(2)) MEM32(A32(2)) = t;
    surf_addref(t);
    RET(D3D_OK, 3);
}
static void dv_SetTexture(void) {
    dev7_t *d = DEV(A32(0));
    if (A32(1) >= NSTAGES) RET(DDERR_INVALIDPARAMS, 3);
    set_tex(d, A32(1), A32(2));
    if (d->recording) sb_add(d->recording, SB_TEX, A32(1), A32(2), NULL, 0);
    RET(D3D_OK, 3);
}
static void dv_GetTextureStageState(void) {
    uint32_t st = A32(1), ty = A32(2);
    if (A32(3)) MEM32(A32(3)) = st < NSTAGES && ty < NTSS ? DEV(A32(0))->tss[st][ty] : 0;
    RET(D3D_OK, 4);
}
static void dv_SetTextureStageState(void) {
    dev7_t *d = DEV(A32(0));
    set_tss(d, A32(1), A32(2), A32(3));
    if (d->recording) sb_add(d->recording, SB_TSS, A32(1) << 8 | (A32(2) & 0xFF), A32(3), NULL, 0);
    RET(D3D_OK, 4);
}
static void dv_ValidateDevice(void) {                    /* one pass, unless a third stage is in use */
    dev7_t *d = DEV(A32(0));
    if (A32(1)) MEM32(A32(1)) = 1;
    for (int s = 2; s < NSTAGES; s++)
        if (d->tss[s][1] != 1 && d->tss[s - 1][1] != 1 && d->tss[0][1] != 1) RET(0x8876081Du, 2);   /* D3DERR_TOOMANYOPERATIONS */
    RET(D3D_OK, 2);
}
static void dv_SetClipPlane(void) {
    dev7_t *d = DEV(A32(0));
    if (A32(1) < 6 && A32(2)) {
        memcpy(d->clip[A32(1)], APTR(2), 16);
        if (d->recording) sb_add(d->recording, SB_CLIP, A32(1), 0, d->clip[A32(1)], 16);
    }
    RET(D3D_OK, 3);
}
static void dv_GetClipPlane(void) { if (A32(1) < 6 && A32(2)) memcpy(APTR(2), DEV(A32(0))->clip[A32(1)], 16); RET(D3D_OK, 3); }
static void dv_GetInfo(void) { RET(S_FALSE, 4); }
static void dv_SetClipStatus(void) { RET(D3D_OK, 2); }
static void dv_GetClipStatus(void) {                     /* D3DCLIPSTATUS: flags, status, extents */
    if (A32(1)) memset(APTR(1), 0, 24);
    RET(D3D_OK, 2);
}
static void dv_PreLoad(void) { RET(D3D_OK, 2); }

/* ---- state blocks ----
 * A handle is an index into this table, plus one. A recorded block holds the
 * states set while it was recorded; a created one, every state of its kind
 * (1 all, 2 pixel, 3 vertex) as they were. Capture refreshes a block's
 * states from the device; Apply sets them. */
#define MAX_SB 4096
static sblock_t *g_sb[MAX_SB];
static int is_pixel_rs(uint32_t s) {
    static const uint8_t px[] = { 2, 4, 7, 8, 9, 10, 14, 15, 16, 19, 20, 23, 24, 25, 26, 27, 33, 34, 35, 36, 37, 38, 40, 41,
                                  47, 52, 53, 54, 55, 56, 57, 58, 59, 60, 128, 129, 130, 131, 132, 133, 134, 135 };
    for (size_t i = 0; i < sizeof px; i++) if (px[i] == s) return 1;
    return 0;
}
static int is_vertex_rs(uint32_t s) {
    return s == 9 || s == 22 || s == 28 || s == 29 || s == 34 || s == 35 || s == 36 || s == 37 || s == 38 || s == 48
        || (s >= 136 && s <= 152 && s != 138);
}
static void sb_capture_entry(dev7_t *d, sbent_t *e) {
    switch (e->kind) {
    case SB_RS: e->val = d->rs[e->idx]; break;
    case SB_TSS: e->val = d->tss[e->idx >> 8][e->idx & 0xFF]; break;
    case SB_XF: memcpy(e->data, d->xf[e->idx], 64); break;
    case SB_TEX: e->val = d->tex[e->idx]; break;
    case SB_MAT: memcpy(e->data, &d->mat, 68); break;
    case SB_LIGHT: {
        uint32_t mark = hle_scratch_mark(), p = hle_scratch(104);
        get_light(&d->light[e->idx], p);
        memcpy(e->data, hle_ptr(p), 104);
        hle_scratch_release(mark);
        break;
    }
    case SB_LIGHTEN: e->val = d->light[e->idx].enabled; break;
    case SB_VP: {
        uint32_t v[6] = { d->vp.x, d->vp.y, d->vp.w, d->vp.h };
        memcpy(&v[4], &d->vp.minz, 4), memcpy(&v[5], &d->vp.maxz, 4);
        memcpy(e->data, v, 24);
        break;
    }
    case SB_CLIP: memcpy(e->data, d->clip[e->idx], 16); break;
    }
}
static void sb_apply(dev7_t *d, const sblock_t *b) {
    for (int i = 0; i < b->n; i++) {
        const sbent_t *e = &b->e[i];
        switch (e->kind) {
        case SB_RS: set_rs(d, e->idx, e->val); break;
        case SB_TSS: set_tss(d, e->idx >> 8, e->idx & 0xFF, e->val); break;
        case SB_XF: memcpy(d->xf[e->idx], e->data, 64); break;
        case SB_TEX: set_tex(d, e->idx, e->val); break;
        case SB_MAT: memcpy(&d->mat, e->data, 68); break;
        case SB_LIGHT: {
            uint32_t mark = hle_scratch_mark(), p = hle_scratch(104);
            memcpy(hle_ptr(p), e->data, 104);
            set_light(d, e->idx, p);
            hle_scratch_release(mark);
            break;
        }
        case SB_LIGHTEN: if (e->idx < NLIGHTS) d->light[e->idx].enabled = (int)e->val; break;
        case SB_VP: {
            uint32_t mark = hle_scratch_mark(), p = hle_scratch(24);
            memcpy(hle_ptr(p), e->data, 24);
            put_vp(d, p);
            hle_scratch_release(mark);
            break;
        }
        case SB_CLIP: memcpy(d->clip[e->idx], e->data, 16); break;
        }
    }
}
static int sb_new(sblock_t *b) {
    for (int i = 0; i < MAX_SB; i++) if (!g_sb[i]) { g_sb[i] = b; return i + 1; }
    free(b->e), free(b);
    return 0;
}
static sblock_t *sb_get(uint32_t h) { return h >= 1 && h <= MAX_SB ? g_sb[h - 1] : NULL; }
static void dv_BeginStateBlock(void) {
    dev7_t *d = DEV(A32(0));
    if (!d->recording) d->recording = (sblock_t *)calloc(1, sizeof *d->recording);
    RET(D3D_OK, 1);
}
static void dv_EndStateBlock(void) {
    dev7_t *d = DEV(A32(0));
    if (!d->recording || !A32(1)) RET(0x88760833u, 2);   /* D3DERR_NOTINBEGINSTATEBLOCK */
    MEM32(A32(1)) = (uint32_t)sb_new(d->recording);
    d->recording = NULL;
    RET(D3D_OK, 2);
}
static void dv_ApplyStateBlock(void) {
    sblock_t *b = sb_get(A32(1));
    if (!b) RET(D3DERR_INVALIDSTATEBLOCK, 2);
    sb_apply(DEV(A32(0)), b);
    RET(D3D_OK, 2);
}
static void dv_CaptureStateBlock(void) {
    sblock_t *b = sb_get(A32(1));
    if (!b) RET(D3DERR_INVALIDSTATEBLOCK, 2);
    for (int i = 0; i < b->n; i++) sb_capture_entry(DEV(A32(0)), &b->e[i]);
    RET(D3D_OK, 2);
}
static void dv_DeleteStateBlock(void) {
    sblock_t *b = sb_get(A32(1));
    if (!b) RET(D3DERR_INVALIDSTATEBLOCK, 2);
    g_sb[A32(1) - 1] = NULL;
    free(b->e), free(b);
    RET(D3D_OK, 2);
}
static void dv_CreateStateBlock(void) {                  /* (this, type, &handle) */
    dev7_t *d = DEV(A32(0));
    uint32_t type = A32(1);
    int pixel = type == 1 || type == 2, vertex = type == 1 || type == 3;
    sblock_t *b = (sblock_t *)calloc(1, sizeof *b);
    for (uint32_t s = 1; s < NRS; s++)
        if ((pixel && is_pixel_rs(s)) || (vertex && is_vertex_rs(s))) sb_add(b, SB_RS, s, 0, NULL, 0);
    for (uint32_t st = 0; st < NSTAGES; st++)
        for (uint32_t ty = 1; ty <= 24; ty++) {
            int v = ty == 11 || ty == 24;                /* TEXCOORDINDEX, TEXTURETRANSFORMFLAGS: vertex states */
            if ((v && vertex) || (!v && pixel)) sb_add(b, SB_TSS, st << 8 | ty, 0, NULL, 0);
        }
    if (type == 1) {
        for (uint32_t st = 0; st < NSTAGES; st++) sb_add(b, SB_TEX, st, 0, NULL, 0);
        for (uint32_t x = 1; x < NXF; x++) if (x <= 6 || x >= 16) sb_add(b, SB_XF, x, 0, NULL, 0);
        sb_add(b, SB_VP, 0, 0, NULL, 0);
        sb_add(b, SB_MAT, 0, 0, NULL, 0);
        for (uint32_t c = 0; c < 6; c++) sb_add(b, SB_CLIP, c, 0, NULL, 0);
    }
    if (vertex)
        for (uint32_t l = 0; l < NLIGHTS; l++)
            if (d->light[l].set) sb_add(b, SB_LIGHT, l, 0, NULL, 0), sb_add(b, SB_LIGHTEN, l, 0, NULL, 0);
    for (int i = 0; i < b->n; i++) sb_capture_entry(d, &b->e[i]);
    uint32_t h = (uint32_t)sb_new(b);
    if (A32(2)) MEM32(A32(2)) = h;
    RET(h ? D3D_OK : 0x8007000Eu, 3);
}

/* ---- Load: one texture's pixels into another (mipmaps level by level) ---- */
static void dv_Load(void) {                              /* (this, dst, &point, src, &rect, flags) */
    surf_t *dst = hle_dd_surf(A32(1)), *src = hle_dd_surf(A32(3));
    if (!dst || !src) RET(DDERR_INVALIDPARAMS, 6);
    if (hle_d3d_gpu) hle_d3d_gpu->sync(); else d3d_raster_flush();
    int px = A32(2) ? (int)MEM32(A32(2)) : 0, py = A32(2) ? (int)MEM32(A32(2) + 4) : 0;
    int sl = 0, st = 0, sr = src->w, sb = src->h;
    if (A32(4)) sl = (int)MEM32(A32(4)), st = (int)MEM32(A32(4) + 4), sr = (int)MEM32(A32(4) + 8), sb = (int)MEM32(A32(4) + 12);
    for (int lvl = 0; dst && src; lvl++, dst = dst->mip, src = src->mip) {
        int bpp = dst->bpp / 8;
        if (dst->bpp != src->bpp) break;
        int x0 = sl >> lvl, y0 = st >> lvl, x1 = sr >> lvl, y1 = sb >> lvl, dx = px >> lvl, dy = py >> lvl;
        if (x1 <= x0) x1 = x0 + 1;
        if (y1 <= y0) y1 = y0 + 1;
        for (int y = y0; y < y1 && y < src->h && dy + (y - y0) < dst->h; y++) {
            int n = x1 - x0;
            if (x0 + n > src->w) n = src->w - x0;
            if (dx + n > dst->w) n = dst->w - dx;
            if (n <= 0) break;
            memcpy(dst->px + (size_t)(dy + y - y0) * (size_t)dst->pitch + (size_t)dx * (size_t)bpp,
                   src->px + (size_t)y * (size_t)src->pitch + (size_t)x0 * (size_t)bpp, (size_t)n * (size_t)bpp);
        }
        dst->ck_src = src->ck_src, dst->ck_lo = src->ck_lo, dst->ck_hi = src->ck_hi;
        if (src->palette && !dst->palette) dst->palette = src->palette, MEM32(src->palette + 4)++;
        hle_dd_mark(dst);
    }
    RET(D3D_OK, 6);
}

/* ---- the vertex pipeline ----
 * Everything one draw needs, worked out once: the matrices, the mapping onto
 * the target, the lights in eye space, fog, and where each stage's texture
 * coordinates come from. */
typedef struct {
    float type, dif[4], spec[4], amb[4], pos[3], dir[3], range, falloff, att0, att1, att2, cos_theta, cos_phi;
} elight_t;
typedef struct {
    dev7_t *d;
    surf_t *t;
    float wv[16], mvp[16], wvb[4][16], mvpb[4][16];      /* world-view and the whole, for each blend matrix */
    int nblend;                                          /* matrices blended: 0 none */
    float ax, bx, ay, by, az, bz;                        /* clip space onto the target: x' = ax x + bx w ... */
    int lighting, nlights, specular, localviewer, normalize;
    elight_t lights[8];
    float amb[3];                                        /* the global ambient */
    int src_dif, src_spec, src_amb, src_emi;             /* material sources: 0 material, 1 diffuse, 2 specular */
    int fog, fogtable, fogvertex, rangefog;
    float fogstart, fogend, fogdensity;
    int tci[2], tgen[2], tflags[2];                      /* per stage: coordinate set, generation, transform */
    float tm[2][16];
} pipe_t;
static void color4(uint32_t c, float *o) {
    o[0] = (float)((c >> 16) & 0xFF) / 255.f, o[1] = (float)((c >> 8) & 0xFF) / 255.f;
    o[2] = (float)(c & 0xFF) / 255.f, o[3] = (float)(c >> 24) / 255.f;
}
static void norm3(float *v) {
    float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-12f) v[0] /= l, v[1] /= l, v[2] /= l;
}
static void xpoint(const float *m, const float *p, float *o) {   /* (x y z 1) * m */
    for (int j = 0; j < 4; j++) o[j] = p[0] * m[j] + p[1] * m[4 + j] + p[2] * m[8 + j] + m[12 + j];
}
static void xdir(const float *m, const float *v, float *o) {     /* (x y z 0) * m */
    for (int j = 0; j < 3; j++) o[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j];
}
static int pipe_init(pipe_t *p, dev7_t *d, const fvf_t *f) {
    memset(p, 0, sizeof *p);
    p->d = d;
    p->t = hle_dd_surf(d->target);
    if (!p->t || p->t->w <= 0 || p->t->h <= 0) return 0;
    float tw = (float)p->t->w, th = (float)p->t->h;
    if (f->rhw) {                                        /* screen space: only Direct3D's pixel centres to move */
        p->ax = 2.f / tw, p->bx = 1.f / tw - 1.f;
        p->ay = -2.f / th, p->by = 1.f - 1.f / th;
        p->az = 1.f, p->bz = 0.f;
    } else {
        float vx = (float)d->vp.x, vy = (float)d->vp.y, vw = (float)d->vp.w, vh = (float)d->vp.h;
        float minz = d->vp.minz, maxz = d->vp.maxz;
        if (vw <= 0 || vh <= 0) vx = vy = 0, vw = tw, vh = th;
        if (maxz <= minz) minz = 0, maxz = 1;
        p->ax = vw / tw, p->bx = (2.f * vx + 1.f + vw) / tw - 1.f;
        p->ay = vh / th, p->by = 1.f - (2.f * vy + 1.f + vh) / th;
        p->az = maxz - minz, p->bz = minz;
        mul(d->xf[1], d->xf[2], p->wv);
        mul(p->wv, d->xf[3], p->mvp);
        uint32_t vb = d->rs[151];                        /* VERTEXBLEND: 1-3 weights */
        if (f->nweights && vb >= 1 && vb <= 3) {
            p->nblend = (int)vb + 1;
            static const int mi[4] = { 1, 4, 5, 6 };
            for (int k = 0; k < p->nblend; k++) {
                mul(d->xf[mi[k]], d->xf[2], p->wvb[k]);
                mul(p->wvb[k], d->xf[3], p->mvpb[k]);
            }
        }
        p->lighting = d->rs[137] != 0;
        if (p->lighting) {
            color4(d->rs[139], p->amb);
            p->specular = d->rs[29] != 0, p->localviewer = d->rs[142] != 0, p->normalize = d->rs[143] != 0;
            int cv = d->rs[141] != 0;
            p->src_dif = cv ? (int)d->rs[145] : 0, p->src_spec = cv ? (int)d->rs[146] : 0;
            p->src_amb = cv ? (int)d->rs[147] : 0, p->src_emi = cv ? (int)d->rs[148] : 0;
            if (p->src_dif == 1 && !f->dif) p->src_dif = 0;
            if (p->src_dif == 2 && !f->spec) p->src_dif = 0;
            if (p->src_spec == 1 && !f->dif) p->src_spec = 0;
            if (p->src_spec == 2 && !f->spec) p->src_spec = 0;
            if (p->src_amb == 1 && !f->dif) p->src_amb = 0;
            if (p->src_amb == 2 && !f->spec) p->src_amb = 0;
            if (p->src_emi == 1 && !f->dif) p->src_emi = 0;
            if (p->src_emi == 2 && !f->spec) p->src_emi = 0;
            for (int i = 0; i < NLIGHTS && p->nlights < 8; i++) {
                const light7_t *l = &d->light[i];
                if (!l->enabled) continue;
                elight_t *e = &p->lights[p->nlights++];
                e->type = (float)l->type;
                memcpy(e->dif, l->dif, 16), memcpy(e->spec, l->spec, 16), memcpy(e->amb, l->amb, 16);
                float pp[4];
                xpoint(d->xf[2], l->pos, pp);
                memcpy(e->pos, pp, 12);
                xdir(d->xf[2], l->dir, e->dir);
                norm3(e->dir);
                e->range = l->range, e->falloff = l->falloff;
                e->att0 = l->att0, e->att1 = l->att1, e->att2 = l->att2;
                e->cos_theta = cosf(l->theta * 0.5f), e->cos_phi = cosf(l->phi * 0.5f);
            }
        }
    }
    p->fog = d->rs[28] != 0;
    if (p->fog) {
        p->fogtable = (int)d->rs[35], p->fogvertex = f->rhw ? 0 : (int)d->rs[140], p->rangefog = d->rs[48] != 0;
        p->fogstart = fl(d->rs[36]), p->fogend = fl(d->rs[37]), p->fogdensity = fl(d->rs[38]);
    }
    for (int s = 0; s < 2; s++) {
        uint32_t tci = d->tss[s][11];
        p->tci[s] = (int)(tci & 0xFFFF), p->tgen[s] = (int)(tci >> 16);
        if (f->rhw) p->tgen[s] = 0;
        p->tflags[s] = (int)d->tss[s][24];
        if (p->tflags[s] & 0xFF) memcpy(p->tm[s], d->xf[16 + s], 64);
    }
    return 1;
}
static float fog_factor(const pipe_t *p, int mode, float dist) {
    float f;
    switch (mode) {
    case 1: f = expf(-p->fogdensity * dist); break;                  /* EXP */
    case 2: { float x = p->fogdensity * dist; f = expf(-x * x); break; }   /* EXP2 */
    case 3: f = p->fogend != p->fogstart ? (p->fogend - dist) / (p->fogend - p->fogstart) : 1.f; break;   /* LINEAR */
    default: return 1.f;
    }
    return f < 0 ? 0 : f > 1 ? 1 : f;
}
static void lerp_add(float *acc, const float *a, const float *b, float k) {
    acc[0] += a[0] * b[0] * k, acc[1] += a[1] * b[1] * k, acc[2] += a[2] * b[2] * k;
}
/* One vertex through the pipeline. */
static void vertex7(const pipe_t *p, const fvf_t *f, const uint8_t *v, gvert_t *o) {
    const float *fp = (const float *)(const void *)v;
    float c[4], e[4] = { 0, 0, 0, 1 }, n[3] = { 0, 0, 0 };
    uint32_t dif = 0xFFFFFFFFu, spec = 0xFF000000u;
    if (f->dif) memcpy(&dif, v + f->off_dif, 4);
    if (f->spec) memcpy(&spec, v + f->off_spec, 4);
    if (f->rhw) {
        float rhw = fp[3], w = rhw > 0 && isfinite(rhw) ? 1.f / rhw : 1.f;
        c[0] = fp[0], c[1] = fp[1], c[2] = fp[2], c[3] = w;
        o->p[0] = (p->ax * c[0] + p->bx) * w, o->p[1] = (p->ay * c[1] + p->by) * w;
        o->p[2] = c[2] * w, o->p[3] = w;
        e[2] = w;                                        /* for table fog: the eye distance */
    } else {
        if (p->nblend) {                                 /* blended: the weights, the last one what is left */
            float wsum = 0, wt[4];
            for (int k = 0; k < p->nblend; k++) {
                wt[k] = k < p->nblend - 1 && (uint32_t)k < f->nweights ? fp[3 + k] : 1.f - wsum;
                wsum += wt[k];
            }
            memset(c, 0, sizeof c);
            for (int k = 0; k < p->nblend; k++) {
                float ck[4], ek[4];
                xpoint(p->mvpb[k], fp, ck), xpoint(p->wvb[k], fp, ek);
                for (int j = 0; j < 4; j++) c[j] += ck[j] * wt[k], e[j] = k ? e[j] + ek[j] * wt[k] : ek[j] * wt[k];
                if (f->normal) {
                    float nk[3];
                    xdir(p->wvb[k], (const float *)(const void *)(v + f->off_normal), nk);
                    for (int j = 0; j < 3; j++) n[j] += nk[j] * wt[k];
                }
            }
        } else {
            xpoint(p->mvp, fp, c);
            if (p->lighting || p->fog || p->tgen[0] || p->tgen[1]) xpoint(p->wv, fp, e);
            if (f->normal && (p->lighting || p->tgen[0] || p->tgen[1])) xdir(p->wv, (const float *)(const void *)(v + f->off_normal), n);
        }
        o->p[0] = p->ax * c[0] + p->bx * c[3];
        o->p[1] = p->ay * c[1] + p->by * c[3];
        o->p[2] = p->az * c[2] + p->bz * c[3];
        o->p[3] = c[3];
        if (f->normal) norm3(n);
    }
    /* colours */
    float vd[4], vs[4];
    color4(dif, vd), color4(spec, vs);
    if (p->lighting) {
        const mat7_t *m = &p->d->mat;
        const float *md = p->src_dif == 1 ? vd : p->src_dif == 2 ? vs : m->dif;
        const float *ms = p->src_spec == 1 ? vd : p->src_spec == 2 ? vs : m->spec;
        const float *ma = p->src_amb == 1 ? vd : p->src_amb == 2 ? vs : m->amb;
        const float *me = p->src_emi == 1 ? vd : p->src_emi == 2 ? vs : m->emi;
        float accd[3] = { 0, 0, 0 }, acca[3] = { p->amb[0], p->amb[1], p->amb[2] }, accs[3] = { 0, 0, 0 };
        for (int i = 0; i < p->nlights; i++) {
            const elight_t *l = &p->lights[i];
            float L[3], att = 1.f, spot = 1.f;
            if (l->type == 3.f) {
                L[0] = -l->dir[0], L[1] = -l->dir[1], L[2] = -l->dir[2];
            } else {
                L[0] = l->pos[0] - e[0], L[1] = l->pos[1] - e[1], L[2] = l->pos[2] - e[2];
                float dist = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
                if (l->range > 0 && dist > l->range) continue;
                if (dist > 1e-12f) L[0] /= dist, L[1] /= dist, L[2] /= dist;
                float a = l->att0 + l->att1 * dist + l->att2 * dist * dist;
                att = a > 1e-12f ? 1.f / a : 1.f;
                if (l->type == 2.f) {
                    float rho = -(L[0] * l->dir[0] + L[1] * l->dir[1] + L[2] * l->dir[2]);
                    if (rho <= l->cos_phi) spot = 0;
                    else if (rho < l->cos_theta && l->cos_theta > l->cos_phi) {
                        spot = (rho - l->cos_phi) / (l->cos_theta - l->cos_phi);
                        if (l->falloff != 1.f && l->falloff > 0) spot = powf(spot, l->falloff);
                    }
                }
            }
            float k = att * spot;
            if (k <= 0) continue;
            acca[0] += l->amb[0] * k, acca[1] += l->amb[1] * k, acca[2] += l->amb[2] * k;
            float nl = n[0] * L[0] + n[1] * L[1] + n[2] * L[2];
            if (nl > 0) {
                accd[0] += l->dif[0] * nl * k, accd[1] += l->dif[1] * nl * k, accd[2] += l->dif[2] * nl * k;
                if (p->specular && p->d->mat.power > 0) {
                    float V[3] = { 0, 0, -1 };
                    if (p->localviewer) V[0] = -e[0], V[1] = -e[1], V[2] = -e[2], norm3(V);
                    float H[3] = { L[0] + V[0], L[1] + V[1], L[2] + V[2] };
                    norm3(H);
                    float nh = n[0] * H[0] + n[1] * H[1] + n[2] * H[2];
                    if (nh > 0) {
                        float sp = powf(nh, p->d->mat.power) * k;
                        accs[0] += l->spec[0] * sp, accs[1] += l->spec[1] * sp, accs[2] += l->spec[2] * sp;
                    }
                }
            }
        }
        float od[3] = { me[0], me[1], me[2] };
        lerp_add(od, acca, ma, 1.f);
        lerp_add(od, accd, md, 1.f);
        for (int j = 0; j < 3; j++) o->dif[j] = od[j] < 0 ? 0 : od[j] > 1 ? 1 : od[j];
        o->dif[3] = md[3] < 0 ? 0 : md[3] > 1 ? 1 : md[3];
        for (int j = 0; j < 3; j++) { float s = accs[j] * ms[j]; o->spec[j] = s < 0 ? 0 : s > 1 ? 1 : s; }
    } else {
        memcpy(o->dif, vd, 16);
        o->spec[0] = vs[0], o->spec[1] = vs[1], o->spec[2] = vs[2];
    }
    /* fog: the vertex's own (the specular's alpha), or worked out here */
    o->spec[3] = vs[3];
    if (p->fog) {
        if (p->fogtable) o->spec[3] = fog_factor(p, p->fogtable, e[2] < 0 ? -e[2] : e[2]);
        else if (p->fogvertex) {
            float dist = p->rangefog ? sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]) : (e[2] < 0 ? -e[2] : e[2]);
            o->spec[3] = fog_factor(p, p->fogvertex, dist);
        }
    }
    /* texture coordinates, two stages */
    for (int s = 0; s < 2; s++) {
        float tc[4] = { 0, 0, 0, 0 };
        int dim = 2;
        switch (p->tgen[s]) {
        case 1: tc[0] = n[0], tc[1] = n[1], tc[2] = n[2], dim = 3; break;   /* CAMERASPACENORMAL */
        case 2: tc[0] = e[0], tc[1] = e[1], tc[2] = e[2], dim = 3; break;   /* CAMERASPACEPOSITION */
        case 3: {                                                            /* CAMERASPACEREFLECTIONVECTOR */
            float E[3] = { e[0], e[1], e[2] };
            norm3(E);
            float d2 = 2 * (E[0] * n[0] + E[1] * n[1] + E[2] * n[2]);
            tc[0] = E[0] - d2 * n[0], tc[1] = E[1] - d2 * n[1], tc[2] = E[2] - d2 * n[2], dim = 3;
            break;
        }
        default:
            if ((uint32_t)p->tci[s] < f->ntex) {
                const float *t = (const float *)(const void *)(v + f->off_tex[p->tci[s]]);
                dim = (int)f->dim_tex[p->tci[s]];
                for (int k = 0; k < dim; k++) tc[k] = t[k];
            }
        }
        int tf = p->tflags[s] & 0xFF;
        if (tf) {                                        /* the texture matrix; 2D coordinates take its third row as translation */
            float in[4] = { tc[0], tc[1], tc[2], tc[3] }, out[4];
            if (dim == 1) in[1] = 1, in[2] = 0, in[3] = 0;
            else if (dim == 2) in[2] = 1, in[3] = 0;
            else if (dim == 3) in[3] = 1;
            for (int j = 0; j < 4; j++) out[j] = in[0] * p->tm[s][j] + in[1] * p->tm[s][4 + j] + in[2] * p->tm[s][8 + j] + in[3] * p->tm[s][12 + j];
            if ((p->tflags[s] & 0x100) && tf >= 2 && out[tf - 1] != 0) out[0] /= out[tf - 1], out[1] /= out[tf - 1];
            tc[0] = out[0], tc[1] = out[1];
        }
        o->uv[s][0] = tc[0], o->uv[s][1] = tc[1];
    }
}

/* What a draw is drawn with. */
static void state7(dev7_t *d, rstate_t *st) {
    memset(st, 0, sizeof *st);
    surf_t *t = hle_dd_surf(d->target);
    st->v7 = 1;
    st->target = t;
    st->zbuf = t ? t->zbuf : NULL;
    int l = (int)d->vp.x, tp = (int)d->vp.y, r = l + (int)d->vp.w, b = tp + (int)d->vp.h;
    if (l < 0) l = 0;
    if (tp < 0) tp = 0;
    if (t && r > t->w) r = t->w;
    if (t && b > t->h) b = t->h;
    if (r <= l || b <= tp) l = tp = 0, r = t ? t->w : 0, b = t ? t->h : 0;
    st->clip_l = l, st->clip_t = tp, st->clip_r = r, st->clip_b = b;
    uint32_t *rs = d->rs;
    st->zenable = rs[7] != 0, st->zwrite = rs[14] != 0, st->zfunc = (int)rs[23];
    st->alphatest = rs[15] != 0, st->alphafunc = (int)rs[25], st->alpharef = (float)(rs[24] & 0xFF);
    st->blend = rs[27] != 0, st->srcblend = (int)rs[19], st->dstblend = (int)rs[20];
    st->colorkey = rs[41] != 0;
    st->fog = rs[28] != 0;
    st->fog_r = (float)((rs[34] >> 16) & 0xFF) / 255.f, st->fog_g = (float)((rs[34] >> 8) & 0xFF) / 255.f;
    st->fog_b = (float)(rs[34] & 0xFF) / 255.f;
    st->specular = rs[29] != 0;
    st->flat = rs[9] == 1;
    st->cull = (int)rs[22];
    st->zbias = (float)(rs[47] > 16 ? 16 : rs[47]);
    uint32_t tf = rs[60];
    st->tfactor[0] = (float)((tf >> 16) & 0xFF) / 255.f, st->tfactor[1] = (float)((tf >> 8) & 0xFF) / 255.f;
    st->tfactor[2] = (float)(tf & 0xFF) / 255.f, st->tfactor[3] = (float)(tf >> 24) / 255.f;
    for (int s = 0; s < 2; s++) {
        uint32_t *ts = d->tss[s];
        surf_t *x = d->tex[s] ? hle_dd_surf(d->tex[s]) : NULL;
        if (x && (x->w <= 0 || x->h <= 0 || !x->px)) x = NULL;
        st->filter[s][0] = (int)ts[16], st->filter[s][1] = (int)ts[17], st->filter[s][2] = (int)ts[18];
        st->address[s][0] = (int)ts[13], st->address[s][1] = (int)ts[14];
        st->anisotropy[s] = (int)ts[21], st->maxmip[s] = (int)ts[20], st->lodbias[s] = fl(ts[19]);
        if (s == 0) {
            st->tex = x;
            st->colorop = (int)ts[1], st->colorarg1 = (int)ts[2], st->colorarg2 = (int)ts[3];
            st->alphaop = (int)ts[4], st->alphaarg1 = (int)ts[5], st->alphaarg2 = (int)ts[6];
            st->bilinear = ts[16] >= 2 || ts[17] >= 2;
            st->wrap_u = ts[13] == 1, st->wrap_v = ts[14] == 1;
        } else {
            st->tex1 = x;
            st->colorop1 = st->colorop == 1 ? 1 : (int)ts[1];   /* a disabled stage ends the cascade */
            st->colorarg1_1 = (int)ts[2], st->colorarg2_1 = (int)ts[3];
            st->alphaop1 = st->colorop1 == 1 ? 1 : (int)ts[4], st->alphaarg1_1 = (int)ts[5], st->alphaarg2_1 = (int)ts[6];
        }
    }
}

/* The software fallback: screen space for d3d_raster.c, triangles in front only. */
static void to_rvert(const gvert_t *g, const surf_t *t, rvert_t *o) {
    float w = g->p[3], rhw = 1.f / w;
    o->x = (g->p[0] * rhw + 1.f) * 0.5f * (float)t->w - 0.5f;
    o->y = (1.f - g->p[1] * rhw) * 0.5f * (float)t->h - 0.5f;
    o->z = g->p[2] * rhw, o->rhw = rhw;
    o->r = g->dif[0], o->g = g->dif[1], o->b = g->dif[2], o->a = g->dif[3];
    o->sr = g->spec[0], o->sg = g->spec[1], o->sb = g->spec[2], o->fog = g->spec[3];
    o->u = g->uv[0][0], o->v = g->uv[0][1];
}

/* Scratch for a draw's vertices and indices (host memory: the GPU side copies them). */
static gvert_t *g_vbuf;
static uint32_t *g_ibuf;
static uint32_t g_vcap, g_icap;
static void reserve(uint32_t nv, uint32_t ni) {
    if (nv > g_vcap) g_vcap = nv + 1024, g_vbuf = (gvert_t *)realloc(g_vbuf, sizeof *g_vbuf * g_vcap);
    if (ni > g_icap) g_icap = ni + 4096, g_ibuf = (uint32_t *)realloc(g_ibuf, sizeof *g_ibuf * g_icap);
}
/* A triangle's winding on screen, from clip space: >0 clockwise. 0 when a
 * corner is behind the eye (the GPU clips those; nothing culled here). */
static float winding(const gvert_t *a, const gvert_t *b, const gvert_t *c) {
    if (a->p[3] <= 0 || b->p[3] <= 0 || c->p[3] <= 0) return 0;
    float ax = a->p[0] / a->p[3], ay = a->p[1] / a->p[3], bx = b->p[0] / b->p[3], by = b->p[1] / b->p[3];
    float cx = c->p[0] / c->p[3], cy = c->p[1] / c->p[3];
    return -((bx - ax) * (cy - ay) - (by - ay) * (cx - ax));   /* NDC y runs up: screen's runs down */
}
static int culled(int cull, const gvert_t *v, uint32_t i0, uint32_t i1, uint32_t i2) {
    if (cull != 2 && cull != 3) return 0;
    float w = winding(&v[i0], &v[i1], &v[i2]);
    return cull == 2 ? w > 0 : w < 0;                    /* CW culls clockwise, CCW counter-clockwise */
}

/* One draw: `nv` vertices from `src` (stride apart, first one `base`), as
 * primitive `type` through `idx` (16-bit, relative to base) or in order. */
static void draw7(dev7_t *d, uint32_t type, uint32_t fvf, const uint8_t *src, uint32_t stride, uint32_t nv,
                  const uint16_t *idx, uint32_t ni) {
    fvf_t f;
    if (!fvf_parse(fvf, &f) || !src || !nv || nv > (1u << 20) || ni > (1u << 22)) return;
    if (!stride) stride = f.stride;
    pipe_t p;
    if (!pipe_init(&p, d, &f)) return;
    rstate_t st;
    state7(d, &st);
    uint32_t n = idx ? ni : nv;
    uint32_t maxi = type == 4 ? n : type == 5 || type == 6 ? (n >= 2 ? (n - 2) * 3 : 0) : type == 2 ? n : type == 3 ? (n ? (n - 1) * 2 : 0) : n;
    reserve(nv, maxi + 3);
    for (uint32_t i = 0; i < nv; i++) vertex7(&p, &f, src + (size_t)stride * i, &g_vbuf[i]);
    uint32_t k = 0, cull = (uint32_t)st.cull;
#define IX(i) (idx ? (uint32_t)idx[i] : (i))
#define OK3(a, b, c) ((a) < nv && (b) < nv && (c) < nv)
    int kind = 0;
    switch (type) {
    case 4:                                              /* triangle list */
        for (uint32_t i = 0; i + 2 < n; i += 3) {
            uint32_t a = IX(i), b = IX(i + 1), c = IX(i + 2);
            if (OK3(a, b, c) && !culled((int)cull, g_vbuf, a, b, c)) g_ibuf[k++] = a, g_ibuf[k++] = b, g_ibuf[k++] = c;
        }
        break;
    case 5:                                              /* strip: every other one turned round */
        for (uint32_t i = 0; i + 2 < n; i++) {
            uint32_t a = IX(i), b = IX(i + 1), c = IX(i + 2);
            if (i & 1) { uint32_t t = a; a = b, b = t; }
            if (OK3(a, b, c) && a != b && b != c && a != c && !culled((int)cull, g_vbuf, a, b, c))
                g_ibuf[k++] = a, g_ibuf[k++] = b, g_ibuf[k++] = c;
        }
        break;
    case 6:                                              /* fan */
        for (uint32_t i = 1; i + 1 < n; i++) {
            uint32_t a = IX(0), b = IX(i), c = IX(i + 1);
            if (OK3(a, b, c) && !culled((int)cull, g_vbuf, a, b, c)) g_ibuf[k++] = a, g_ibuf[k++] = b, g_ibuf[k++] = c;
        }
        break;
    case 2:                                              /* line list */
        kind = 1;
        for (uint32_t i = 0; i + 1 < n; i += 2) if (IX(i) < nv && IX(i + 1) < nv) g_ibuf[k++] = IX(i), g_ibuf[k++] = IX(i + 1);
        break;
    case 3:                                              /* line strip */
        kind = 1;
        for (uint32_t i = 0; i + 1 < n; i++) if (IX(i) < nv && IX(i + 1) < nv) g_ibuf[k++] = IX(i), g_ibuf[k++] = IX(i + 1);
        break;
    case 1:                                              /* points */
        kind = 2;
        for (uint32_t i = 0; i < n; i++) if (IX(i) < nv) g_ibuf[k++] = IX(i);
        break;
    default:
        return;
    }
#undef IX
#undef OK3
    d->draws++;
    if (kind == 0) d->tris += k / 3;
    T2("draw type %u fvf %X: %u vertices, %u indices -> %u (tex %08X/%08X)\n", type, fvf, nv, n, k, d->tex[0], d->tex[1]);
    if (!k) return;
    if (hle_d3d_gpu && hle_d3d_gpu->draw) { hle_d3d_gpu->draw(&st, kind, g_vbuf, nv, g_ibuf, k); return; }
    /* no GPU: triangle by triangle, those wholly in front of the eye */
    if (!hle_d3d_gpu) d3d_raster_prepare(&st);
    surf_t *t = st.target;
    for (uint32_t i = 0; kind == 0 && i + 2 < k; i += 3) {
        const gvert_t *a = &g_vbuf[g_ibuf[i]], *b = &g_vbuf[g_ibuf[i + 1]], *c = &g_vbuf[g_ibuf[i + 2]];
        if (a->p[3] <= 1e-6f || b->p[3] <= 1e-6f || c->p[3] <= 1e-6f) continue;
        rvert_t ra, rb, rc;
        to_rvert(a, t, &ra), to_rvert(b, t, &rb), to_rvert(c, t, &rc);
        st.cull = 1;                                     /* done above */
        if (hle_d3d_gpu) hle_d3d_gpu->triangle(&st, &ra, &rb, &rc); else d3d_raster_submit_triangle(&st, &ra, &rb, &rc);
    }
    if (!hle_d3d_gpu) hle_dd_mark(t);
}

static void dv_DrawPrimitive(void) {                     /* (this, type, fvf, verts, count, flags) */
    draw7(DEV(A32(0)), A32(1), A32(2), (const uint8_t *)APTR(3), 0, A32(4), NULL, 0);
    RET(D3D_OK, 6);
}
static void dv_DrawIndexedPrimitive(void) {              /* (this, type, fvf, verts, nverts, idx, nidx, flags) */
    draw7(DEV(A32(0)), A32(1), A32(2), (const uint8_t *)APTR(3), 0, A32(4), (const uint16_t *)APTR(5), A32(6));
    RET(D3D_OK, 8);
}
static void dv_DrawPrimitiveVB(void) {                   /* (this, type, vb, start, count, flags) */
    vb7_t *v = VB(A32(2));
    if (A32(3) + A32(4) <= v->count)
        draw7(DEV(A32(0)), A32(1), v->fvf, (const uint8_t *)hle_ptr(v->data) + (size_t)v->stride * A32(3), v->stride, A32(4), NULL, 0);
    RET(D3D_OK, 6);
}
static void dv_DrawIndexedPrimitiveVB(void) {            /* (this, type, vb, start, nverts, idx, nidx, flags) */
    vb7_t *v = VB(A32(2));
    uint32_t start = A32(3), nv = A32(4);
    if (start + nv > v->count) nv = start < v->count ? v->count - start : 0;
    draw7(DEV(A32(0)), A32(1), v->fvf, (const uint8_t *)hle_ptr(v->data) + (size_t)v->stride * start, v->stride, nv,
          (const uint16_t *)APTR(5), A32(6));
    RET(D3D_OK, 8);
}
/* Strided: the vertices gathered into one interleaved array first.
 * D3DDRAWPRIMITIVESTRIDEDDATA: position, normal, diffuse, specular, eight
 * texture coordinate sets; each a pointer and a stride. */
static uint8_t *g_gather;
static size_t g_gather_cap;
static const uint8_t *gather(uint32_t fvf, uint32_t sd, uint32_t nv) {
    fvf_t f;
    if (!fvf_parse(fvf, &f) || !sd) return NULL;
    size_t need = (size_t)f.stride * nv;
    if (need > g_gather_cap) g_gather_cap = need + 65536, g_gather = (uint8_t *)realloc(g_gather, g_gather_cap);
    uint32_t pos_n = f.rhw ? 16 : 12 + 4 * f.nweights;
    for (uint32_t i = 0; i < nv; i++) {
        uint8_t *o = g_gather + (size_t)f.stride * i;
#define PART(slot, off, bytes) do { uint32_t ptr = MEM32(sd + 8 * (slot)), str = MEM32(sd + 8 * (slot) + 4); \
            if (ptr) memcpy(o + (off), hle_ptr(ptr + str * i), (bytes)); else memset(o + (off), 0, (bytes)); } while (0)
        PART(0, 0, pos_n);
        if (f.normal) PART(1, f.off_normal, 12);
        if (f.dif) PART(2, f.off_dif, 4);
        if (f.spec) PART(3, f.off_spec, 4);
        for (uint32_t t = 0; t < f.ntex; t++) PART(4 + t, f.off_tex[t], 4 * f.dim_tex[t]);
#undef PART
    }
    return g_gather;
}
static void dv_DrawPrimitiveStrided(void) {              /* (this, type, fvf, strided, count, flags) */
    const uint8_t *v = gather(A32(2), A32(3), A32(4));
    if (v) draw7(DEV(A32(0)), A32(1), A32(2), v, 0, A32(4), NULL, 0);
    RET(D3D_OK, 6);
}
static void dv_DrawIndexedPrimitiveStrided(void) {       /* (this, type, fvf, strided, nverts, idx, nidx, flags) */
    const uint8_t *v = gather(A32(2), A32(3), A32(4));
    if (v) draw7(DEV(A32(0)), A32(1), A32(2), v, 0, A32(4), (const uint16_t *)APTR(5), A32(6));
    RET(D3D_OK, 8);
}
/* ComputeSphereVisibility(centers, radii, count, flags, results): each
 * sphere against the view frustum; 0 when it is in view. */
static void dv_ComputeSphereVisibility(void) {
    dev7_t *d = DEV(A32(0));
    uint32_t cs = A32(1), rs = A32(2), n = A32(3), out = A32(5);
    float wv[16], m[16];
    mul(d->xf[1], d->xf[2], wv);
    mul(wv, d->xf[3], m);
    /* the frustum's planes from the matrix's columns (row vectors): left,
     * right, top, bottom, front, back, as D3DCLIP_ orders them */
    float pl[6][4];
    for (int k = 0; k < 4; k++) {
        float c0 = m[k * 4], c1 = m[k * 4 + 1], c2 = m[k * 4 + 2], c3 = m[k * 4 + 3];
        pl[0][k] = c3 + c0, pl[1][k] = c3 - c0, pl[2][k] = c3 - c1, pl[3][k] = c3 + c1, pl[4][k] = c2, pl[5][k] = c3 - c2;
    }
    for (int i = 0; i < 6; i++) {
        float l = sqrtf(pl[i][0] * pl[i][0] + pl[i][1] * pl[i][1] + pl[i][2] * pl[i][2]);
        if (l > 1e-12f) for (int k = 0; k < 4; k++) pl[i][k] /= l;
    }
    for (uint32_t i = 0; i < n; i++) {
        float c[3] = { fl(MEM32(cs + 12 * i)), fl(MEM32(cs + 12 * i + 4)), fl(MEM32(cs + 12 * i + 8)) }, r = fl(MEM32(rs + 4 * i));
        uint32_t res = 0;
        for (int k = 0; k < 6; k++) {
            float dist = pl[k][0] * c[0] + pl[k][1] * c[1] + pl[k][2] * c[2] + pl[k][3];
            if (dist < -r) res |= (0x1000u << k) | (1u << k);   /* wholly out on that side: CLIPINTERSECTION and CLIPUNION */
            else if (dist < r) res |= 1u << k;           /* across it: CLIPUNION */
        }
        MEM32(out + 4 * i) = res;
    }
    RET(D3D_OK, 6);
}

/* ---- vertex buffers ---- */
static void vb_QueryInterface(void) {
    uint32_t d1 = MEM32(A32(1));
    if (d1 == 0 || d1 == 0xF5049E7Du) { MEM32(A32(2)) = A32(0); MEM32(A32(0) + 4)++; RET(D3D_OK, 3); }
    MEM32(A32(2)) = 0;
    RET(E_NOINTERFACE, 3);
}
static void vb_Release(void) {
    uint32_t self = A32(0), n = --MEM32(self + 4);
    if (!n) { vb7_t *v = VB(self); hle_free(hle_ptr(v->data)); hle_free(v); hle_com_free(self); }
    RET(n, 1);
}
static void vb_Lock(void) {                              /* (this, flags, &ptr, &size) */
    vb7_t *v = VB(A32(0));
    if (A32(2)) MEM32(A32(2)) = v->data;
    if (A32(3)) MEM32(A32(3)) = v->size;
    v->locks++;
    RET(D3D_OK, 4);
}
static void vb_Unlock(void) { vb7_t *v = VB(A32(0)); if (v->locks) v->locks--; RET(D3D_OK, 1); }
static void vb_GetVertexBufferDesc(void) {
    vb7_t *v = VB(A32(0));
    uint32_t p = A32(1);
    if (p) MEM32(p + 4) = v->caps, MEM32(p + 8) = v->fvf, MEM32(p + 12) = v->count;
    RET(D3D_OK, 2);
}
static void vb_Optimize(void) { RET(D3D_OK, 3); }
/* ProcessVertices(op, dst index, count, src vb, src index, device, flags):
 * the source's vertices through the device's pipeline into this buffer,
 * which holds screen-space ones (XYZRHW). */
static void process_into(vb7_t *dv, uint32_t di, uint32_t n, uint32_t sfvf, const uint8_t *src, uint32_t sstride, dev7_t *d) {
    fvf_t sf, df;
    if (!fvf_parse(sfvf, &sf) || !fvf_parse(dv->fvf, &df) || di + n > dv->count) return;
    pipe_t p;
    if (!pipe_init(&p, d, &sf)) return;
    surf_t *t = p.t;
    for (uint32_t i = 0; i < n; i++) {
        gvert_t g;
        const uint8_t *v = src + (size_t)sstride * i;
        vertex7(&p, &sf, v, &g);
        uint8_t *o = (uint8_t *)hle_ptr(dv->data) + (size_t)dv->stride * (di + i);
        float w = g.p[3], rhw = w != 0 ? 1.f / w : 1.f;
        float sx = (g.p[0] * rhw + 1.f) * 0.5f * (float)t->w - 0.5f, sy = (1.f - g.p[1] * rhw) * 0.5f * (float)t->h - 0.5f;
        float xyzw[4] = { sx, sy, g.p[2] * rhw, rhw };
        memcpy(o, xyzw, df.rhw ? 16 : 12);
        uint32_t dif = (uint32_t)(g.dif[3] * 255.f + .5f) << 24 | (uint32_t)(g.dif[0] * 255.f + .5f) << 16 |
                       (uint32_t)(g.dif[1] * 255.f + .5f) << 8 | (uint32_t)(g.dif[2] * 255.f + .5f);
        uint32_t spec = (uint32_t)(g.spec[3] * 255.f + .5f) << 24 | (uint32_t)(g.spec[0] * 255.f + .5f) << 16 |
                        (uint32_t)(g.spec[1] * 255.f + .5f) << 8 | (uint32_t)(g.spec[2] * 255.f + .5f);
        if (df.dif) memcpy(o + df.off_dif, &dif, 4);
        if (df.spec) memcpy(o + df.off_spec, &spec, 4);
        for (uint32_t k = 0; k < df.ntex; k++) {
            if (k < 2) memcpy(o + df.off_tex[k], g.uv[k], 8);
            else if (k < sf.ntex) memcpy(o + df.off_tex[k], v + sf.off_tex[k], 4 * (df.dim_tex[k] < sf.dim_tex[k] ? df.dim_tex[k] : sf.dim_tex[k]));
        }
    }
}
static void vb_ProcessVertices(void) {
    vb7_t *dv = VB(A32(0)), *sv = A32(4) ? VB(A32(4)) : NULL;
    uint32_t di = A32(2), n = A32(3), si = A32(5);
    if (!sv || si + n > sv->count || !A32(6)) RET(DDERR_INVALIDPARAMS, 8);
    process_into(dv, di, n, sv->fvf, (const uint8_t *)hle_ptr(sv->data) + (size_t)sv->stride * si, sv->stride, DEV(A32(6)));
    RET(D3D_OK, 8);
}
static void vb_ProcessVerticesStrided(void) {            /* (this, op, dst index, count, strided, fvf, device, flags) */
    const uint8_t *v = gather(A32(5), A32(4), A32(3));
    fvf_t f;
    if (!v || !A32(6) || !fvf_parse(A32(5), &f)) RET(DDERR_INVALIDPARAMS, 8);
    process_into(VB(A32(0)), A32(2), A32(3), A32(5), v, f.stride, DEV(A32(6)));
    RET(D3D_OK, 8);
}
static void d3_CreateVertexBuffer(void) {                /* (this, &D3DVERTEXBUFFERDESC, &vb, flags) */
    uint32_t desc = A32(1);
    fvf_t f;
    if (!desc || !A32(2) || !fvf_parse(MEM32(desc + 8), &f)) RET(DDERR_INVALIDPARAMS, 4);
    vb7_t *v = (vb7_t *)hle_alloc(sizeof *v);
    v->caps = MEM32(desc + 4), v->fvf = MEM32(desc + 8), v->count = MEM32(desc + 12);
    v->stride = f.stride, v->size = f.stride * v->count;
    void *mem = hle_alloc(v->size + 64);
    if (!mem) { hle_free(v); RET(0x8007000Eu, 4); }
    v->data = hle_va(mem);
    uint32_t o = hle_com_new(g_vt_vb7, 12);
    MEM32(o + 8) = hle_va(v);
    v->self = o;
    T("CreateVertexBuffer fvf %X x %u (%u bytes) -> 0x%08X\n", v->fvf, v->count, v->size, o);
    MEM32(A32(2)) = o;
    RET(D3D_OK, 4);
}
static void d3_EnumZBufferFormats(void) {                /* (this, clsid, callback(DDPIXELFORMAT, ctx), ctx) */
    uint32_t mark = hle_scratch_mark(), pf = hle_scratch(32);
    static const uint32_t z[][3] = { { 16, 0xFFFF }, { 24, 0xFFFFFF }, { 32, 0xFFFFFFFFu } };
    for (int i = 0; i < 3; i++) {
        put_pixfmt(pf, 0x400, (int)(z[i][0] == 24 ? 32 : z[i][0]), 0, z[i][1], 0, 0);   /* DDPF_ZBUFFER: depth, stencil 0, z mask */
        uint32_t a[2] = { pf, A32(3) };
        if (!hle_call_guest(A32(2), 2, a)) break;
    }
    hle_scratch_release(mark);
    RET(D3D_OK, 4);
}
static void d3_EvictManagedTextures(void) { RET(D3D_OK, 1); }
static void ok_1(void) { RET(D3D_OK, 1); }

/* ---- the vtables ---- */
static void vtables(void) {
    if (g_vt_d3d7) return;
    static const win32hle_shim d3[] = {
        { "IDirect3D7::QueryInterface", d3_QueryInterface }, { "IDirect3D7::AddRef", hle_com_AddRef },
        { "IDirect3D7::Release", d3_Release }, { "IDirect3D7::EnumDevices", d3_EnumDevices },
        { "IDirect3D7::CreateDevice", d3_CreateDevice }, { "IDirect3D7::CreateVertexBuffer", d3_CreateVertexBuffer },
        { "IDirect3D7::EnumZBufferFormats", d3_EnumZBufferFormats },
        { "IDirect3D7::EvictManagedTextures", d3_EvictManagedTextures }, { 0, 0 } };
    static const win32hle_shim dv[] = {
        { "IDirect3DDevice7::QueryInterface", dv_QueryInterface }, { "IDirect3DDevice7::AddRef", hle_com_AddRef },
        { "IDirect3DDevice7::Release", dv_Release }, { "IDirect3DDevice7::GetCaps", dv_GetCaps },
        { "IDirect3DDevice7::EnumTextureFormats", dv_EnumTextureFormats },
        { "IDirect3DDevice7::BeginScene", dv_BeginScene }, { "IDirect3DDevice7::EndScene", dv_EndScene },
        { "IDirect3DDevice7::GetDirect3D", dv_GetDirect3D },
        { "IDirect3DDevice7::SetRenderTarget", dv_SetRenderTarget },
        { "IDirect3DDevice7::GetRenderTarget", dv_GetRenderTarget }, { "IDirect3DDevice7::Clear", dv_Clear },
        { "IDirect3DDevice7::SetTransform", dv_SetTransform }, { "IDirect3DDevice7::GetTransform", dv_GetTransform },
        { "IDirect3DDevice7::SetViewport", dv_SetViewport },
        { "IDirect3DDevice7::MultiplyTransform", dv_MultiplyTransform },
        { "IDirect3DDevice7::GetViewport", dv_GetViewport }, { "IDirect3DDevice7::SetMaterial", dv_SetMaterial },
        { "IDirect3DDevice7::GetMaterial", dv_GetMaterial }, { "IDirect3DDevice7::SetLight", dv_SetLight },
        { "IDirect3DDevice7::GetLight", dv_GetLight }, { "IDirect3DDevice7::SetRenderState", dv_SetRenderState },
        { "IDirect3DDevice7::GetRenderState", dv_GetRenderState },
        { "IDirect3DDevice7::BeginStateBlock", dv_BeginStateBlock },
        { "IDirect3DDevice7::EndStateBlock", dv_EndStateBlock }, { "IDirect3DDevice7::PreLoad", dv_PreLoad },
        { "IDirect3DDevice7::DrawPrimitive", dv_DrawPrimitive },
        { "IDirect3DDevice7::DrawIndexedPrimitive", dv_DrawIndexedPrimitive },
        { "IDirect3DDevice7::SetClipStatus", dv_SetClipStatus }, { "IDirect3DDevice7::GetClipStatus", dv_GetClipStatus },
        { "IDirect3DDevice7::DrawPrimitiveStrided", dv_DrawPrimitiveStrided },
        { "IDirect3DDevice7::DrawIndexedPrimitiveStrided", dv_DrawIndexedPrimitiveStrided },
        { "IDirect3DDevice7::DrawPrimitiveVB", dv_DrawPrimitiveVB },
        { "IDirect3DDevice7::DrawIndexedPrimitiveVB", dv_DrawIndexedPrimitiveVB },
        { "IDirect3DDevice7::ComputeSphereVisibility", dv_ComputeSphereVisibility },
        { "IDirect3DDevice7::GetTexture", dv_GetTexture }, { "IDirect3DDevice7::SetTexture", dv_SetTexture },
        { "IDirect3DDevice7::GetTextureStageState", dv_GetTextureStageState },
        { "IDirect3DDevice7::SetTextureStageState", dv_SetTextureStageState },
        { "IDirect3DDevice7::ValidateDevice", dv_ValidateDevice },
        { "IDirect3DDevice7::ApplyStateBlock", dv_ApplyStateBlock },
        { "IDirect3DDevice7::CaptureStateBlock", dv_CaptureStateBlock },
        { "IDirect3DDevice7::DeleteStateBlock", dv_DeleteStateBlock },
        { "IDirect3DDevice7::CreateStateBlock", dv_CreateStateBlock }, { "IDirect3DDevice7::Load", dv_Load },
        { "IDirect3DDevice7::LightEnable", dv_LightEnable }, { "IDirect3DDevice7::GetLightEnable", dv_GetLightEnable },
        { "IDirect3DDevice7::SetClipPlane", dv_SetClipPlane }, { "IDirect3DDevice7::GetClipPlane", dv_GetClipPlane },
        { "IDirect3DDevice7::GetInfo", dv_GetInfo }, { 0, 0 } };
    static const win32hle_shim vb[] = {
        { "IDirect3DVertexBuffer7::QueryInterface", vb_QueryInterface }, { "IDirect3DVertexBuffer7::AddRef", hle_com_AddRef },
        { "IDirect3DVertexBuffer7::Release", vb_Release }, { "IDirect3DVertexBuffer7::Lock", vb_Lock },
        { "IDirect3DVertexBuffer7::Unlock", vb_Unlock }, { "IDirect3DVertexBuffer7::ProcessVertices", vb_ProcessVertices },
        { "IDirect3DVertexBuffer7::GetVertexBufferDesc", vb_GetVertexBufferDesc },
        { "IDirect3DVertexBuffer7::Optimize", vb_Optimize },
        { "IDirect3DVertexBuffer7::ProcessVerticesStrided", vb_ProcessVerticesStrided }, { 0, 0 } };
    (void)ok_1;
    g_vt_d3d7 = hle_com_vtable(d3);
    g_vt_dev7 = hle_com_vtable(dv);
    g_vt_vb7 = hle_com_vtable(vb);
    g_d3d7 = hle_com_new(g_vt_d3d7, 12);
    MEM32(g_d3d7 + 4) = 0;
}

/* IDirectDraw::QueryInterface's answer for IID_IDirect3D7 (ddraw.c). */
uint32_t hle_d3d7_query(const uint8_t *iid) {
    uint32_t d1;
    memcpy(&d1, iid, 4);
    if (d1 != 0xF5049E77u) return 0;
    vtables();
    MEM32(g_d3d7 + 4)++;
    T("IDirect3D7 -> 0x%08X\n", g_d3d7);
    return g_d3d7;
}
