/*
 * misc_mac.c - the Win32 calls Dungeon Siege imports that win32hle does not
 * answer yet and that need no more than a line or two: display modes, the
 * keyboard's layout, resource enumeration, console titles, thread contexts.
 * The ones that are really another call (ExtTextOutA is TextOutA, say) call
 * the shim that answers it, through the import table like the guest would.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include "win32hle.h"
#include "ds_mac.h"

static uint32_t call(const char *name, int n, const uint32_t *args) {
    uint32_t va = hle_resolve(name);
    if (!va) hle_fatal("misc_mac: no shim %s", name);
    return hle_call_guest(va, n, args);
}

/* ---------------------------------------------------------------- kernel32 */

static void k_IsDBCSLeadByte(void)   { RET(0, 1); }
static void k_IsDBCSLeadByteEx(void) { RET(0, 2); }
static void k_TerminateThread(void) {
    fprintf(stderr, "[host] TerminateThread(0x%X) from sub_%08X: not done (a thread runs to its end)\n", A32(0), g_cur_func);
    RET(1, 2);
}
static void k_SuspendThread(void)  { RET(0, 1); }
static void k_Thread32First(void)  { hle_set_last_error(18); RET(0, 2); }   /* ERROR_NO_MORE_FILES */
static void k_Thread32Next(void)   { hle_set_last_error(18); RET(0, 2); }
static void k_GetConsoleTitleA(void) { if (A32(0) && A32(1)) MEM8(A32(0)) = 0; RET(0, 2); }
static void k_SetConsoleTitleA(void) { RET(1, 1); }
static void k_GetLongPathNameA(void) {                   /* (short, long, n) */
    const char *s = ASTR(0);
    char *d = ASTR(1);
    uint32_t n = A32(2), len = s ? (uint32_t)strlen(s) : 0;
    if (!s) { hle_set_last_error(87); RET(0, 3); }
    if (!d || n <= len) RET(len + 1, 3);
    memmove(d, s, len + 1);
    RET(len, 3);
}
static void k_ExpandEnvironmentStringsA(void) {          /* (src, dst, n): nothing to expand */
    const char *s = ASTR(0);
    char *d = ASTR(1);
    uint32_t n = A32(2), len = s ? (uint32_t)strlen(s) + 1 : 1;
    if (d && n >= len) memmove(d, s ? s : "", len);
    RET(len, 3);
}
static void k_EnumResourceTypesA(void)     { RET(1, 3); }   /* (module, proc, param): none to tell */
static void k_EnumResourceNamesA(void)     { RET(1, 4); }
static void k_EnumResourceLanguagesA(void) { RET(1, 5); }
static void k_FindResourceExA(void) {                     /* (module, type, name, language) */
    uint32_t args[3] = { A32(0), A32(2), A32(1) };
    RET(call("FindResourceA", 3, args), 4);
}
static void k_GetThreadContext(void) { hle_set_last_error(50); RET(0, 2); }
static void k_GetPriorityClass(void) { RET(0x20, 1); }            /* NORMAL_PRIORITY_CLASS */
static void k_VerLanguageNameA(void) {                    /* (lang, buf, n) */
    static const char s[] = "English (United States)";
    char *d = ASTR(1);
    uint32_t n = A32(2);
    if (d && n) { strncpy(d, s, n - 1); d[n - 1] = 0; }
    RET((uint32_t)strlen(s), 3);
}
/* MapViewOfFileEx(map, access, off_hi, off_lo, bytes, base): where it can.
 * A view at a given base is one another process shares on Windows; here
 * none does, so any base will do as long as the caller is told the truth. */
static void k_MapViewOfFileEx(void) {
    uint32_t args[5] = { A32(0), A32(1), A32(2), A32(3), A32(4) };
    uint32_t want = A32(5), va = call("MapViewOfFile", 5, args);
    if (want && va && va != want)
        fprintf(stderr, "[host] MapViewOfFileEx wanted 0x%08X, got 0x%08X\n", want, va);
    RET(va, 6);
}

/* ---------------------------------------------------------------- user32 */

static void u_MessageBoxW(void) {
    char t[512] = "", c[256] = "";
    for (int i = 0, k = 0; A32(1) && i < 511; i++) { uint16_t ch = MEM16(A32(1) + 2u * (uint32_t)i); if (!ch) break; t[k++] = ch < 128 ? (char)ch : '?'; t[k] = 0; }
    for (int i = 0, k = 0; A32(2) && i < 255; i++) { uint16_t ch = MEM16(A32(2) + 2u * (uint32_t)i); if (!ch) break; c[k++] = ch < 128 ? (char)ch : '?'; c[k] = 0; }
    fprintf(stderr, "[MessageBox] %s: %s\n", c, t);
    uint32_t b = A32(3) & 0xF;
    RET(b == 4 || b == 3 ? 6u : b == 5 ? 4u : 1u, 4);
}
static void u_SystemParametersInfoA(void) {              /* (action, ui, pv, winini) */
    uint32_t action = A32(0), pv = A32(2);
    switch (action) {
    case 0x30: {                                          /* SPI_GETWORKAREA: the screen */
        int w = 1024, h = 768;
        hle_screen_desktop(&w, &h);
        if (pv) MEM32(pv) = 0, MEM32(pv + 4) = 0, MEM32(pv + 8) = (uint32_t)w, MEM32(pv + 12) = (uint32_t)h;
        break;
    }
    case 0x10: case 0x0E: case 0x50: case 0x52: case 0x3A: /* screensaver, low-power: off */
        if (pv) MEM32(pv) = 0;
        break;
    case 0x0A: case 0x2F: case 0x4A: case 0x68: case 0x70: /* keyboard and mouse speeds */
        if (pv) MEM32(pv) = 10;
        break;
    case 0x03:                                            /* SPI_GETMOUSE: thresholds, acceleration */
        if (pv) MEM32(pv) = 6, MEM32(pv + 4) = 10, MEM32(pv + 8) = 1;
        break;
    case 0x2C:                                            /* SPI_GETSTICKYKEYS */
    case 0x34:                                            /* SPI_GETTOGGLEKEYS */
    case 0x32:                                            /* SPI_GETFILTERKEYS */
        break;                                            /* left as the caller filled them */
    default:
        break;                                            /* the SETs: taken */
    }
    RET(1, 4);
}
/* EnumDisplaySettingsA(device, mode, DEVMODEA): ENUM_CURRENT_SETTINGS (-1)
 * is the desktop; the list is DirectDraw's modes, at 16 and 32 bits. */
static void u_EnumDisplaySettingsA(void) {
    uint32_t i = A32(1), dm = A32(2);
    int dw = 1024, dh = 768, w, h, bpp;
    hle_screen_desktop(&dw, &dh);
    int modes[HLE_DD_MAX_MODES][2];
    int n = hle_dd_modes(dw, dh, modes);
    if (i == 0xFFFFFFFFu || i == 0xFFFFFFFEu) w = dw, h = dh, bpp = 32;
    else if (i < (uint32_t)n * 2) w = modes[i / 2][0], h = modes[i / 2][1], bpp = i % 2 ? 32 : 16;
    else RET(0, 3);
    if (dm) {
        uint16_t size = MEM16(dm + 36), extra = MEM16(dm + 38);
        memset(hle_ptr(dm), 0, size >= 124 ? size : 124);
        strcpy((char *)hle_ptr(dm), "DISPLAY");
        MEM16(dm + 32) = 0x0401, MEM16(dm + 36) = size ? size : 156, MEM16(dm + 38) = extra;
        MEM32(dm + 40) = 0x00040000u | 0x00080000u | 0x00100000u | 0x00200000u | 0x00400000u;   /* BITSPERPEL, PELSWIDTH/HEIGHT, DISPLAYFLAGS, FREQUENCY */
        MEM32(dm + 104) = (uint32_t)bpp, MEM32(dm + 108) = (uint32_t)w, MEM32(dm + 112) = (uint32_t)h;
        MEM32(dm + 120) = 60;
    }
    RET(1, 3);
}
static void u_GetDoubleClickTime(void) { RET(500, 0); }
static void u_GetCaretBlinkTime(void)  { RET(530, 0); }
static void u_UnregisterClassA(void)   { RET(1, 2); }
static void u_GetKeyboardLayout(void)  { RET(0x04090409u, 1); }   /* US English */
/* VkKeyScanA(ch): the key (low byte) and shift state (high: 1 shift) that
 * type ch on a US keyboard. */
static void u_VkKeyScanA(void) {
    int c = (int)(A32(0) & 0xFF);
    static const char shifted[] = ")!@#$%^&*(";
    static const struct { char c, s; uint8_t vk; } punct[] = {
        { ';', ':', 0xBA }, { '=', '+', 0xBB }, { ',', '<', 0xBC }, { '-', '_', 0xBD }, { '.', '>', 0xBE },
        { '/', '?', 0xBF }, { '`', '~', 0xC0 }, { '[', '{', 0xDB }, { '\\', '|', 0xDC }, { ']', '}', 0xDD },
        { '\'', '"', 0xDE },
    };
    if (c >= 'a' && c <= 'z') RET((uint32_t)toupper(c), 1);
    if (c >= 'A' && c <= 'Z') RET(0x100u | (uint32_t)c, 1);
    if (c >= '0' && c <= '9') RET((uint32_t)c, 1);
    for (int i = 0; i < 10; i++) if (c == shifted[i]) RET(0x100u | (uint32_t)('0' + i), 1);
    for (size_t i = 0; i < sizeof punct / sizeof *punct; i++) {
        if (c == punct[i].c) RET(punct[i].vk, 1);
        if (c == punct[i].s) RET(0x100u | punct[i].vk, 1);
    }
    if (c == ' ') RET(0x20, 1);
    if (c == '\r' || c == '\n') RET(0x0D, 1);
    if (c == '\t') RET(0x09, 1);
    if (c == 8) RET(0x08, 1);
    if (c == 27) RET(0x1B, 1);
    RET(0xFFFFu, 1);
}
static void u_GetLastActivePopup(void) { RET(A32(0), 1); }
static void u_GetDlgItemInt(void) {                       /* (dlg, id, &ok, signed) */
    if (A32(2)) MEM32(A32(2)) = 0;
    RET(0, 4);
}
static void u_IsIconic(void)        { RET(0, 1); }
static void u_SetClassLongA(void)   { RET(0, 3); }
static void u_DrawFrameControl(void) { RET(1, 4); }

/* ---------------------------------------------------------------- gdi32 */

static void g_ExtTextOutA(void) {                        /* (dc, x, y, options, rect, str, n, dx) */
    uint32_t args[5] = { A32(0), A32(1), A32(2), A32(5), A32(6) };
    RET(call("TextOutA", 5, args), 8);
}
static void g_TextOutW(void) {                           /* (dc, x, y, wstr, n) */
    uint32_t n = A32(4), mark = hle_scratch_mark();
    uint32_t s = hle_scratch(n + 1);
    for (uint32_t i = 0; i < n; i++) { uint16_t ch = MEM16(A32(3) + 2 * i); MEM8(s + i) = (uint8_t)(ch < 256 ? ch : '?'); }
    uint32_t args[5] = { A32(0), A32(1), A32(2), s, n };
    uint32_t r = call("TextOutA", 5, args);
    hle_scratch_release(mark);
    RET(r, 5);
}
static void g_GetCharWidthA(void) {                      /* (dc, first, last, widths) */
    uint32_t dc = A32(0), first = A32(1), last = A32(2), out = A32(3);
    if (!out || last < first || last - first > 0xFFFF) RET(0, 4);
    uint32_t mark = hle_scratch_mark();
    uint32_t ch = hle_scratch(16), size = hle_scratch(16);
    for (uint32_t c = first; c <= last; c++) {
        MEM8(ch) = (uint8_t)c, MEM32(size) = 0;
        uint32_t args[4] = { dc, ch, 1, size };
        call("GetTextExtentPoint32A", 4, args);
        MEM32(out + 4 * (c - first)) = MEM32(size);
    }
    hle_scratch_release(mark);
    RET(1, 4);
}
static void g_GetDIBits(void) { RET(0, 7); }

/* ---------------------------------------------------------------- ole32 */

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static void o_IIDFromString(void) {                      /* (wide "{...}", &iid) */
    uint32_t s = A32(0), out = A32(1);
    char g[40];
    int k = 0;
    for (; s && k < 39; k++) { uint16_t ch = MEM16(s + 2u * (uint32_t)k); if (!ch) break; g[k] = (char)ch; }
    g[k] = 0;
    /* {XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX} */
    if (k != 38 || g[0] != '{' || g[37] != '}' || !out) RET(0x80004005u, 2);   /* E_FAIL */
    uint8_t b[16];
    const int pos[16] = { 1, 3, 5, 7, 10, 12, 15, 17, 20, 22, 25, 27, 29, 31, 33, 35 };
    for (int i = 0; i < 16; i++) {
        int hi = hexv(g[pos[i]]), lo = hexv(g[pos[i] + 1]);
        if (hi < 0 || lo < 0) RET(0x80004005u, 2);
        b[i] = (uint8_t)(hi << 4 | lo);
    }
    /* Data1..3 are little-endian in memory */
    uint8_t *o = (uint8_t *)hle_ptr(out);
    o[0] = b[3], o[1] = b[2], o[2] = b[1], o[3] = b[0], o[4] = b[5], o[5] = b[4], o[6] = b[7], o[7] = b[6];
    memcpy(o + 8, b + 8, 8);
    RET(0, 2);
}
static void o_CoInitializeEx(void) { RET(0, 2); }

/* ---------------------------------------------------------------- binkw32 */

static void b_BinkSetSoundTrack(void) { RETV(1); }
static void b_BinkOpenMiles(void)     { RET(1, 1); }    /* a sound system for BinkSetSoundSystem, which takes any */

const win32hle_shim ds_misc_shims[] = {
    { "IsDBCSLeadByte", k_IsDBCSLeadByte },           { "IsDBCSLeadByteEx", k_IsDBCSLeadByteEx },
    { "TerminateThread", k_TerminateThread },         { "SuspendThread", k_SuspendThread },
    { "Thread32First", k_Thread32First },             { "Thread32Next", k_Thread32Next },
    { "GetConsoleTitleA", k_GetConsoleTitleA },       { "SetConsoleTitleA", k_SetConsoleTitleA },
    { "GetLongPathNameA", k_GetLongPathNameA },       { "ExpandEnvironmentStringsA", k_ExpandEnvironmentStringsA },
    { "EnumResourceTypesA", k_EnumResourceTypesA },   { "EnumResourceNamesA", k_EnumResourceNamesA },
    { "EnumResourceLanguagesA", k_EnumResourceLanguagesA }, { "FindResourceExA", k_FindResourceExA },
    { "GetThreadContext", k_GetThreadContext },       { "GetPriorityClass", k_GetPriorityClass },
    { "VerLanguageNameA", k_VerLanguageNameA },       { "MapViewOfFileEx", k_MapViewOfFileEx },
    { "MessageBoxW", u_MessageBoxW },                 { "SystemParametersInfoA", u_SystemParametersInfoA },
    { "EnumDisplaySettingsA", u_EnumDisplaySettingsA }, { "GetDoubleClickTime", u_GetDoubleClickTime },
    { "GetCaretBlinkTime", u_GetCaretBlinkTime },     { "UnregisterClassA", u_UnregisterClassA },
    { "GetKeyboardLayout", u_GetKeyboardLayout },     { "VkKeyScanA", u_VkKeyScanA },
    { "GetLastActivePopup", u_GetLastActivePopup },   { "GetDlgItemInt", u_GetDlgItemInt },
    { "IsIconic", u_IsIconic },                       { "SetClassLongA", u_SetClassLongA },
    { "DrawFrameControl", u_DrawFrameControl },
    { "ExtTextOutA", g_ExtTextOutA },                 { "TextOutW", g_TextOutW },
    { "GetCharWidthA", g_GetCharWidthA },             { "GetDIBits", g_GetDIBits },
    { "IIDFromString", o_IIDFromString },             { "CoInitializeEx", o_CoInitializeEx },
    { "_BinkSetSoundTrack@4", b_BinkSetSoundTrack },  { "_BinkOpenMiles@4", b_BinkOpenMiles },
    { NULL, NULL }
};
