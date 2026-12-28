/*
 * wow.c - 32-bit programs only (portals32.dll): the structures of the GUI
 * system calls, between their 32-bit form (w32.h compiled for i386, also what
 * the program sees) and the 64-bit form the kernel half reads and writes.
 *
 * SYS() (u.h) finds out from the type of each argument whether it points to
 * such a structure; everything else about the GUI is the same source. Adding a
 * structure: a line in GK_ (u.h) and its layout here, one letter per field:
 *   d  32 bits                 p  a pointer (or an atom, a resource number)
 *   h  a handle                w  WPARAM and numbers as wide as a pointer
 *   l  LPARAM                  a number before a letter repeats it
 */
#ifdef __i386__
#include "u.h"
u64 NtUipi(u64, u64, u64, u64, u64, u64);

static const char *const layout[] = {
    [GK_MSG] = "hdwl3d", [GK_PAINT] = "h15d", [GK_CW] = "d2pd4d3hp", [GK_INFO] = "p5dw2h4d", [GK_CLASS] = "2dp2dp3h2ph",
    [GK_SEND] = "hdwlp2d", [GK_ULW] = "2h3p3dp", [GK_TRAY] = "h325d", [GK_APPBAR] = "h6dl", [GK_GLYPH] = "h3dp6d",
    [GK_TL] = "hp4dp3d3p", [GK_BLT] = "h4dh6dh2d", [GK_SCROLL] = "2h2d2php1d", [GK_DIB] = "h8d2p4dhp", [GK_TEXT] = "h3d2pdp",
};
_Static_assert(sizeof(MSG) == 28 && sizeof(PAINTSTRUCT) == 64 && sizeof(cw_args) == 48 && sizeof(wnd_info) == 52 && sizeof(WNDCLASSEX_) == 48 &&
               sizeof(send_args) == 28 && sizeof(ulw_args) == 36 && sizeof(tray_item) == 1304 && sizeof(appbar_data) == 32 && sizeof(glyph_args) == 44 &&
               sizeof(tl_args) == 52 && sizeof(blt_args) == 60 && sizeof(scroll_args) == 36 && sizeof(dib_args) == 68 && sizeof(text_args) == 32, "layout[] has all fields");

/* to64: from u32 fields to the kernel's; else back. Returns the size of the 64-bit form. */
static u32 convert(const char *f, u32 *p, u8 *k, int to64)
{
    u32 at = 0, align = 4;
    for (u32 n = 0; *f; f++) {
        if (*f == ' ') continue;
        if (*f >= '0' && *f <= '9') { n = n * 10 + (u32)(*f - '0'); continue; }
        for (n = n ? n : 1; n; n--, p++) {
            if (*f == 'd') { if (to64) *(u32 *)(k + at) = *p; else *p = *(u32 *)(k + at); at += 4; continue; }
            at = (at + 7) & ~7u; align = 8;
            if (!to64) *p = *(u32 *)(k + at);
            else *(u64 *)(k + at) = *f == 'p' ? KA((void *)*p) : *f == 'w' ? *p : (u64)(s64)(s32)*p;
            at += 8;
        }
    }
    return (at + align - 1) & ~(align - 1);
}
u64 gui_call(gui_stub f, u64 *a, const u8 *kind)
{
    u64 buf[(GK_BIG + 7) / 8];
    int i = 0;
    while (i < 5 && !kind[i]) i++;                                  /* no call has two of them */
    u32 *p = (u32 *)(u32)a[i];
    if (!p) return f(a[0], a[1], a[2], a[3], a[4], a[5]);
    const char *l = layout[kind[i] & 0x7F];
    memset(buf, 0, sizeof buf);
    convert(l, p, (u8 *)buf, 1);
    a[i] = KA(buf);
    const u64 r = f(a[0], a[1], a[2], a[3], a[4], a[5]);
    if (kind[i] & GK_OUT) convert(l, p, (u8 *)buf, 0);
    if (kind[i] == (GK_MSG | GK_OUT)) TEB_SENDER = ((u32 *)buf)[11];
    return r;
}

/* GetObject: BITMAP, DIBSECTION and LOGBRUSH hold addresses. */
int gui_get_object(HGDIOBJ h, int size, void *out)
{
    u32 k[26], *o = out;                                            /* the kernel's DIBSECTION: 104 bytes */
    const int type = (int)SYS(NtObjInfo, 0, h);
    if (type != 7 && type != 2) return (int)SYS(NtGetObject, h, size, out, 0);
    if (!out) return type == 7 ? 24 : 12;
    if (type == 2) {                                                /* OBJ_BRUSH */
        if (!SYS(NtGetObject, h, 16, k, 0)) return 0;
        memcpy(o, k, size < 12 ? (size_t)size : 12);
        return 12;
    }
    if (size < 24) return 0;
    const int n = (int)SYS(NtGetObject, h, size >= 84 ? 104 : 32, k, 0);
    if (n < 32) return 0;
    memcpy(o, k, 20); o[5] = k[6];
    if (n < 104) return 24;
    memcpy(o + 6, k + 8, 52); o[19] = k[22]; o[20] = k[24];
    return 84;
}
/* INPUT: 28 bytes here, 40 for the kernel */
UINT gui_send_input(const void *in, UINT n)
{
    const u32 *p = in;
    UINT done = 0;
    for (; n; n--, p += 7, done++) {
        u32 k[10] = { p[0], 0, p[1], p[2], p[3], p[4], p[5], 0, 0, 0 };
        if (p[0] == 0) k[8] = p[6]; else if (p[0] == 1) { k[5] = 0; k[6] = p[4]; }
        if (!SYS(NtUipi, UI_SENDINPUT, k, 1, 40)) break;
    }
    return done;
}
#endif
