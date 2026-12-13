/*
 * fakekernel.c - a stand-in for the Linux EFI stub in the QEMU tests.
 *
 * Started by the boot manager like a kernel. It prints (on ConOut, which
 * OVMF mirrors to the serial port):
 *   FAKEKERNEL cmdline=[<LoadOptions>]
 *   FAKEKERNEL initrd=<path> size=<n> data=<first line>   for every initrd=
 *       (read from the partition it was loaded from, like the EFI stub does)
 *   FAKEKERNEL entry=<PortalsBootEntry variable>
 * and powers the machine off. With "fakekernel.return" in the command line it
 * returns EFI_LOAD_ERROR to the boot manager instead (a kernel that fails).
 */
#include "../src/efi.h"

static EFI_SYSTEM_TABLE *ST;

void *memset(void *d, int c, UINTN n) { UINT8 *p = d; while (n--) *p++ = (UINT8)c; return d; }
void *memcpy(void *d, const void *s, UINTN n) { UINT8 *a = d; const UINT8 *b = s; while (n--) *a++ = *b++; return d; }

static void out(const CHAR16 *s) { ST->ConOut->OutputString(ST->ConOut, (CHAR16 *)s); }
static void outa(const char *s)
{
    CHAR16 b[2] = { 0, 0 };
    for (; *s; s++) { b[0] = (UINT8)*s; out(b); }
}
static void outn(UINTN v)
{
    char t[24]; int n = 0; char o[24];
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    for (int i = 0; i < n; i++) o[i] = t[n - 1 - i];
    o[n] = 0;
    outa(o);
}

static int has(const CHAR16 *s, const char *w)
{
    for (; *s; s++) {
        int i = 0;
        while (w[i] && s[i] == (CHAR16)w[i]) i++;
        if (!w[i]) return 1;
    }
    return 0;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    EFI_GUID li_guid = LOADED_IMAGE_GUID, fs_guid = SIMPLE_FS_GUID, vg = PORTALS_VENDOR_GUID;
    EFI_LOADED_IMAGE_PROTOCOL *li = 0;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs;
    EFI_FILE_PROTOCOL *root = 0;
    static CHAR16 cmd[4096];
    ST = st;

    st->BootServices->HandleProtocol(image, &li_guid, (void **)&li);
    UINTN n = 0;
    if (li && li->LoadOptions) {
        n = li->LoadOptionsSize / 2;
        if (n > 4095) n = 4095;
        memcpy(cmd, li->LoadOptions, n * 2);
    }
    cmd[n] = 0;
    outa("\r\nFAKEKERNEL cmdline=[");
    out(cmd);
    outa("]\r\n");

    if (li && !EFI_ERROR(st->BootServices->HandleProtocol(li->DeviceHandle, &fs_guid, (void **)&sfs)))
        sfs->OpenVolume(sfs, &root);
    for (CHAR16 *p = cmd; *p; p++) {
        if (!(p == cmd || p[-1] == ' ')) continue;
        if (!(p[0] == 'i' && p[1] == 'n' && p[2] == 'i' && p[3] == 't' && p[4] == 'r' &&
              p[5] == 'd' && p[6] == '=')) continue;
        CHAR16 path[256];
        int i = 0;
        for (CHAR16 *q = p + 7; *q && *q != ' ' && i < 255; q++) path[i++] = *q;
        path[i] = 0;
        outa("FAKEKERNEL initrd=");
        out(path);
        EFI_FILE_PROTOCOL *f;
        if (!root || EFI_ERROR(root->Open(root, &f, path, EFI_FILE_MODE_READ, 0))) {
            outa(" MISSING\r\n");
            continue;
        }
        static char data[256];
        UINTN got = sizeof data - 1;
        f->Read(f, &got, data);
        f->Close(f);
        data[got] = 0;
        for (UINTN j = 0; j < got; j++) if (data[j] == '\n' || data[j] == '\r') { data[j] = 0; break; }
        outa(" size=");
        outn(got);
        outa(" data=");
        outa(data);
        outa("\r\n");
    }

    CHAR16 id[128];
    UINTN sz = sizeof id - 2;
    UINT32 attr;
    if (!EFI_ERROR(st->RuntimeServices->GetVariable((CHAR16 *)L"PortalsBootEntry", &vg, &attr, &sz, id))) {
        id[sz / 2] = 0;
        outa("FAKEKERNEL entry=");
        out(id);
        outa("\r\n");
    } else {
        outa("FAKEKERNEL entry=(none)\r\n");
    }

    if (has(cmd, "fakekernel.return")) {
        outa("FAKEKERNEL returning an error\r\n");
        return EFI_LOAD_ERROR;
    }
    outa("FAKEKERNEL shutdown\r\n");
    st->BootServices->Stall(200000);
    st->RuntimeServices->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, 0);
    return EFI_SUCCESS;
}
