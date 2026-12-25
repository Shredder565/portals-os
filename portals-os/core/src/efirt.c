/*
 * efirt.c - UEFI runtime services after ExitBootServices: reading and writing
 * the firmware's variables (boot entries), for the setup program.
 *
 * The firmware's runtime code runs where it always was: we never call
 * SetVirtualAddressMap, so it uses physical addresses, and the kernel's identity
 * map (every address space has it) is exactly that. It must cover all runtime
 * regions the memory map lists (code, data, the flash chip's registers); on a
 * machine where one lies above the identity map we say "not possible" and the
 * caller falls back to \EFI\BOOT\BOOTX64.EFI. One call at a time, as the UEFI
 * specification asks; interrupts stay on (it allows that).
 */
#include "core.h"

static kevent_t lock;
static int state;                                           /* 0 not looked yet, 1 yes, -1 no */

int efirt_ready(void)
{
    if (state) return state > 0;
    int ok = boot.rt && (u64)boot.rt < user_min, n = 0;
    for (u64 o = 0; ok && boot.mmap && o + boot.desc_size <= boot.mmap_size; o += boot.desc_size) {
        const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)((const u8 *)boot.mmap + o);
        if (!(d->Attribute & (1ull << 63))) continue;       /* EFI_MEMORY_RUNTIME */
        n++;
        if (d->PhysicalStart + d->NumberOfPages * PAGE_SIZE > user_min) ok = 0;
    }
    if (!n) ok = 0;
    kevent_init(&lock, 0, 1);
    state = ok ? 1 : -1;
    kprintf("[portals] UEFI variables: %s (%d runtime regions)\n", ok ? "available" : "not available on this machine", n);
    return ok;
}

static int name16(const char *s, CHAR16 *o) { int i = 0; for (; s[i] && i < 63; i++) o[i] = (u8)s[i]; o[i] = 0; return i; }

u64 efi_var_get(const char *name, const u8 guid[16], void *buf, u32 *size, u32 *attr)
{
    if (!efirt_ready()) return EFI_UNSUPPORTED;
    CHAR16 n[64];
    EFI_GUID g;
    UINTN sz = *size;
    UINT32 a = 0;
    name16(name, n);
    memcpy(&g, guid, 16);
    if (kevent_wait(&lock, KWAIT_INFINITE)) return EFI_UNSUPPORTED;
    EFI_STATUS st = boot.rt->GetVariable(n, &g, &a, &sz, buf);
    kevent_set(&lock);
    *size = (u32)sz;
    if (attr) *attr = a;
    return st;
}
u64 efi_var_set(const char *name, const u8 guid[16], const void *buf, u32 size, u32 attr)
{
    if (!efirt_ready()) return EFI_UNSUPPORTED;
    CHAR16 n[64];
    EFI_GUID g;
    name16(name, n);
    memcpy(&g, guid, 16);
    if (kevent_wait(&lock, KWAIT_INFINITE)) return EFI_UNSUPPORTED;
    EFI_STATUS st = boot.rt->SetVariable(n, &g, attr, size, (void *)buf);
    kevent_set(&lock);
    return st;
}
