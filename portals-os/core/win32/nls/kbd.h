/* kbd.h - keyboard layouts: the system call of win32/nls/kernel/kbd.c (user mode: win32/gui/user/keylayout.c, apps/settings) */
#ifndef PORTALS_KBD_H
#define PORTALS_KBD_H
#define NLS_KBD_SYS 0x1E21
enum {
    KB_GET,                 /* () -> the active layout (HKL) */
    KB_LIST,                /* (u32 *hkl, max) -> how many are installed */
    KB_ACTIVATE,            /* (hkl; 0 the previous, 1 the next) -> the one before, 0: not installed */
    KB_KNOWN,               /* (index, kb_info *) -> 1, 0 at the end */
    KB_SETLIST,             /* (u32 *klid, n) -> error: the user's layouts, the first one is active and kept in Keyboard Layout\Preload */
    KB_LOAD,                /* (klid) -> hkl: installed until the user signs out */
    KB_UNLOAD,              /* (hkl) -> 1 */
    KB_KLID,                /* (hkl) -> klid */
    KB_TOUNICODE,           /* (kb_key *) -> the characters, -1 a dead key */
    KB_MAP,                 /* (code, MapVirtualKey type, hkl) -> 0: not a key of the layout */
    KB_SCAN,                /* (character, hkl) -> as VkKeyScanEx, 0xFFFF */
};
typedef struct { u32 klid, hkl; char name[40]; u32 rtl; } kb_info;
typedef struct { u32 vk, sc, hkl, flags; u8 shift, caps, ctrl, alt; u16 out[4]; } kb_key;        /* flags: 4 leave the dead key as it is */
#endif
