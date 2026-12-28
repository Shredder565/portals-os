/*
 * power.c - the Win32 power API (user mode, inside portals.dll):
 *   kernel32: GetSystemPowerStatus, SetSystemPowerState, IsSystemResumeAutomatic
 *   powrprof: CallNtPowerInformation (SystemBatteryState, SystemPowerCapabilities,
 *             SystemExecutionState), SetSuspendState, GetPwrCapabilities,
 *             IsPwrSuspendAllowed, IsPwrHibernateAllowed, PowerGetActiveScheme
 *   ntdll:    NtPowerInformation
 * The numbers come from the ACPI driver (core/drivers/acpi/power_sys.c,
 * system calls 0x1D00..): battery, AC adapter, lid. WM_POWERBROADCAST
 * (PBT_APMPOWERSTATUSCHANGE) is posted by the kernel when they change.
 * Without the ACPI driver the calls fail and we answer like a desktop PC:
 * AC online, no battery.
 */
#include "../../../src/user/user.h"

typedef int BOOL;
typedef u32 DWORD, NTSTATUS;
USER_SYSCALL(NtPowerStatus, 0x1D00);
USER_SYSCALL(NtPowerBatteryState, 0x1D01);
USER_SYSCALL(NtPowerAction, 0x1D02);
USER_SYSCALL(NtPowerCaps, 0x1D03);

typedef struct { u8 ACLineStatus, BatteryFlag, BatteryLifePercent, SystemStatusFlag; DWORD BatteryLifeTime, BatteryFullLifeTime; } SYSTEM_POWER_STATUS;
typedef struct {
    u8 AcOnLine, BatteryPresent, Charging, Discharging, Spare1[3], Tag;
    DWORD MaxCapacity, RemainingCapacity, Rate, EstimatedTime, DefaultAlert1, DefaultAlert2;
} SYSTEM_BATTERY_STATE;

#define STATUS_SUCCESS            0
#define STATUS_BUFFER_TOO_SMALL   0xC0000023u
#define STATUS_INVALID_PARAMETER  0xC000000Du
#define STATUS_NOT_IMPLEMENTED    0xC0000002u

static void *zero(void *p, size_t n) { u8 *b = p; while (n--) *b++ = 0; return p; }

static BOOL WINAPI GetSystemPowerStatus(SYSTEM_POWER_STATUS *s)
{
    if (!s) { TEB_LAST_ERROR(teb()) = 87; return 0; }
    if ((u64)KCALL(NtPowerStatus, s) == 1) return 1;
    s->ACLineStatus = 1; s->BatteryFlag = 128; s->BatteryLifePercent = 255; s->SystemStatusFlag = 0;
    s->BatteryLifeTime = s->BatteryFullLifeTime = 0xFFFFFFFF;
    return 1;
}

static NTSTATUS WINAPI CallNtPowerInformation(int level, void *in, DWORD inlen, void *out, DWORD outlen)
{
    (void)in; (void)inlen;
    switch (level) {
    case 5: {                                                /* SystemBatteryState */
        if (!out || outlen < sizeof(SYSTEM_BATTERY_STATE)) return STATUS_BUFFER_TOO_SMALL;
        SYSTEM_BATTERY_STATE *b = out;
        if ((u64)KCALL(NtPowerBatteryState, b) != 0 || (b->AcOnLine > 1)) { zero(b, sizeof *b); b->AcOnLine = 1; b->EstimatedTime = 0xFFFFFFFF; }
        return STATUS_SUCCESS;
    }
    case 4: {                                                /* SystemPowerCapabilities */
        if (!out || outlen < 76) return STATUS_BUFFER_TOO_SMALL;
        zero(out, 76);
        KCALL(NtPowerCaps, out, 76);
        return STATUS_SUCCESS;
    }
    case 16:                                                 /* SystemExecutionState */
        if (!out || outlen < 4) return STATUS_BUFFER_TOO_SMALL;
        *(DWORD *)out = 0;
        return STATUS_SUCCESS;
    case 12: case 13:                                        /* SystemPowerInformation, ProcessorInformation: not yet */
        return STATUS_NOT_IMPLEMENTED;
    }
    return STATUS_INVALID_PARAMETER;
}

static NTSTATUS WINAPI NtPowerInformation(int level, void *in, DWORD inlen, void *out, DWORD outlen) { return CallNtPowerInformation(level, in, inlen, out, outlen); }
static u8 WINAPI SetSuspendState(u8 hibernate, u8 force, u8 nowake) { (void)hibernate; (void)force; (void)nowake; return (u64)KCALL(NtPowerAction, 1) == 1; }
static BOOL WINAPI SetSystemPowerState(BOOL suspend, BOOL force) { (void)suspend; (void)force; return (u64)KCALL(NtPowerAction, 1) == 1; }
static BOOL WINAPI IsSystemResumeAutomatic(void) { return 0; }
static u8 WINAPI GetPwrCapabilities(void *caps) { if (!caps) return 0; zero(caps, 76); KCALL(NtPowerCaps, caps, 76); return 1; }
static u8 WINAPI IsPwrSuspendAllowed(void) { return 1; }
static u8 WINAPI IsPwrHibernateAllowed(void) { return 0; }
static u8 WINAPI IsPwrShutdownAllowed(void) { return 1; }

#define E(n) { #n, (void *)n }
static const export_t k32_power_exports[] = { E(GetSystemPowerStatus), E(SetSystemPowerState), E(IsSystemResumeAutomatic), { NULL, NULL } };
USER_DLL(k32power, "kernel32.dll", k32_power_exports);
static const export_t nt_power_exports[] = { E(NtPowerInformation), { "ZwPowerInformation", (void *)NtPowerInformation }, { NULL, NULL } };
USER_DLL(ntpower, "ntdll.dll", nt_power_exports);
static const export_t powrprof_exports[] = {
    E(CallNtPowerInformation), E(SetSuspendState), E(GetPwrCapabilities), E(IsPwrSuspendAllowed), E(IsPwrHibernateAllowed), E(IsPwrShutdownAllowed),
    { NULL, NULL }
};
USER_DLL(powrprof, "powrprof.dll", powrprof_exports);
