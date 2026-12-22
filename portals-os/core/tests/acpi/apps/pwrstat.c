/* pwrstat.c - the Win32 power API on Portals: GetSystemPowerStatus and
 * CallNtPowerInformation(SystemBatteryState). Prints one RESULT line that
 * tests/acpi/acpi-test.py compares with what it set in the fake battery. */
#include <windows.h>
#include <stdio.h>

typedef struct {
    BOOLEAN AcOnLine, BatteryPresent, Charging, Discharging, Spare1[3]; BYTE Tag;
    ULONG MaxCapacity, RemainingCapacity, Rate, EstimatedTime, DefaultAlert1, DefaultAlert2;
} BATTERY_STATE;
typedef LONG (WINAPI *cnpi_fn)(int, PVOID, ULONG, PVOID, ULONG);

int main(void)
{
    SYSTEM_POWER_STATUS s;
    if (!GetSystemPowerStatus(&s)) { printf("RESULT pwrstat FAIL GetSystemPowerStatus %lu\n", GetLastError()); return 1; }
    printf("GetSystemPowerStatus: AC %u, flag 0x%02x, %u%%, life %ld s\n", s.ACLineStatus, s.BatteryFlag, s.BatteryLifePercent, (long)s.BatteryLifeTime);
    HMODULE h = LoadLibraryA("powrprof.dll");
    cnpi_fn cnpi = h ? (cnpi_fn)(void *)GetProcAddress(h, "CallNtPowerInformation") : NULL;
    if (!cnpi) { printf("RESULT pwrstat FAIL no CallNtPowerInformation\n"); return 1; }
    BATTERY_STATE b;
    LONG st = cnpi(5 /* SystemBatteryState */, NULL, 0, &b, sizeof b);
    if (st) { printf("RESULT pwrstat FAIL SystemBatteryState 0x%lx\n", st); return 1; }
    printf("SystemBatteryState: AC %u present %u charging %u discharging %u max %lu remaining %lu rate %ld est %ld\n", b.AcOnLine, b.BatteryPresent,
           b.Charging, b.Discharging, b.MaxCapacity, b.RemainingCapacity, (long)b.Rate, (long)b.EstimatedTime);
    char small[8];
    LONG st2 = cnpi(5, NULL, 0, small, sizeof small);
    printf("RESULT pwrstat OK ac=%u flag=%u pct=%u life=%ld present=%u chg=%u dis=%u max=%lu rem=%lu rate=%ld small=0x%lx\n", s.ACLineStatus, s.BatteryFlag,
           s.BatteryLifePercent, (long)s.BatteryLifeTime, b.BatteryPresent, b.Charging, b.Discharging, b.MaxCapacity, b.RemainingCapacity, (long)b.Rate, (unsigned long)st2);
    return 0;
}
