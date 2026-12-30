/*
 * ramdisk.c - the files Portals needs, copied into memory at boot.
 *
 * Portals has no disk driver of its own yet (that is a later milestone).
 * Before ExitBootServices, boot.c asks us to copy every file in
 * \PORTALS\APPS and \PORTALS\STARTUP.TXT from the boot volume through the
 * firmware's file system protocol (if the boot volume cannot be read or has
 * no \PORTALS\APPS, as when GRUB starts us from a live ISO: from a FAT
 * volume on the same device, else any volume, that has it - find_volume).
 * Files over 2 MB (RAMDISK_MAX_FILE) are listed but not copied: they run from
 * the disk (every program does when a storage driver found it; the copies are
 * for machines whose disk we cannot drive).
 * Started from a CD or a live ISO (boot.live), \PORTALS\SYSTEM, FONTS and
 * SYSWOW64 are read too: drivers/setup/live.c makes a C: drive in memory from all of it.
 * The live ISO's Core brings its files in its own image and needs no volume at all (from_image).
 * After boot the files are read-only memory: fs_find() returns them.
 */
#include "core.h"

#define MAX_FILES 512
static rd_file files[MAX_FILES];
static size_t n_files, n_bytes;

static EFI_BOOT_SERVICES *bs;
static EFI_FILE_PROTOCOL *root;

size_t ramdisk_count(void) { return n_files; }
size_t ramdisk_bytes(void) { return n_bytes; }
const rd_file *ramdisk_get(size_t i) { return i < n_files ? &files[i] : NULL; }

static EFI_FILE_PROTOCOL *open_path(const CHAR16 *path)
{
    EFI_FILE_PROTOCOL *f;
    if (EFI_ERROR(root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ, 0))) return NULL;
    return f;
}

/* Copy one open file into memory and add it under the given full path. */
static void add_file(EFI_FILE_PROTOCOL *f, const char *path, u64 size)
{
    if (n_files >= MAX_FILES) return;
    rd_file *r = &files[n_files];
    strncpy(r->name, path, sizeof r->name - 1);
    r->size = size;
    r->data = NULL;
    if (size <= (boot.live ? 64u << 20 : RAMDISK_MAX_FILE)) {        /* live: there is no disk to run the big ones from */
        void *buf;
        if (EFI_ERROR(bs->AllocatePool(EfiLoaderData, size + 1, &buf))) return;
        UINTN got = size;
        if (EFI_ERROR(f->Read(f, &got, buf)) || got != size) { bs->FreePool(buf); return; }
        ((u8 *)buf)[size] = 0;                 /* text files end with a 0 byte */
        r->data = buf;
        n_bytes += size;
    }
    n_files++;
}

static void load_dir(const CHAR16 *wpath, const char *path)
{
    EFI_FILE_PROTOCOL *d = open_path(wpath);
    if (!d) return;
    UINTN cap = 1024;
    EFI_FILE_INFO *info;
    if (EFI_ERROR(bs->AllocatePool(EfiLoaderData, cap, (void **)&info))) { d->Close(d); return; }
    for (;;) {
        UINTN size = cap;
        if (EFI_ERROR(d->Read(d, &size, info)) || size == 0) break;   /* size 0 = end of directory */
        if (info->Attribute & EFI_FILE_DIRECTORY) continue;
        char name[128];
        size_t n = utf16_to_utf8(info->FileName, wcslen(info->FileName), name, 60);
        name[n < 60 ? n : 60] = 0;
        char full[192];
        fmt_snprintf(full, sizeof full, "%s\\%s", path, name);
        if (strlen(full) >= sizeof files[0].name) continue;            /* name too long for us */
        EFI_FILE_PROTOCOL *f;
        if (EFI_ERROR(d->Open(d, &f, info->FileName, EFI_FILE_MODE_READ, 0))) continue;
        add_file(f, full, info->FileSize);
        f->Close(f);
    }
    bs->FreePool(info);
    d->Close(d);
}

/* Is this volume on a CD (an El Torito boot image)? Its device path ends with a CD-ROM node (type 4, subtype 2). */
static int on_cd(EFI_HANDLE h)
{
    EFI_GUID dp_guid = DEVICE_PATH_GUID;
    u8 *dp;
    if (EFI_ERROR(bs->HandleProtocol(h, &dp_guid, (void **)&dp))) return 0;
    for (int guard = 0; guard < 64 && dp[0] != 0x7F; guard++) {
        u16 len = (u16)(dp[2] | dp[3] << 8);
        if (dp[0] == 4 && dp[1] == 2) return 1;
        if (len < 4) break;
        dp += len;
    }
    return 0;
}

static EFI_FILE_PROTOCOL *open_volume(EFI_HANDLE h)
{
    EFI_GUID fs_guid = SIMPLE_FS_GUID;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs;
    EFI_FILE_PROTOCOL *r;
    if (!h || EFI_ERROR(bs->HandleProtocol(h, &fs_guid, (void **)&sfs))) return NULL;
    if (EFI_ERROR(sfs->OpenVolume(sfs, &r))) return NULL;
    return r;
}

static int has_apps(EFI_FILE_PROTOCOL *r)
{
    EFI_FILE_PROTOCOL *d;
    if (EFI_ERROR(r->Open(r, &d, (CHAR16 *)u"\\PORTALS\\APPS", EFI_FILE_MODE_READ, 0))) return 0;
    d->Close(d);
    return 1;
}

/* Bytes of a device path without its end node. */
static size_t dp_size(const u8 *dp)
{
    size_t n = 0;
    for (int guard = 0; guard < 64 && dp[n] != 0x7F; guard++) {
        u16 len = (u16)(dp[n + 2] | dp[n + 3] << 8);
        if (len < 4) break;
        n += len;
    }
    return n;
}

/* Started from a volume the firmware cannot read, or one without \PORTALS\APPS:
 * GRUB on the live ISO chainloads us from the ISO 9660 file system (the CD as
 * a whole). Take a FAT volume on the same device that has \PORTALS\APPS (the
 * ISO's EFI boot image), else any volume that has it. */
static EFI_FILE_PROTOCOL *find_volume(EFI_HANDLE boot_dev)
{
    EFI_GUID fs_guid = SIMPLE_FS_GUID, dp_guid = DEVICE_PATH_GUID;
    EFI_HANDLE *hs;
    UINTN n;
    u8 *bdp = NULL;
    size_t blen = 0;
    if (EFI_ERROR(bs->LocateHandleBuffer(ByProtocol, &fs_guid, NULL, &n, &hs))) return NULL;
    if (boot_dev && !EFI_ERROR(bs->HandleProtocol(boot_dev, &dp_guid, (void **)&bdp))) blen = dp_size(bdp);
    EFI_FILE_PROTOCOL *found = NULL;
    for (int pass = blen ? 0 : 1; pass < 2 && !found; pass++) {
        for (UINTN i = 0; i < n && !found; i++) {
            u8 *dp;
            if (hs[i] == boot_dev) continue;
            if (pass == 0 && (EFI_ERROR(bs->HandleProtocol(hs[i], &dp_guid, (void **)&dp)) ||
                              dp_size(dp) < blen || memcmp(dp, bdp, blen) != 0)) continue;
            EFI_FILE_PROTOCOL *r = open_volume(hs[i]);
            if (r && has_apps(r)) found = r;
            else if (r) r->Close(r);
        }
    }
    bs->FreePool(hs);
    return found;
}

/* The live ISO's Core has its files in itself: a section ".live" that tools/mklive.py adds. Whether the firmware can read the stick
 * or the CD (many cannot: ISO 9660, or the ISO's files copied to a FAT stick by a tool) then does not matter; GRUB could.
 * "PORTLIVE", count, then { name[64], size, offset from the section's start } (all numbers 64 bits), then the files. */
static int from_image(const u8 *img, u64 img_size)
{
    u32 pe = *(const u32 *)(img + 0x3C);
    if (pe + 0x18 > 4096) return 0;
    u32 n = *(const u16 *)(img + pe + 6), opt = *(const u16 *)(img + pe + 20);
    for (u32 i = 0; i < n && pe + 24 + opt + 40 * (i + 1) <= 4096; i++) {
        const u8 *s = img + pe + 24 + opt + 40 * i;
        if (memcmp(s, ".live\0\0\0", 8)) continue;
        u64 size = *(const u32 *)(s + 8), at = *(const u32 *)(s + 12);
        if (size < 16 || at + size > img_size || memcmp(img + at, "PORTLIVE", 8)) return 0;
        u64 count = *(const u64 *)(img + at + 8);
        if (count > MAX_FILES || 16 + count * 80 > size) return 0;
        for (u64 k = 0; k < count; k++) {
            const u8 *e = img + at + 16 + 80 * k;
            u64 len = *(const u64 *)(e + 64), off = *(const u64 *)(e + 72);
            if (e[63] || off > size || len >= size - off) return 0;           /* (one more byte: text files end with a 0) */
            rd_file *r = &files[n_files++];
            memcpy(r->name, e, 64);
            r->size = len;
            r->data = (u8 *)img + at + off;
            n_bytes += len;
        }
        return 1;
    }
    return 0;
}

static void load_file(const CHAR16 *wpath, const char *path)
{
    EFI_FILE_PROTOCOL *f = open_path(wpath);
    if (!f) return;
    EFI_GUID info_guid = FILE_INFO_GUID;
    u8 ibuf[512];
    UINTN isize = sizeof ibuf;
    if (!EFI_ERROR(f->GetInfo(f, &info_guid, &isize, ibuf))) add_file(f, path, ((EFI_FILE_INFO *)ibuf)->FileSize);
    f->Close(f);
}

int ramdisk_load(EFI_HANDLE image, EFI_BOOT_SERVICES *boot_services)
{
    EFI_GUID li_guid = LOADED_IMAGE_GUID;
    EFI_LOADED_IMAGE_PROTOCOL *li;
    bs = boot_services;
    if (EFI_ERROR(bs->HandleProtocol(image, &li_guid, (void **)&li))) return -1;
    if (from_image(li->ImageBase, li->ImageSize)) { boot.live = 1; return 0; }
    root = open_volume(li->DeviceHandle);
    int cd = boot.live = on_cd(li->DeviceHandle);
    if (!root || !has_apps(root)) {
        EFI_FILE_PROTOCOL *other = find_volume(li->DeviceHandle);
        if (other) {
            if (root) root->Close(root);
            root = other;
            boot.live = 1; cd = 0;             /* chainloaded by the live ISO's GRUB, from a CD or a stick */
            kprintf("[portals] programs from another volume with \\PORTALS\\APPS (the boot volume has none)\n");
        }
    }
    if (!root) return -1;

    load_dir((const CHAR16 *)u"\\PORTALS\\APPS", "\\PORTALS\\APPS");
    load_file((const CHAR16 *)u"\\PORTALS\\STARTUP.TXT", "\\PORTALS\\STARTUP.TXT");
    if (boot.live) {
        load_dir((const CHAR16 *)u"\\PORTALS\\SYSTEM", "\\PORTALS\\SYSTEM");
        load_dir((const CHAR16 *)u"\\PORTALS\\FONTS", "\\PORTALS\\FONTS");
        load_dir((const CHAR16 *)u"\\PORTALS\\SYSWOW64", "\\PORTALS\\SYSWOW64");       /* 32-bit programs */
        /* "Install Portals" copies the core from C:; the live ISO has it as SYSTEM\core.efi, our own CD is started from it */
        if (cd && !fs_find("\\PORTALS\\SYSTEM\\core.efi")) load_file((const CHAR16 *)u"\\EFI\\BOOT\\BOOTX64.EFI", "\\PORTALS\\SYSTEM\\core.efi");
    }
    root->Close(root);
    return 0;
}

const rd_file *fs_find(const char *path)
{
    for (size_t i = 0; i < n_files; i++)
        if (stricmp_(files[i].name, path) == 0) return &files[i];
    return NULL;
}

/* Call fn(name, size) for every file directly inside a folder. */
int fs_list_dir(const char *path, fs_dir_fn fn, void *ctx)
{
    size_t plen = strlen(path);
    int count = 0;
    for (size_t i = 0; i < n_files; i++) {
        const char *nm = files[i].name;
        if (strlen(nm) > plen + 1 && strncmp(nm, path, plen) == 0 && nm[plen] == '\\' && !strchr(nm + plen + 1, '\\')) {
            fn(nm + plen + 1, files[i].size, ctx);
            count++;
        }
    }
    return count;
}
