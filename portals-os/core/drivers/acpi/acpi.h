/*
 * acpi.h - the Portals ACPI subsystem on top of the AML interpreter (aml.h).
 *
 *   acpi_os.c    kernel services for the interpreter (memory, ports, PCI,
 *                its stack and lock, the FACS global lock), the table list
 *   acpi_ev.c    FADT, PM1 fixed events, GPE blocks, _Lxx/_Exx, Notify queue
 *   acpi_pci.c   _PRT interrupt routing (link devices, bridges)
 *   ec.c         embedded controller (ECDT / PNP0C09), _Qxx
 *   power.c      battery, AC adapter, lid, buttons, thermal zones; policy
 *   acpi.c       the driver: boot order, SCI interrupt, worker thread, shell
 *   power_sys.c  system calls for Win32 (GetSystemPowerStatus ...), "power"
 *
 * acpi_ev.c, acpi_pci.c, ec.c and power.c touch hardware only through the
 * aml_os_* functions, so tests/acpi runs them on the host against simulated
 * registers.
 */
#ifndef PORTALS_ACPI_H
#define PORTALS_ACPI_H
#include "aml.h"

/* ---- FADT ------------------------------------------------------------------------- */
typedef struct acpi_fadt {
    int valid;
    u16 sci_int;
    u32 smi_cmd; u8 acpi_enable, acpi_disable;
    u32 pm1a_evt, pm1b_evt, pm1a_cnt, pm1b_cnt, pm_tmr;
    u8  pm1_evt_len, pm1_cnt_len;
    u32 gpe0_blk, gpe1_blk;
    u8  gpe0_len, gpe1_len, gpe1_base;
    u32 flags;
    u64 facs, dsdt;
    u8  revision;
} acpi_fadt_t;
#define FADT_PWR_BUTTON   (1u << 4)      /* set: no fixed power button (a PNP0C0C device instead) */
#define FADT_SLP_BUTTON   (1u << 5)
#define FADT_HW_REDUCED   (1u << 20)
int acpi_parse_fadt(const u8 *facp, acpi_fadt_t *f);
extern acpi_fadt_t acpi_fadt;

/* ---- events (acpi_ev.c) ----------------------------------------------------------- */
#define ACPI_EV_POWER_BUTTON 1
#define ACPI_EV_SLEEP_BUTTON 2
#define ACPI_EV_GLOBAL_LOCK  3
#define ACPI_EV_RTC          4
int  acpi_ev_init(void);                 /* PM1/GPE registers off and cleared, methods found, ACPI mode on */
void acpi_ev_enable(void);               /* enable fixed events and every GPE with a method or handler */
/* Interrupt context: latch what is pending (and mask level GPEs). Returns 1 if anything was. */
int  acpi_ev_sci(void);
/* Thread context: run the methods/handlers of what acpi_ev_sci latched, then the queued Notifies. */
void acpi_ev_process(void);
int  acpi_ev_pending(void);
typedef void (*acpi_gpe_fn)(int gpe, void *ctx);          /* thread context */
int  acpi_gpe_install(int gpe, acpi_gpe_fn fn, void *ctx);   /* the EC's GPE */
typedef void (*acpi_fixed_fn)(int event);                 /* thread context */
void acpi_set_fixed_handler(acpi_fixed_fn fn);
/* Notify handlers: dev NULL = every device. Called from the worker thread, may use the interpreter. */
typedef void (*acpi_notify_fn)(aml_node *dev, u32 value, void *ctx);
int  acpi_notify_register(aml_node *dev, acpi_notify_fn fn, void *ctx);
typedef struct acpi_ev_stats { u32 sci, gpe[2], fixed, notifies, gpe_methods, dropped; int n_gpe, n_gpe_enabled; } acpi_ev_stats_t;
void acpi_ev_get_stats(acpi_ev_stats_t *s);
/* Sleep states: _Sx package, _PTS; then the PM1 control write. state 5 = soft off. */
int  acpi_sleep_prepare(int state, u16 *typa, u16 *typb);
void acpi_sleep_enter(u16 typa, u16 typb);
/* for S3 (sleep.c) */
u32  acpi_pm1_status(void);
void acpi_pm1_wake(u32 enable);          /* acknowledge everything, then only these PM1 events */
void acpi_gpe_wake(int gpe, int on);     /* acknowledge and enable (disable) one GPE */
int  acpi_gpe_status(int gpe);
void acpi_mode_on(void);                 /* SCI_EN, through the firmware if it is off */
int  acpi_set_wake_vector(u32 phys);     /* FACS; -1: there is none (acpi_os.c) */
int  acpi_s3_blocked(char *buf, size_t size);   /* 1: S3 is not possible, buf says why */

/* ---- PCI interrupt routing (acpi_pci.c) ---------------------------------------------- */
/* Fills gsi/level/active_low for bus:dev pin (1..4 = INTA..INTD) from _PRT. 0 ok. */
int  acpi_prt_lookup(u16 seg, u8 bus, u8 dev, u8 pin, u32 *gsi, int *level, int *active_low);
int  acpi_prt_count(void);
void acpi_pci_scan(void);                /* find the _PRTs (root bridges and bridges below) */
aml_node *acpi_pci_node(u16 seg, u8 bus, u8 dev, u8 fn);   /* the namespace device of a PCI function */

/* ---- embedded controller (ec.c) ------------------------------------------------------- */
int  ec_init_ecdt(const u8 *ecdt);       /* before _INI: the ECDT's ports */
int  ec_init_namespace(void);            /* PNP0C09 in the namespace (also completes an ECDT start) */
int  ec_present(void);
int  ec_read(u8 addr, u8 *v);
int  ec_write(u8 addr, u8 v);
int  ec_query(u8 *q);                    /* 0 and *q = the query number (0 = none) */
void ec_gpe(int gpe, void *ctx);         /* the EC's GPE handler: runs _Qxx */
typedef struct ec_stats { u32 reads, writes, queries, timeouts; u16 data_port, cmd_port; int gpe; char path[64]; } ec_stats_t;
void ec_get_stats(ec_stats_t *s);

/* ---- power devices (power.c) ----------------------------------------------------------- */
typedef struct acpi_battery {
    aml_node *dev;
    char name[8];
    int present;
    int power_unit_mw;                   /* 1: mW / mWh, 0: mA / mAh */
    u32 design_capacity, full_capacity, design_voltage, warn, low, cycle_count;
    u32 state;                           /* _BST: bit 0 discharging, 1 charging, 2 critical */
    u32 rate, remaining, voltage;        /* 0xFFFFFFFF = unknown */
    char model[32], serial[32], type[16], oem[32];
    int percent;                         /* 0..100, -1 unknown */
    int minutes_left;                    /* to empty (discharging) or to full (charging), -1 unknown */
    int extended;                        /* from _BIX */
} acpi_battery_t;
typedef struct acpi_thermal { aml_node *zone; char name[8]; int temp_dk, crit_dk, hot_dk, psv_dk; } acpi_thermal_t;   /* tenths of kelvin; 0 = none */
typedef struct acpi_power_state {
    int n_batteries, n_ac, n_lids, n_thermal, n_buttons;
    acpi_battery_t bat[4];
    int ac_online;                       /* 1 on, 0 off, -1 no adapter device */
    int lid_open;                        /* 1 open, 0 closed, -1 no lid */
    acpi_thermal_t tz[8];
    int percent;                         /* all batteries together, -1 none */
    int charging, discharging, critical;
    int minutes_left;
    u32 generation;                      /* changes whenever something visible changed */
    int display_off;                     /* lid closed / standby turned the screen off */
    int lid_action;                      /* POWER_LID_* */
    int standby;                         /* modern-standby-lite: display off, polling slowed */
} acpi_power_state_t;
#define POWER_LID_NOTHING     0
#define POWER_LID_DISPLAY_OFF 1
#define POWER_LID_SLEEP       2          /* S3; display off if that is not possible */
void power_scan(void);                   /* find the devices, read everything once */
int  power_refresh(void);                /* poll: 1 if something changed */
void power_get(acpi_power_state_t *out);
void power_notify(aml_node *dev, u32 value, void *ctx);   /* acpi_notify_fn */
void power_fixed_event(int event);
void power_set_lid_action(int action);
void power_standby(int enter);           /* display off + slow polling; any input or button leaves */
/* what power.c asks of its host (kernel: power_sys.c; tests: recorded) */
void power_os_changed(const acpi_power_state_t *s, int what);     /* POWER_CH_* */
void power_os_display(int on);
void power_os_shutdown(const char *why);
int  power_os_sleep(const char *why, u32 seconds);   /* S3 (seconds: RTC wake-up, 0 = none); 0: not possible, standby instead */
int  power_os_sleep_dry(void);
void power_os_sleep_wait(void);
void power_os_standby(void);
u32  power_os_sleep_count(void);
#define POWER_CH_STATUS  1               /* AC / battery: WM_POWERBROADCAST PBT_APMPOWERSTATUSCHANGE */
#define POWER_CH_LID     2
#define POWER_CH_THERMAL 4
#define POWER_CH_LOW     8               /* battery low/critical */

/* ---- tables (acpi_os.c) ------------------------------------------------------------------ */
int  acpi_tables_init(void);             /* RSDP -> XSDT/RSDT; returns the number of tables */
int  acpi_table_count(void);
const u8 *acpi_table_at(int i);
const u8 *acpi_table(const char *sig, int index);
const u8 *acpi_map_table(u64 phys);
void acpi_set_facs(u64 phys);

/* ---- the Win32 side and policy glue (power_sys.c) ---------------------------------------- */
void power_sys_init(void);               /* system calls, the "power" shell command */
void power_kick(void);                   /* wake the ACPI worker thread (acpi.c) */
void power_set_poll(u32 ms);
extern volatile int power_want_refresh, power_want_standby;   /* requests for the worker: standby 1 enter, 2 leave */

/* ---- for other drivers ------------------------------------------------------------------ */
AML_API int acpi_ready(void);            /* the namespace is loaded and initialised */
/* the tray / GUI: 1 if there is a battery; percent 0..100, charging, ac */
int acpi_power_tray(int *percent, int *charging, int *ac_online);

#endif
