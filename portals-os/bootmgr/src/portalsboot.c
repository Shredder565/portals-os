/*
 * portalsboot.c - the Portals Boot Manager, a small UEFI application that
 * starts Portals like Windows Boot Manager starts Windows.
 *
 *   \EFI\Portals\portalsboot.efi   this program
 *   \EFI\Portals\entries.conf      what it can start (written by `portals boot
 *                                  sync-bootmgr`, see the format below)
 *   \EFI\Portals\state             boot counting: tries, last and good entry
 *   \EFI\Portals\oneshot           if present: show the menu once (written
 *                                  by `portals boot --menu-next-boot`)
 *
 * Normally nothing is shown: the default entry starts at once. The menu
 * ("Choose an option") opens when
 *   - Shift, Space, Esc or F8 is held/pressed while the computer starts,
 *   - \EFI\Portals\oneshot exists (it is removed), or
 *   - the last start-up did not finish (Linux did not reach the login
 *     screen, portals-bootmgr-ok.service): then it counts down and continues
 *     on its own; after `tries` such start-ups it picks the last entry that
 *     worked (like GRUB's recordfail menu in /etc/grub.d/01_portals_menu).
 *
 * A Linux kernel is an EFI executable (EFI stub): it is started with
 * LoadImage(file on this partition) + StartImage, its command line (with
 * initrd=\EFI\Portals\...) passed as UCS-2 LoadOptions. If it cannot be
 * started, the error is shown above the menu.
 *
 * entries.conf (UTF-8; one "key value" per line; '#' starts a comment):
 *   default ID           entry started normally
 *   menu-timeout SEC     menu opened by a key/oneshot: 0 = wait for a choice
 *   fail-timeout SEC     menu after a failed start-up: continue after SEC
 *   tries N              unconfirmed start-ups before the last good entry is used
 *   keywait MS           how long to look for a held key (default 300)
 *   color brown|blue     menu colours
 *   look graphic|text    the drawn menu (gfx.h), or the firmware's letters
 *   windows auto|off     look for Windows on the EFI system partitions; if there is one, every
 *                        start asks "Choose an operating system"
 *   choice-timeout SEC   ... and takes the default after SEC (0: does not ask)
 *   windows-start direct|firmware   start Windows' boot manager from here, or restart and let the
 *                        firmware do it (BootNext): with BitLocker, whose key is bound to an
 *                        undisturbed start, Windows would ask for the recovery key otherwise
 *   entry ID             starts an entry; the lines after it belong to it:
 *     kind portals|previous|safe|snapshot|efi|app
 *     title TEXT
 *     kernel \EFI\Portals\...\vmlinuz   (any EFI program for kind efi)
 *     path \EFI\...\X.EFI               the program of kind app (same as kernel;
 *                                        boot managers before "app" ignore such entries)
 *     initrd \EFI\Portals\...\initrd.img (repeatable)
 *     options TEXT                       kernel command line without initrd=
 *
 * Kinds: portals = the default Linux, previous = older kernels, safe = safe
 * mode, snapshot = "Restore from a snapshot", efi = "Other boot menu" (GRUB),
 * app = another EFI application with its own line in "Choose an option"
 * (Portals Core, our own OS: \EFI\PortalsCore\BOOTX64.EFI). An app is
 * started with LoadImage + StartImage and no command line, never by default
 * where there is a Linux entry (Portals Core installed on its own is the default,
 * and a Windows on another EFI system partition is added to the menu),
 * and is not counted by boot counting (it does not confirm start-ups).
 *
 * Built freestanding with x86_64-w64-mingw32-gcc (see build.sh), no EFI
 * library: efi.h is a copy of Portals Core's, extended.
 */
#include "efi.h"

#define VERSION "1.0"
#define CONF_PATH    "\\EFI\\Portals\\entries.conf"
#define STATE_PATH   "\\EFI\\Portals\\state"
#define ONESHOT_PATH "\\EFI\\Portals\\oneshot"
#define GRUB_SHIM    "\\EFI\\portals\\shimx64.efi"
#define GRUB_EFI     "\\EFI\\portals\\grubx64.efi"

#define MAX_ENTRIES 40
#define MAX_INITRD  4
#define ID_LEN      64
#define TITLE_LEN   128
#define PATH_LEN    192
#define OPT_LEN     1024

enum { K_PORTALS, K_PREVIOUS, K_SAFE, K_SNAPSHOT, K_EFI, K_APP };
#define MAX_APPS 3       /* kind app entries shown in "Choose an option" */

typedef struct {
    char id[ID_LEN];
    char title[TITLE_LEN];
    int kind;
    char kernel[PATH_LEN];
    char initrd[MAX_INITRD][PATH_LEN];
    int ninitrd;
    char options[OPT_LEN];
    EFI_HANDLE dev;                          /* on another volume (0: ours) */
} Entry;

static EFI_SYSTEM_TABLE *ST;
static EFI_BOOT_SERVICES *BS;
static EFI_RUNTIME_SERVICES *RT;
static EFI_HANDLE Self, Device;
static EFI_FILE_PROTOCOL *Root;
static EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *Out;
static EFI_SIMPLE_TEXT_INPUT_PROTOCOL *In;
static EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *InEx;

static Entry entries[MAX_ENTRIES];
static int nentries;
static char conf_default[ID_LEN];
static int menu_timeout = 0, fail_timeout = 30, max_tries = 2, keywait = 300;
static int color_blue = 0, look_text = 0;
static int windows_on = 0, choice_timeout = 10, windows_fw = 0;
#define WINDOWS_ID "windows"
static int conf_ok = 0;
static int ui_used = 0;

static struct { int tries; char last[ID_LEN]; char good[ID_LEN]; } state;

/* ---- tiny libc --------------------------------------------------------- */
void *memset(void *d, int c, UINTN n) { UINT8 *p = d; while (n--) *p++ = (UINT8)c; return d; }
void *memcpy(void *d, const void *s, UINTN n) { UINT8 *a = d; const UINT8 *b = s; while (n--) *a++ = *b++; return d; }
static UINTN slen(const char *s) { UINTN n = 0; while (s[n]) n++; return n; }
static int seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void scopy(char *d, const char *s, UINTN size)
{
    UINTN i = 0;
    for (; s[i] && i + 1 < size; i++) d[i] = s[i];
    d[i] = 0;
}
static void scat(char *d, const char *s, UINTN size)
{
    UINTN n = slen(d);
    if (n < size) scopy(d + n, s, size - n);
}
static int atoi_(const char *s)
{
    int neg = 0, v = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}
static void utoa_(UINTN v, char *buf)
{
    char tmp[24]; int n = 0;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int i = 0; i < n; i++) buf[i] = tmp[n - 1 - i];
    buf[n] = 0;
}

/* UTF-8 -> UCS-2 (characters outside the BMP become '?'). Returns length. */
static UINTN to16(const char *s, CHAR16 *out, UINTN max)
{
    UINTN n = 0;
    const UINT8 *p = (const UINT8 *)s;
    while (*p && n + 1 < max) {
        UINT32 c = *p++;
        if (c >= 0xF0) { c = '?'; while ((*p & 0xC0) == 0x80) p++; }
        else if (c >= 0xE0 && (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80) {
            c = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F); p += 2;
        } else if (c >= 0xC0 && (p[0] & 0xC0) == 0x80) {
            c = ((c & 0x1F) << 6) | (p[0] & 0x3F); p++;
        } else if (c >= 0x80) c = '?';
        out[n++] = (CHAR16)c;
    }
    out[n] = 0;
    return n;
}

#include "gfx.h"

/* ---- console ----------------------------------------------------------- */
static UINTN cols = 80, rows = 25;
static UINTN A_NORMAL, A_TITLE, A_DIM, A_SEL, A_ERR;

static void put(const char *s)
{
    static CHAR16 buf[256];
    char piece[208];
    if (gfx_on) { serial(s); return; }
    while (*s) {
        if (*s == '\n') { Out->OutputString(Out, (CHAR16 *)L"\r\n"); s++; continue; }
        const char *e = s;
        while (*e && *e != '\n' && e - s < 200) e++;
        while (e > s + 1 && ((UINT8)*e & 0xC0) == 0x80) e--;   /* keep UTF-8 sequences whole */
        memcpy(piece, s, (UINTN)(e - s));
        piece[e - s] = 0;
        to16(piece, buf, 256);
        Out->OutputString(Out, buf);
        s = e;
    }
}

static void at(UINTN col, UINTN row) { if (gfx_on) { serial("\r\n"); return; } Out->SetCursorPosition(Out, col, row); }
static void attr(UINTN a) { if (!gfx_on) Out->SetAttribute(Out, a); }

static const char *status_text(EFI_STATUS s)
{
    switch (s) {
    case EFI_SUCCESS: return "success";
    case EFI_LOAD_ERROR: return "the file is not a program this computer can start (load error)";
    case EFI_INVALID_PARAMETER: return "invalid parameter";
    case EFI_UNSUPPORTED: return "not supported";
    case EFI_BUFFER_TOO_SMALL: return "buffer too small";
    case EFI_DEVICE_ERROR: return "device error (the disk could not be read)";
    case EFI_OUT_OF_RESOURCES: return "out of memory";
    case EFI_NOT_FOUND: return "file not found";
    case EFI_ACCESS_DENIED: return "access denied";
    case EFI_SECURITY_VIOLATION: return "refused by Secure Boot (the file is not signed)";
    }
    return "error";
}

static void set_colors(void)
{
    UINTN bg = color_blue ? EFI_BLUE : EFI_BROWN;
    A_NORMAL = EFI_WHITE | EFI_BG(bg);
    A_TITLE = (color_blue ? EFI_WHITE : EFI_YELLOW) | EFI_BG(bg);
    A_DIM = EFI_LIGHTGRAY | EFI_BG(bg);
    A_SEL = bg | EFI_BG(EFI_LIGHTGRAY);
    A_ERR = EFI_WHITE | EFI_BG(EFI_RED);
}

static void screen_init(void)
{
    UINTN c, r;
    if (Out->Mode && !EFI_ERROR(Out->QueryMode(Out, (UINTN)Out->Mode->Mode, &c, &r)) && c >= 40 && r >= 20) {
        cols = c; rows = r;
    }
}

static void wipe(void)
{
    static int tried;
    if (!tried && !look_text) gfx_ok = gfx_init();              /* only when there is something to show: a start without menu stays as fast */
    tried = 1;
    if (gfx_ok && !gfx_on) { Out->EnableCursor(Out, 0); gfx_on = 1; }
    if (gfx_on) return;
    attr(A_NORMAL);
    Out->ClearScreen(Out);
    Out->EnableCursor(Out, 0);
}

/* ---- keys -------------------------------------------------------------- */
static int is_null_key(EFI_INPUT_KEY *k) { return k->ScanCode == 0 && k->UnicodeChar == 0; }

/* Wait up to ms milliseconds (ms < 0: forever) for a key. 1 = got one. */
static int read_key(EFI_INPUT_KEY *k, int ms)
{
    for (int t = 0; ms < 0 || t <= ms; t += 10) {
        EFI_STATUS s;
        if (InEx) {
            EFI_KEY_DATA d;
            s = InEx->ReadKeyStrokeEx(InEx, &d);
            if (!EFI_ERROR(s)) *k = d.Key;
        } else {
            s = In->ReadKeyStroke(In, k);
        }
        if (!EFI_ERROR(s) && !is_null_key(k)) return 1;
        BS->Stall(10000);
    }
    return 0;
}

static int is_menu_key(EFI_INPUT_KEY *k)
{
    return k->UnicodeChar == ' ' || k->ScanCode == SCAN_ESC || k->ScanCode == SCAN_F8;
}

/* Shift, Space, Esc or F8 held (or pressed) during the first ms milliseconds. */
static int menu_key_held(int ms)
{
    for (int t = 0; t <= ms; t += 10) {
        EFI_STATUS s;
        EFI_INPUT_KEY k;
        if (InEx) {
            EFI_KEY_DATA d;
            s = InEx->ReadKeyStrokeEx(InEx, &d);
            if (!EFI_ERROR(s)) {
                UINT32 sh = d.KeyState.KeyShiftState;
                if ((sh & EFI_SHIFT_STATE_VALID) && (sh & (EFI_LEFT_SHIFT | EFI_RIGHT_SHIFT)))
                    return 1;
                if (is_menu_key(&d.Key)) return 1;
                continue;   /* drain the next key at once */
            }
        } else {
            s = In->ReadKeyStroke(In, &k);
            if (!EFI_ERROR(s)) { if (is_menu_key(&k)) return 1; continue; }
        }
        BS->Stall(10000);
    }
    return 0;
}

/* ---- files ------------------------------------------------------------- */
static EFI_FILE_PROTOCOL *open_path(const char *path, UINT64 mode)
{
    CHAR16 w[PATH_LEN];
    EFI_FILE_PROTOCOL *f;
    to16(path, w, PATH_LEN);
    for (UINTN i = 0; w[i]; i++) if (w[i] == '/') w[i] = '\\';
    if (!Root || EFI_ERROR(Root->Open(Root, &f, w, mode, 0))) return 0;
    return f;
}

static int file_exists(const char *path)
{
    EFI_FILE_PROTOCOL *f = open_path(path, EFI_FILE_MODE_READ);
    if (!f) return 0;
    f->Close(f);
    return 1;
}

/* Read a small file; NUL-terminated pool buffer or NULL. */
static char *read_file(const char *path, UINTN max)
{
    EFI_FILE_PROTOCOL *f = open_path(path, EFI_FILE_MODE_READ);
    if (!f) return 0;
    char *buf = 0;
    UINTN got = max;
    if (!EFI_ERROR(BS->AllocatePool(EfiLoaderData, max + 1, (void **)&buf))) {
        if (EFI_ERROR(f->Read(f, &got, buf))) { BS->FreePool(buf); buf = 0; }
        else buf[got] = 0;
    }
    f->Close(f);
    return buf;
}

static void delete_file(const char *path)
{
    EFI_FILE_PROTOCOL *f = open_path(path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE);
    if (f) f->Delete(f);   /* Delete also closes */
}

static int write_file(const char *path, const char *data, UINTN len)
{
    delete_file(path);
    EFI_FILE_PROTOCOL *f = open_path(path, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE);
    if (!f) return 0;
    UINTN n = len;
    EFI_STATUS s = f->Write(f, &n, (void *)data);
    f->Flush(f);
    f->Close(f);
    return !EFI_ERROR(s) && n == len;
}

/* ---- entries.conf ------------------------------------------------------ */
static int kind_of(const char *v)
{
    if (seq(v, "previous")) return K_PREVIOUS;
    if (seq(v, "safe")) return K_SAFE;
    if (seq(v, "snapshot")) return K_SNAPSHOT;
    if (seq(v, "efi")) return K_EFI;
    if (seq(v, "app")) return K_APP;
    return K_PORTALS;
}

/* Iterate "key value" lines of text; calls fn(key, value) (both trimmed). */
static void each_line(char *text, void (*fn)(char *, char *))
{
    char *p = text;
    while (*p) {
        char *line = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        UINTN n = slen(line);
        while (n && (line[n - 1] == '\r' || line[n - 1] == ' ' || line[n - 1] == '\t')) line[--n] = 0;
        while (*line == ' ' || *line == '\t') line++;
        if (!*line || *line == '#') continue;
        char *v = line;
        while (*v && *v != ' ' && *v != '\t' && *v != '=') v++;
        if (*v) { *v++ = 0; while (*v == ' ' || *v == '\t' || *v == '=') v++; }
        fn(line, v);
    }
}

static Entry *cur;
static void conf_line(char *k, char *v)
{
    if (seq(k, "entry")) {
        cur = nentries < MAX_ENTRIES ? &entries[nentries++] : 0;
        if (cur) { memset(cur, 0, sizeof *cur); scopy(cur->id, v, ID_LEN); scopy(cur->title, v, TITLE_LEN); }
        return;
    }
    if (cur) {
        if (seq(k, "title")) scopy(cur->title, v, TITLE_LEN);
        else if (seq(k, "kind")) cur->kind = kind_of(v);
        else if (seq(k, "kernel") || seq(k, "linux") || seq(k, "efi") || seq(k, "path")) scopy(cur->kernel, v, PATH_LEN);
        else if (seq(k, "initrd") && cur->ninitrd < MAX_INITRD) scopy(cur->initrd[cur->ninitrd++], v, PATH_LEN);
        else if (seq(k, "options")) scopy(cur->options, v, OPT_LEN);
        return;
    }
    if (seq(k, "default")) scopy(conf_default, v, ID_LEN);
    else if (seq(k, "menu-timeout")) menu_timeout = atoi_(v);
    else if (seq(k, "fail-timeout")) fail_timeout = atoi_(v);
    else if (seq(k, "tries")) max_tries = atoi_(v);
    else if (seq(k, "keywait")) keywait = atoi_(v);
    else if (seq(k, "color")) color_blue = seq(v, "blue");
    else if (seq(k, "look")) look_text = seq(v, "text");
    else if (seq(k, "windows")) windows_on = seq(v, "auto");
    else if (seq(k, "choice-timeout")) choice_timeout = atoi_(v);
    else if (seq(k, "windows-start")) windows_fw = seq(v, "firmware");
}

static void load_conf(void)
{
    char *text = read_file(CONF_PATH, 256 * 1024);
    if (!text) return;
    cur = 0;
    each_line(text, conf_line);
    BS->FreePool(text);
    /* entries without a kernel cannot start */
    int j = 0;
    for (int i = 0; i < nentries; i++)
        if (entries[i].kernel[0]) { if (i != j) entries[j] = entries[i]; j++; }
    nentries = j;
    conf_ok = nentries > 0;
    if (keywait < 0) keywait = 0;
    if (keywait > 5000) keywait = 5000;
    if (max_tries < 1) max_tries = 1;
}

/* No usable entries.conf: offer GRUB if it is still installed. */
static void fallback_entries(void)
{
    const char *p = file_exists(GRUB_SHIM) ? GRUB_SHIM : file_exists(GRUB_EFI) ? GRUB_EFI : 0;
    if (!p || nentries >= MAX_ENTRIES) return;
    Entry *e = &entries[nentries++];
    memset(e, 0, sizeof *e);
    scopy(e->id, "grub", ID_LEN);
    scopy(e->title, "GRUB boot menu", TITLE_LEN);
    e->kind = K_EFI;
    scopy(e->kernel, p, PATH_LEN);
}

/* A Windows on another EFI system partition (Portals Core has one of its own): offer it in
 * the menu, so that nobody needs the firmware's boot menu to get back to it. */
#define WINDOWS_EFI "\\EFI\\Microsoft\\Boot\\bootmgfw.efi"
static void find_windows(void)
{
    EFI_GUID fs_guid = SIMPLE_FS_GUID;
    EFI_HANDLE *hs;
    UINTN n;
    int found = 0;
    for (int i = 0; i < nentries; i++) if (entries[i].kind != K_APP && !windows_on) return;      /* a list from before Linux Portals did this */
    if (!nentries || EFI_ERROR(BS->LocateHandleBuffer(ByProtocol, &fs_guid, 0, &n, &hs))) return;
    for (UINTN i = 0; i < n && nentries < MAX_ENTRIES && found < 3; i++) {
        EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs;
        EFI_FILE_PROTOCOL *r, *f;
        CHAR16 w[PATH_LEN];
        if (EFI_ERROR(BS->HandleProtocol(hs[i], &fs_guid, (void **)&sfs)) || EFI_ERROR(sfs->OpenVolume(sfs, &r))) continue;
        to16(WINDOWS_EFI, w, PATH_LEN);
        if (!EFI_ERROR(r->Open(r, &f, w, EFI_FILE_MODE_READ, 0))) {
            f->Close(f);
            Entry *e = &entries[nentries++];
            memset(e, 0, sizeof *e);
            scopy(e->id, WINDOWS_ID, ID_LEN);
            scopy(e->title, found ? "Windows (another disk)" : "Windows", TITLE_LEN);
            e->kind = K_APP;
            scopy(e->kernel, WINDOWS_EFI, PATH_LEN);
            e->dev = hs[i];
            found++;
        }
        r->Close(r);
    }
    BS->FreePool(hs);
}

static int find_entry(const char *id)
{
    if (!id || !id[0]) return -1;
    for (int i = 0; i < nentries; i++) if (seq(entries[i].id, id)) return i;
    return -1;
}

/* An app is never started by itself next to a Linux Portals, except Windows if the user made it the default. Where Portals Core was
 * installed on its own (its setup program writes "default portals-core" and there is no
 * Linux entry), it is what this computer starts. */
static int default_entry(void)
{
    int i = find_entry(conf_default), linux_ = 0;
    for (int k = 0; k < nentries; k++) if (entries[k].kind != K_APP && entries[k].kind != K_EFI) linux_ = 1;
    if (i >= 0 && (entries[i].kind != K_APP || !linux_ || seq(conf_default, WINDOWS_ID))) return i;
    for (i = 0; i < nentries; i++) if (entries[i].kind == K_PORTALS) return i;
    for (i = 0; i < nentries; i++) if (entries[i].kind != K_APP) return i;   /* not an app */
    return -1;
}

/* ---- state (boot counting) -------------------------------------------- */
static void state_line(char *k, char *v)
{
    if (seq(k, "tries")) state.tries = atoi_(v);
    else if (seq(k, "last")) scopy(state.last, v, ID_LEN);
    else if (seq(k, "good")) scopy(state.good, v, ID_LEN);
}

static void load_state(void)
{
    memset(&state, 0, sizeof state);
    char *text = read_file(STATE_PATH, 4096);
    if (!text) return;
    each_line(text, state_line);
    BS->FreePool(text);
    if (state.tries < 0) state.tries = 0;
}

static void save_state(void)
{
    char buf[256], num[24];
    buf[0] = 0;
    scat(buf, "# Portals Boot Manager: start-ups not yet confirmed by Linux\ntries=", sizeof buf);
    utoa_((UINTN)state.tries, num);
    scat(buf, num, sizeof buf);
    scat(buf, "\nlast=", sizeof buf); scat(buf, state.last, sizeof buf);
    scat(buf, "\ngood=", sizeof buf); scat(buf, state.good, sizeof buf);
    scat(buf, "\n", sizeof buf);
    write_file(STATE_PATH, buf, slen(buf));
}

/* The entry to use after repeated failed start-ups: the last one that
 * worked, else the newest previous kernel. -1: none other than def. */
static int fallback_for(int def)
{
    int g = find_entry(state.good);
    if (g >= 0 && g != def && (entries[g].kind == K_PORTALS || entries[g].kind == K_PREVIOUS)) return g;
    for (int i = 0; i < nentries; i++)
        if (i != def && entries[i].kind == K_PREVIOUS) return i;
    return -1;
}

/* ---- UI ---------------------------------------------------------------- */
enum { A_CONTINUE, A_PREVIOUS, A_SNAPSHOTS, A_SAFE, A_GRUB, A_FIRMWARE, A_OFF, A_MORE, A_LIST, A_APP };  /* A_LIST, A_APP + entry index */

static int item_icon(const Item *it)
{
    switch (it->tag) {
    case A_CONTINUE: return ICON_LOGO;
    case A_PREVIOUS: case A_SNAPSHOTS: case A_LIST: return ICON_CLOCK;
    case A_SAFE: return ICON_SHIELD;
    case A_GRUB: return ICON_LIST;
    case A_FIRMWARE: case A_MORE: return ICON_SLIDERS;
    case A_OFF: return ICON_POWER;
    }
    const Entry *e = &entries[it->tag - A_APP];
    return e->kind == K_PORTALS ? ICON_LOGO : e->dev ? ICON_WINDOW : ICON_CHIP;
}

/* One line, before the computer restarts or turns off. */
static void text_at(UINTN row, UINTN a, const char *s);
static void status(const char *s)
{
    wipe();
    text_at(1, A_TITLE, s);
    if (gfx_on) gfx_status(s);
}

#define LEFT 4

static void text_at(UINTN row, UINTN a, const char *s)
{
    attr(a); at(LEFT, row); put(s);
}

/* Draw a wrapped paragraph from row; returns the next free row. */
static UINTN para(UINTN row, UINTN a, const char *s)
{
    UINTN width = cols - LEFT * 2;
    char line[200];
    if (width > sizeof line - 1) width = sizeof line - 1;
    while (*s && row < rows - 3) {
        UINTN n = 0;
        while (s[n] && s[n] != '\n') n++;
        UINTN cut = n;
        if (cut > width) {
            cut = width;
            while (cut > 0 && s[cut] != ' ') cut--;
            if (cut == 0) cut = width;
        }
        memcpy(line, s, cut);
        line[cut] = 0;
        text_at(row++, a, line);
        s += cut;
        while (*s == ' ' || *s == '\n') s++;
    }
    return row;
}

static void draw_countdown(UINTN row, int secs)
{
    char buf[100], num[24];
    if (!gfx_on) {
        attr(A_NORMAL); at(0, row);
        for (UINTN i = 0; i + 1 < cols; i++) put(" ");
    }
    if (secs <= 0) { if (gfx_on) gfx_countdown(0); return; }
    buf[0] = 0;
    scat(buf, "Continuing in ", sizeof buf);
    utoa_((UINTN)secs, num); scat(buf, num, sizeof buf);
    scat(buf, secs == 1 ? " second" : " seconds", sizeof buf);
    scat(buf, " (press any key to stop)", sizeof buf);
    text_at(row, A_TITLE, buf);
    if (gfx_on) gfx_countdown(buf);
}

/* Show a menu. Returns the chosen index, -1 for Esc. With timeout > 0 the
 * selected item is chosen when it runs out (any key stops the countdown). */
static int run_menu(const char *title, const char *msg, int msg_err, const Item *items, int n,
                    int sel, int timeout, const char *info)
{
    UINTN width = cols - LEFT * 2;
    if (width > 72) width = 72;
    ui_used = 1;
    if (sel < 0 || sel >= n) sel = 0;
    for (int first = 1;; first = 0) {
        UINTN crow = rows - 3;
        wipe();
        if (gfx_on && !first) { gfx_rows(items, n, sel); goto wait; }
        UINTN row = 1;
        text_at(row++, A_TITLE, title);
        row++;
        if (msg && *msg) { row = para(row, msg_err ? A_TITLE : A_DIM, msg); row++; }
        for (int i = 0; i < n && row < rows - 3; i++) {
            char line[200];
            line[0] = 0;
            scat(line, i == sel ? " > " : "   ", sizeof line);
            scat(line, items[i].label, sizeof line);
            while (slen(line) < width && slen(line) < sizeof line - 1) scat(line, " ", sizeof line);
            text_at(row++, i == sel ? A_SEL : A_NORMAL, line);
            if (items[i].desc && items[i].desc[0] && row < rows - 3) {
                line[0] = 0;
                scat(line, "     ", sizeof line);
                scat(line, items[i].desc, sizeof line);
                text_at(row++, A_DIM, line);
            }
        }
        row++;
        if (info && *info) row = para(row, A_DIM, info);
        text_at(rows - 2, A_DIM, "Up/Down: choose    Enter: select    Esc: back");
        if (gfx_on) gfx_menu(title, msg, msg_err, items, n, sel, info);
        draw_countdown(crow, timeout);
    wait:;
        EFI_INPUT_KEY k;
        while (timeout > 0) {
            if (read_key(&k, 1000)) { timeout = 0; draw_countdown(crow, 0); goto key; }
            timeout--;
            draw_countdown(crow, timeout);
            if (timeout == 0) return sel;
        }
        read_key(&k, -1);
    key:
        if (k.ScanCode == SCAN_UP) sel = sel > 0 ? sel - 1 : n - 1;
        else if (k.ScanCode == SCAN_DOWN) sel = sel + 1 < n ? sel + 1 : 0;
        else if (k.ScanCode == SCAN_HOME) sel = 0;
        else if (k.ScanCode == SCAN_END) sel = n - 1;
        else if (k.ScanCode == SCAN_ESC) return -1;
        else if (k.UnicodeChar == '\r' || k.UnicodeChar == '\n') return sel;
        else if (k.UnicodeChar >= '1' && k.UnicodeChar <= '9' && k.UnicodeChar - '1' < n)
            return k.UnicodeChar - '1';
    }
}

/* ---- starting an entry ------------------------------------------------- */
static EFI_DEVICE_PATH_PROTOCOL *file_device_path(EFI_HANDLE volume, const char *path)
{
    EFI_GUID dp_guid = DEVICE_PATH_GUID;
    EFI_DEVICE_PATH_PROTOCOL *dev = 0;
    UINTN devlen = 0;
    if (!EFI_ERROR(BS->HandleProtocol(volume, &dp_guid, (void **)&dev)) && dev) {
        EFI_DEVICE_PATH_PROTOCOL *n = dev;
        while (!(n->Type == DP_TYPE_END && n->SubType == DP_SUBTYPE_END)) {
            UINTN l = n->Length[0] | (n->Length[1] << 8);
            if (l < 4) break;
            devlen += l;
            n = (EFI_DEVICE_PATH_PROTOCOL *)((UINT8 *)n + l);
        }
    }
    CHAR16 w[PATH_LEN];
    UINTN chars = to16(path, w, PATH_LEN) + 1;
    for (UINTN i = 0; w[i]; i++) if (w[i] == '/') w[i] = '\\';
    UINTN nodelen = 4 + chars * 2;
    UINT8 *dp;
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData, devlen + nodelen + 4, (void **)&dp))) return 0;
    if (devlen) memcpy(dp, dev, devlen);
    UINT8 *node = dp + devlen;
    node[0] = DP_TYPE_MEDIA; node[1] = DP_SUBTYPE_FILE;
    node[2] = (UINT8)(nodelen & 0xFF); node[3] = (UINT8)(nodelen >> 8);
    memcpy(node + 4, w, chars * 2);
    UINT8 *end = node + nodelen;
    end[0] = DP_TYPE_END; end[1] = DP_SUBTYPE_END; end[2] = 4; end[3] = 0;
    return (EFI_DEVICE_PATH_PROTOCOL *)dp;
}

static char errbuf[512];

static void set_error(const char *a, const char *b, const char *c)
{
    errbuf[0] = 0;
    scat(errbuf, a, sizeof errbuf);
    if (b) scat(errbuf, b, sizeof errbuf);
    if (c) scat(errbuf, c, sizeof errbuf);
}

/* Restart and let the firmware start Windows: its own Boot#### entry as BootNext. Returns if there is none. */
static void windows_by_firmware(void)
{
    EFI_GUID gv = GLOBAL_VARIABLE_GUID;
    static UINT16 order[128];
    static UINT8 opt[2048];
    static const char want[] = "BOOTMGFW.EFI";
    UINTN sz = sizeof order;
    UINT32 a;
    if (EFI_ERROR(RT->GetVariable((CHAR16 *)L"BootOrder", &gv, &a, &sz, order))) return;
    for (UINTN i = 0; i < sz / 2; i++) {
        CHAR16 name[9] = { 'B', 'o', 'o', 't', 0, 0, 0, 0, 0 };
        for (int d = 0; d < 4; d++) name[4 + d] = (CHAR16)"0123456789ABCDEF"[(order[i] >> (12 - 4 * d)) & 15];
        UINTN n = sizeof opt;
        if (EFI_ERROR(RT->GetVariable(name, &gv, &a, &n, opt)) || n < 8) continue;
        /* attributes, length of the device path, description, device path: the program's name is in there as UCS-2 */
        int hit = 0;
        for (UINTN o = 6; o + 2 * (sizeof want - 1) <= n && !hit; o++) {
            UINTN k = 0;
            for (; k < sizeof want - 1; k++) {
                UINT8 c = opt[o + 2 * k];
                if (c >= 'a' && c <= 'z') c = (UINT8)(c - 32);
                if (c != (UINT8)want[k] || opt[o + 2 * k + 1]) break;
            }
            hit = k == sizeof want - 1;
        }
        if (!hit) continue;
        if (EFI_ERROR(RT->SetVariable((CHAR16 *)L"BootNext", &gv, EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS |
                                      EFI_VARIABLE_RUNTIME_ACCESS, 2, &order[i]))) return;
        status("Restarting into Windows...");
        BS->Stall(300000);
        RT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, 0);
    }
}

/* Start entry e. Returns only when it could not start (errbuf says why). */
static void start_entry(Entry *e)
{
    static char cmd[OPT_LEN + MAX_INITRD * (PATH_LEN + 8) + 8];
    static CHAR16 wcmd[sizeof cmd];
    EFI_GUID li_guid = LOADED_IMAGE_GUID, vg = PORTALS_VENDOR_GUID;

    if (windows_fw && e->dev && seq(e->id, WINDOWS_ID)) windows_by_firmware();     /* back: no such entry; start it from here */
    if (!e->dev && !file_exists(e->kernel)) {
        set_error("Portals could not start \"", e->title, "\": ");
        scat(errbuf, "the file ", sizeof errbuf);
        scat(errbuf, e->kernel, sizeof errbuf);
        scat(errbuf, " is missing. Choose another option below.", sizeof errbuf);
        return;
    }
    for (int i = 0; i < e->ninitrd; i++) {
        if (!file_exists(e->initrd[i])) {
            set_error("Portals could not start \"", e->title, "\": the file ");
            scat(errbuf, e->initrd[i], sizeof errbuf);
            scat(errbuf, " is missing. Choose another option below.", sizeof errbuf);
            return;
        }
    }

    cmd[0] = 0;
    scat(cmd, e->options, sizeof cmd);
    for (int i = 0; i < e->ninitrd; i++) {
        if (cmd[0]) scat(cmd, " ", sizeof cmd);
        scat(cmd, "initrd=", sizeof cmd);
        scat(cmd, e->initrd[i], sizeof cmd);
    }
    if (e->kind == K_APP) cmd[0] = 0;          /* an EFI application: no command line */
    UINTN wlen = to16(cmd, wcmd, sizeof wcmd / sizeof wcmd[0]);

    EFI_DEVICE_PATH_PROTOCOL *dp = file_device_path(e->dev ? e->dev : Device, e->kernel);
    EFI_HANDLE h = 0;
    EFI_STATUS s = dp ? BS->LoadImage(0, Self, dp, 0, 0, &h) : EFI_OUT_OF_RESOURCES;
    if (dp) BS->FreePool(dp);
    if (EFI_ERROR(s)) {
        set_error("Portals could not load ", e->kernel, ": ");
        scat(errbuf, status_text(s), sizeof errbuf);
        scat(errbuf, ".", sizeof errbuf);
        return;
    }
    EFI_LOADED_IMAGE_PROTOCOL *li;
    if (!EFI_ERROR(BS->HandleProtocol(h, &li_guid, (void **)&li)) && wlen) {
        li->LoadOptions = wcmd;
        li->LoadOptionsSize = (UINT32)((wlen + 1) * sizeof(CHAR16));
    }

    /* Boot counting: Linux (portals-bootmgr-ok.service) confirms a start-up
     * that reached the login screen. Snapshots are never confirmed, so they
     * do not count. */
    if (e->kind != K_SNAPSHOT && e->kind != K_EFI && e->kind != K_APP) {
        state.tries++;
        scopy(state.last, e->id, ID_LEN);
        save_state();
    }
    CHAR16 wid[ID_LEN];
    UINTN idl = to16(e->id, wid, ID_LEN);
    RT->SetVariable((CHAR16 *)L"PortalsBootEntry", &vg,
                    EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                    (idl + 1) * sizeof(CHAR16), wid);

    gfx_on = 0;
    if (ui_used) {
        attr(EFI_LIGHTGRAY | EFI_BG(EFI_BLACK));
        Out->ClearScreen(Out);
    }
    UINTN xsize = 0;
    CHAR16 *xdata = 0;
    s = BS->StartImage(h, &xsize, &xdata);

    /* Back here: it stopped or failed. */
    set_error("\"", e->title, "\" stopped: ");
    scat(errbuf, EFI_ERROR(s) ? status_text(s) : "it returned to the boot manager", sizeof errbuf);
    scat(errbuf, ". Choose another option below.", sizeof errbuf);
    if (xdata) BS->FreePool(xdata);
    BS->SetWatchdogTimer(0, 0, 0, 0);
}

/* ---- actions ----------------------------------------------------------- */
static void firmware_settings(void)
{
    EFI_GUID gv = GLOBAL_VARIABLE_GUID;
    UINT64 sup = 0, ind = 0;
    UINTN sz = sizeof sup;
    UINT32 a;
    if (EFI_ERROR(RT->GetVariable((CHAR16 *)L"OsIndicationsSupported", &gv, &a, &sz, &sup)) ||
        !(sup & EFI_OS_INDICATIONS_BOOT_TO_FW_UI)) {
        set_error("This computer's firmware cannot be opened from here. ",
                  "Restart and press the firmware key (often F2, F10, F12 or Del) instead.", 0);
        return;
    }
    sz = sizeof ind;
    if (EFI_ERROR(RT->GetVariable((CHAR16 *)L"OsIndications", &gv, &a, &sz, &ind))) ind = 0;
    ind |= EFI_OS_INDICATIONS_BOOT_TO_FW_UI;
    EFI_STATUS s = RT->SetVariable((CHAR16 *)L"OsIndications", &gv,
                                   EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS |
                                   EFI_VARIABLE_RUNTIME_ACCESS, sizeof ind, &ind);
    if (EFI_ERROR(s)) {
        set_error("Could not ask the firmware to open its settings: ", status_text(s), ".");
        return;
    }
    status("Restarting into the UEFI firmware settings...");
    BS->Stall(500000);
    RT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, 0);
}

static void turn_off(void)
{
    status("Turning off...");
    BS->Stall(300000);
    RT->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, 0);
}

static const char *SNAPSHOT_HELP =
    "Starting a snapshot does not change your computer: when you restart, Portals is as it "
    "was before. To go back to a snapshot for good, start it, check that everything works, "
    "open the Terminal and run:  sudo portals boot restore NUMBER";

/* A list of entries of one kind. Returns when Esc is pressed or one failed. */
static void entry_list(const char *title, int kind, const char *info, const char *none)
{
    static Item items[MAX_ENTRIES];
    static int map[MAX_ENTRIES];
    int n = 0;
    for (int i = 0; i < nentries; i++) {
        if (entries[i].kind != kind) continue;
        items[n].label = entries[i].title;
        items[n].desc = 0;
        items[n].tag = A_LIST;
        map[n++] = i;
    }
    int r = run_menu(title, none, 0, items, n, 0, 0, info);
    if (r < 0 || n == 0) return;
    start_entry(&entries[map[r]]);   /* returns only on failure; main menu shows errbuf */
}

static int has_kind(int kind)
{
    for (int i = 0; i < nentries; i++) if (entries[i].kind == kind) return 1;
    return 0;
}

/* "Choose an option". target: the entry Continue starts. */
static void main_menu(const char *reason, int target, int timeout)
{
    static char msg[700], cont_desc[TITLE_LEN + 32];
    Item items[8 + MAX_APPS];
    if (reason) scopy(msg, reason, sizeof msg); else msg[0] = 0;
    int msg_err = reason != 0;
    for (;;) {
        int n = 0;
        if (target >= 0) {
            cont_desc[0] = 0;
            scat(cont_desc, "Start ", sizeof cont_desc);
            scat(cont_desc, entries[target].title, sizeof cont_desc);
            items[n++] = (Item){ "Continue", cont_desc, A_CONTINUE };
        }
        if (has_kind(K_PREVIOUS))
            items[n++] = (Item){ "Previous version of Portals", "Start an earlier kernel", A_PREVIOUS };
        if (conf_ok && (has_kind(K_PORTALS) || has_kind(K_SNAPSHOT)))
            items[n++] = (Item){ "Restore from a snapshot", "Start Portals as it was before an update", A_SNAPSHOTS };
        if (has_kind(K_SAFE))
            items[n++] = (Item){ "Safe mode", "Start with a text console to repair problems", A_SAFE };
        for (int i = 0, apps = 0; i < nentries && apps < MAX_APPS; i++)
            if (entries[i].kind == K_APP && i != target) {
                items[n++] = (Item){ entries[i].title, entries[i].dev ? "Start the Windows on this computer" : "Start a different operating system (UEFI program)", A_APP + i };
                apps++;
            }
        if (has_kind(K_EFI))
            items[n++] = (Item){ "Other boot menu", "Start GRUB or another EFI program", A_GRUB };
        items[n++] = (Item){ "UEFI Firmware Settings", "Change settings in your PC's firmware", A_FIRMWARE };
        items[n++] = (Item){ "Turn off your PC", "", A_OFF };

        int r = run_menu("Choose an option", msg, msg_err, items, n, 0, timeout,
                         "Portals Boot Manager " VERSION " - Advanced startup");
        timeout = 0;
        errbuf[0] = 0;
        if (r < 0) continue;
        switch (items[r].tag) {
        case A_CONTINUE: start_entry(&entries[target]); break;
        case A_PREVIOUS:
            entry_list("Previous version of Portals", K_PREVIOUS,
                       "Use an earlier kernel if Portals does not start after an update.", "");
            break;
        case A_SNAPSHOTS:
            entry_list("Restore from a snapshot", K_SNAPSHOT, SNAPSHOT_HELP,
                       has_kind(K_SNAPSHOT) ? "" :
                       "No snapshots yet. Portals makes a snapshot before and after every update.");
            break;
        case A_SAFE:
            for (int i = 0; i < nentries; i++)
                if (entries[i].kind == K_SAFE) { start_entry(&entries[i]); break; }
            break;
        case A_GRUB: entry_list("Other boot menu", K_EFI, "", ""); break;
        case A_FIRMWARE: firmware_settings(); break;
        case A_OFF: turn_off(); break;
        default:
            if (items[r].tag >= A_APP) start_entry(&entries[items[r].tag - A_APP]);
            break;
        }
        if (errbuf[0]) { scopy(msg, errbuf, sizeof msg); msg_err = 1; errbuf[0] = 0; }
        else { msg[0] = 0; msg_err = 0; }
    }
}

/* Windows is on this computer too: the first question at every start. */
static void choose_system(int def)
{
    Item items[4 + MAX_APPS];
    int n = 0, sel = 0, linux_ = -1;
    for (int i = 0; i < nentries && linux_ < 0; i++) if (entries[i].kind == K_PORTALS) linux_ = i;
    if (linux_ >= 0) items[n++] = (Item){ entries[linux_].title, "Start Portals", A_APP + linux_ };
    for (int pass = 0; pass < 2; pass++)                       /* Windows, then Portals Core */
        for (int i = 0, apps = 0; i < nentries && apps < MAX_APPS && n < 1 + MAX_APPS; i++)
            if (entries[i].kind == K_APP && (entries[i].dev ? 0 : 1) == pass) {
                if (i == def) sel = n;
                items[n++] = (Item){ entries[i].title, entries[i].dev ? "Start Windows" : "Start a different operating system", A_APP + i };
                apps++;
            }
    items[n++] = (Item){ "More options", "Safe mode, snapshots, earlier versions, firmware settings", A_MORE };
    items[n++] = (Item){ "Turn off your PC", "", A_OFF };
    int r = run_menu("Choose an operating system", 0, 0, items, n, sel, choice_timeout, "Portals Boot Manager " VERSION);
    if (r >= 0 && items[r].tag == A_OFF) turn_off();
    if (r >= 0 && items[r].tag >= A_APP) {
        start_entry(&entries[items[r].tag - A_APP]);
        main_menu(errbuf, linux_ >= 0 ? linux_ : def, 0);
    }
    main_menu(0, linux_ >= 0 ? linux_ : def, 0);
}

/* ---- entry point ------------------------------------------------------- */
EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    EFI_GUID li_guid = LOADED_IMAGE_GUID, fs_guid = SIMPLE_FS_GUID, ex_guid = TEXT_INPUT_EX_GUID;
    EFI_LOADED_IMAGE_PROTOCOL *li;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs;

    Self = image; ST = st; BS = st->BootServices; RT = st->RuntimeServices;
    Out = st->ConOut; In = st->ConIn;
    if (EFI_ERROR(BS->HandleProtocol(st->ConsoleInHandle, &ex_guid, (void **)&InEx))) InEx = 0;
    if (InEx) {
        UINT8 ks = EFI_TOGGLE_STATE_VALID | EFI_KEY_STATE_EXPOSED;
        InEx->SetState(InEx, &ks);   /* report Shift alone, where supported */
    }
    if (!EFI_ERROR(BS->HandleProtocol(image, &li_guid, (void **)&li))) {
        Device = li->DeviceHandle;
        if (!EFI_ERROR(BS->HandleProtocol(Device, &fs_guid, (void **)&sfs))) sfs->OpenVolume(sfs, &Root);
    }
    screen_init();

    load_conf();
    set_colors();
    if (!conf_ok) fallback_entries();
    else find_windows();
    load_state();

    int show = 0;
    if (file_exists(ONESHOT_PATH)) { delete_file(ONESHOT_PATH); show = 1; }
    if (menu_key_held(keywait)) show = 1;
    BS->SetWatchdogTimer(0, 0, 0, 0);

    int def = default_entry();
    if (!conf_ok) {
        set_error("The list of things to start (" CONF_PATH ") is missing or empty. ",
                  "Start Portals from a USB stick and run: sudo portals boot sync-bootmgr", 0);
        main_menu(errbuf, def, 0);
    }
    if (state.tries >= 1 && def >= 0 && entries[def].kind != K_EFI && entries[def].kind != K_APP) {
        static char reason[300];
        int target = def;
        scopy(reason, "Portals didn't start correctly last time.", sizeof reason);
        if (state.tries >= max_tries) {
            int fb = fallback_for(def);
            if (fb >= 0) {
                target = fb;
                scat(reason, " It will start the last version that worked: ", sizeof reason);
                scat(reason, entries[fb].title, sizeof reason);
                scat(reason, ".", sizeof reason);
            }
        }
        /* a key held at start: wait for a choice instead of counting down */
        main_menu(reason, target, show ? 0 : (fail_timeout > 0 ? fail_timeout : 30));
    }
    if (def >= 0 && entries[def].kind == K_APP && nentries > 1 && menu_timeout > 0) show = 2;   /* two systems: a few seconds to choose */
    if (show != 1 && windows_on && choice_timeout > 0)
        for (int i = 0; i < nentries; i++) if (entries[i].kind == K_APP && entries[i].dev) choose_system(def);     /* does not return */
    if (show || def < 0) main_menu(0, def, def < 0 ? 0 : menu_timeout);

    start_entry(&entries[def]);
    main_menu(errbuf, def, 0);
    return EFI_SUCCESS;
}
