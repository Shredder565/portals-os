/*
 * boot.c - the only part of Portals Core that talks to UEFI boot services.
 *
 * The firmware loads \EFI\BOOT\BOOTX64.EFI and calls efi_main. While the
 * firmware still runs the machine we collect everything the kernel needs:
 *   - every file under \PORTALS\APPS and \PORTALS\STARTUP.TXT (the RAM disk),
 *   - the GOP framebuffer (address, size, pixel layout),
 *   - the ACPI root pointer (RSDP),
 *   - the wall-clock time and the firmware name,
 *   - the memory map.
 * Then we call ExitBootServices. From that moment the firmware is gone
 * (except its runtime services) and the machine is ours: kmain() in main.c
 * sets up our own GDT, IDT, page tables, timer, keyboard and console.
 */
#include "core.h"

bootinfo_t boot;

static u8 kernel_stack[64 * 1024] __attribute__((aligned(16)));

/* An installed Portals is started from its EFI system partition, but its files are on a partition of their own:
 * \EFI\PortalsCore\CORE.CFG next to the kernel says which ("root=GUID", written by setup). */
static int hexval(u8 c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }
static void read_config(EFI_BOOT_SERVICES *bs, EFI_HANDLE dev)
{
    EFI_GUID fs_guid = SIMPLE_FS_GUID;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs;
    EFI_FILE_PROTOCOL *r, *f;
    u8 t[256];
    UINTN n = sizeof t - 1;
    if (EFI_ERROR(bs->HandleProtocol(dev, &fs_guid, (void **)&sfs)) || EFI_ERROR(sfs->OpenVolume(sfs, &r))) return;
    if (EFI_ERROR(r->Open(r, &f, (CHAR16 *)u"\\EFI\\PortalsCore\\CORE.CFG", EFI_FILE_MODE_READ, 0))) { r->Close(r); return; }
    if (EFI_ERROR(f->Read(f, &n, t))) n = 0;
    f->Close(f);
    r->Close(r);
    t[n] = 0;
    static const u8 at[16] = { 6, 4, 2, 0, 11, 9, 16, 14, 19, 21, 24, 26, 28, 30, 32, 34 };      /* where byte k of the GUID is in its text */
    for (UINTN i = 0; i + 41 <= n; i++) {
        if (memcmp(t + i, "root=", 5) || (i && t[i - 1] != '\n')) continue;
        u8 g[16];
        for (int k = 0; k < 16; k++) {
            int a = hexval(t[i + 5 + at[k]]), b = hexval(t[i + 6 + at[k]]);
            if (a < 0 || b < 0) return;
            g[k] = (u8)(a << 4 | b);
        }
        memcpy(storage_boot_guid, g, 16);
        storage_boot_guid_valid = storage_root_wanted = 1;
        return;
    }
}

static u64 days_from_civil(int y, int m, int d)   /* days since 1601-01-01 */
{
    y -= m <= 2;
    int era = y / 400;
    int yoe = y - era * 400;
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long long days1970 = (long long)era * 146097 + doe - 719468;
    return (u64)(days1970 + 134774);
}

static int guid_eq(const EFI_GUID *a, const EFI_GUID *b) { return memcmp(a, b, sizeof *a) == 0; }

static u32 mask_shift(u32 mask) { u32 s = 0; while (mask && !(mask & 1)) { mask >>= 1; s++; } return s; }

static void find_framebuffer(EFI_BOOT_SERVICES *bs)
{
    EFI_GUID gop_guid = GOP_GUID;
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
    if (EFI_ERROR(bs->LocateProtocol(&gop_guid, NULL, (void **)&gop)) || !gop || !gop->Mode) return;
    /* Set the mode that is on: a boot loader with display drivers of its own (GRUB's video_bochs, from the ISO's menu)
     * can have changed it behind the firmware's back, and what the firmware says about it would be wrong. */
    gop->SetMode(gop, gop->Mode->Mode);
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi = gop->Mode->Info;
    switch (mi->PixelFormat) {
    case PixelBlueGreenRedReserved8BitPerColor: boot.fb_rshift = 16; boot.fb_gshift = 8; boot.fb_bshift = 0; break;
    case PixelRedGreenBlueReserved8BitPerColor: boot.fb_rshift = 0; boot.fb_gshift = 8; boot.fb_bshift = 16; break;
    case PixelBitMask:
        boot.fb_rshift = mask_shift(mi->PixelInformation.Red);
        boot.fb_gshift = mask_shift(mi->PixelInformation.Green);
        boot.fb_bshift = mask_shift(mi->PixelInformation.Blue);
        break;
    default: return;                       /* PixelBltOnly: no linear framebuffer */
    }
    boot.fb_base = gop->Mode->FrameBufferBase;
    boot.fb_size = gop->Mode->FrameBufferSize;
    boot.fb_width = mi->HorizontalResolution;
    boot.fb_height = mi->VerticalResolution;
    boot.fb_stride = mi->PixelsPerScanLine;
}

static void find_acpi(EFI_SYSTEM_TABLE *st)
{
    EFI_GUID acpi20 = ACPI20_TABLE_GUID, acpi10 = ACPI10_TABLE_GUID;
    for (UINTN i = 0; i < st->NumberOfTableEntries; i++) {
        EFI_CONFIGURATION_TABLE *t = &st->ConfigurationTable[i];
        if (guid_eq(&t->VendorGuid, &acpi20)) { boot.rsdp = (u64)t->VendorTable; return; }
        if (guid_eq(&t->VendorGuid, &acpi10) && !boot.rsdp) boot.rsdp = (u64)t->VendorTable;
    }
}

static void read_clock(EFI_SYSTEM_TABLE *st)
{
    EFI_TIME t;
    if (!EFI_ERROR(st->RuntimeServices->GetTime(&t, NULL)) && t.Year >= 1601) {
        u64 days = days_from_civil(t.Year, t.Month, t.Day);
        boot.boot_filetime = ((days * 86400 + t.Hour * 3600 + t.Minute * 60 + t.Second) * 10000000ull) + t.Nanosecond / 100;
    } else boot.boot_filetime = 133000000000000000ull;    /* about 2022, if there is no clock */
}

/* Get the final memory map and leave boot services. The firmware may change
 * the map between our two calls (its own timer events allocate memory); then
 * ExitBootServices fails with EFI_INVALID_PARAMETER and we simply ask for the
 * map again, into the same buffer, and retry. */
static int exit_boot_services(EFI_HANDLE image, EFI_BOOT_SERVICES *bs)
{
    UINTN size = 0, key = 0, dsize = 0;
    UINT32 dver = 0;
    bs->GetMemoryMap(&size, NULL, &key, &dsize, &dver);
    size_t cap = size + 64 * (dsize ? dsize : 48);           /* room for the map to grow */
    void *buf;
    if (EFI_ERROR(bs->AllocatePool(EfiLoaderData, cap, &buf))) return -1;
    for (int attempt = 0; attempt < 8; attempt++) {
        size = cap;
        if (EFI_ERROR(bs->GetMemoryMap(&size, buf, &key, &dsize, &dver))) return -2;
        EFI_STATUS st = bs->ExitBootServices(image, key);
        if (st == EFI_SUCCESS) {
            boot.mmap = buf;
            boot.mmap_size = size;
            boot.desc_size = dsize;
            return attempt;
        }
        if (st != EFI_INVALID_PARAMETER) return -3;
    }
    return -4;
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st)
{
    EFI_BOOT_SERVICES *bs = st->BootServices;
    bs->SetWatchdogTimer(0, 0, 0, NULL);      /* the firmware would reset us after 5 minutes */
    EFI_PHYSICAL_ADDRESS ku = 0x7FFE0000;     /* KUSER_SHARED_DATA's twin page, if free (mm.c) */
    if (!EFI_ERROR(bs->AllocatePages(AllocateAddress, EfiLoaderData, 1, &ku))) boot.kuser_phys = ku;

    serial_init();
    find_framebuffer(bs);
    fb_init();                                  /* our console works from here on, before and after */
    print_banner();
    kprintf("[portals] UEFI firmware: %ls rev 0x%x\n", st->FirmwareVendor, st->FirmwareRevision);

    size_t n = utf16_to_utf8(st->FirmwareVendor, wcslen(st->FirmwareVendor), boot.fw_vendor, sizeof boot.fw_vendor - 1);
    boot.fw_vendor[n < sizeof boot.fw_vendor ? n : sizeof boot.fw_vendor - 1] = 0;
    boot.fw_revision = st->FirmwareRevision;
    boot.rt = st->RuntimeServices;
    EFI_GUID li_guid = LOADED_IMAGE_GUID;
    EFI_LOADED_IMAGE_PROTOCOL *li;
    if (!EFI_ERROR(bs->HandleProtocol(image, &li_guid, (void **)&li))) {
        boot.image_base = (u64)li->ImageBase;
        boot.image_size = li->ImageSize;
        /* The GPT partition we were started from: storage makes it C:. Its
         * hard-drive device path node (type 4, subtype 1, GPT signature type 2)
         * carries the partition GUID at offset 24. */
        EFI_GUID dp_guid = DEVICE_PATH_GUID;
        u8 *dp;
        if (!EFI_ERROR(bs->HandleProtocol(li->DeviceHandle, &dp_guid, (void **)&dp))) {
            for (int guard = 0; guard < 64 && dp[0] != 0x7F; guard++) {
                if (dp[0] == 3 && dp[1] == 5) boot.from_usb = 1;
                if (dp[0] == 4 && dp[1] == 1 && dp[41] == 2) {
                    memcpy(storage_boot_guid, dp + 24, 16);
                    storage_boot_guid_valid = 1;
                }
                u16 len = (u16)(dp[2] | dp[3] << 8);
                if (len < 4) break;
                dp += len;
            }
        }
    }
    find_acpi(st);
    read_clock(st);
    if (boot.image_base) read_config(bs, li->DeviceHandle);

    if (storage_root_wanted) kprintf("[portals] installed on this computer's disk: programs run from its partition\n");
    else if (ramdisk_load(image, bs) < 0) kprintf("[portals] cannot read the boot volume; programs are unavailable\n");
    else kprintf("[portals] RAM disk: %u files, %u KB copied from the boot volume\n",
                 (unsigned)ramdisk_count(), (unsigned)(ramdisk_bytes() / 1024));

    int r = exit_boot_services(image, bs);
    if (r < 0) {
        kprintf("[portals] ExitBootServices failed (%d); cannot continue\n", r);
        for (;;) __asm__ volatile("hlt");
    }
    /* Boot services are gone: no more firmware calls (except runtime services). */
    cli();
    kprintf("[portals] ExitBootServices ok (%s, memory map: %u entries)\n",
            r ? "after a retry" : "first try", (unsigned)(boot.mmap_size / boot.desc_size));
    call_on_stack((void *)kmain, NULL, kernel_stack + sizeof kernel_stack);
    for (;;) __asm__ volatile("hlt");
}
