/*
 * ramdisk.c - the files Portals needs, copied into memory at boot.
 *
 * Portals has no disk driver of its own yet (that is a later milestone).
 * Before ExitBootServices, boot.c asks us to copy every file in
 * \PORTALS\APPS and \PORTALS\STARTUP.TXT from the boot volume through the
 * firmware's file system protocol. Files over the 2 MB program limit are
 * listed (so "dir" and the size check still work) but not copied.
 * After boot the files are read-only memory: fs_find() returns them.
 */
#include "core.h"

#define MAX_FILES 128
static rd_file files[MAX_FILES];
static size_t n_files, n_bytes;

static EFI_BOOT_SERVICES *bs;
static EFI_FILE_PROTOCOL *root;

size_t ramdisk_count(void) { return n_files; }
size_t ramdisk_bytes(void) { return n_bytes; }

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
    if (size <= MAX_APP_SIZE) {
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

int ramdisk_load(EFI_HANDLE image, EFI_BOOT_SERVICES *boot_services)
{
    EFI_GUID li_guid = LOADED_IMAGE_GUID, fs_guid = SIMPLE_FS_GUID;
    EFI_LOADED_IMAGE_PROTOCOL *li;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs;
    bs = boot_services;
    if (EFI_ERROR(bs->HandleProtocol(image, &li_guid, (void **)&li))) return -1;
    if (EFI_ERROR(bs->HandleProtocol(li->DeviceHandle, &fs_guid, (void **)&sfs))) return -1;
    if (EFI_ERROR(sfs->OpenVolume(sfs, &root))) return -1;

    load_dir((const CHAR16 *)u"\\PORTALS\\APPS", "\\PORTALS\\APPS");
    EFI_FILE_PROTOCOL *f = open_path((const CHAR16 *)u"\\PORTALS\\STARTUP.TXT");
    if (f) {
        EFI_GUID info_guid = FILE_INFO_GUID;
        u8 ibuf[512];
        UINTN isize = sizeof ibuf;
        if (!EFI_ERROR(f->GetInfo(f, &info_guid, &isize, ibuf)))
            add_file(f, "\\PORTALS\\STARTUP.TXT", ((EFI_FILE_INFO *)ibuf)->FileSize);
        f->Close(f);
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
