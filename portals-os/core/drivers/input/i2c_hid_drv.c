/*
 * i2c_hid_drv.c - the kernel side of HID over I2C: every PNP0C50 device of
 * the ACPI namespace whose I2C controller we drive gets a thread that brings
 * it up (i2c_hid.c) and then reads its input reports:
 *
 *   by interrupt  when _CRS has an Interrupt() resource (an I/O APIC input):
 *                 the line is level-triggered and stays active until the
 *                 report has been read over I2C, which an interrupt handler
 *                 cannot do, so the input is programmed edge-triggered; the
 *                 thread then reads until the device has nothing left. A slow
 *                 poll (100 ms) catches an edge that was missed.
 *   by polling    when the device signals through a GPIO pin (GpioInt, the
 *                 usual case on Intel laptops - there is no GPIO controller
 *                 driver yet): every 8 ms while fingers are on the pad, every
 *                 40 ms after a second without reports.
 *
 * Input events go to the kernel's input queue like those of the PS/2 and USB
 * mice. Shell: "touchpad" shows the devices and their counters.
 * QEMU cannot emulate any of this; tests/input runs the protocol, the
 * controller driver and the gestures on the host.
 */
#define HIDPARSE_IMPL
#include "i2c_hid.h"
#include "acpi/aml.h"

int acpi_ready(void) __attribute__((weak));

#define MAX_DEV 4
typedef struct {
    i2c_hid h;
    i2c_hid_acpi_dev a;
    i2c_bus *bus;
    kevent_t ev;
    int vector, state;                      /* state: 0 starting, 1 running, -1 failed */
    int err;
    volatile u32 irqs;
} hdev;
static hdev devs[MAX_DEV];
static int n_devs;

static void emit(void *ctx, const input_event_t *e) { (void)ctx; input_push(e); }

static void irq(int vector, void *ctx)
{
    (void)vector;
    hdev *d = ctx;
    d->irqs++;
    kevent_set(&d->ev);
}

static void dev_thread(void *arg)
{
    hdev *d = arg;
    int e = -1;
    for (int tries = 0; tries < 3 && e; tries++) {            /* some pads need a moment after power-up (_PS0) */
        e = i2c_hid_start(&d->h, d->bus, d->a.addr, d->a.desc_reg, emit, d);
        if (e) sleep_ms(200);
    }
    if (e) {
        d->state = -1; d->err = e;
        klog("i2c-hid", "%s at 0x%02x on %s: did not start (error %d)\n", d->a.path, d->a.addr, d->bus->name, e);
        return;
    }
    i2c_hid *h = &d->h;
    if (d->a.irq_gsi >= 0) d->vector = irq_register_gsi((u32)d->a.irq_gsi, 0, d->a.irq_low, irq, d);
    klog("i2c-hid", "%s (%s) at 0x%02x on %s: HID %04x:%04x, report descriptor %u bytes, input reports up to %u bytes, %s\n", d->a.path, d->a.hid,
         d->a.addr, d->bus->name, h->hd.wVendorID, h->hd.wProductID, h->hd.wReportDescLength, h->hd.wMaxInputLength,
         d->vector > 0 ? "interrupt driven" : d->a.gpio_pin >= 0 ? "polled (its interrupt is a GPIO pin)" : "polled");
    if (h->kind == I2C_HID_PTP)
        klog("i2c-hid", "%s: precision touchpad, %d contacts (%d per report), %d.%d x %d.%d mm, input mode %d%s\n", d->a.path, h->ptp->max_contacts, h->ptp->nslots,
             h->ptp->size_x_um / 1000, h->ptp->size_x_um / 100 % 10, h->ptp->size_y_um / 1000, h->ptp->size_y_um / 100 % 10, h->input_mode,
             h->input_mode == 3 ? "" : " (it stayed a mouse)");
    else klog("i2c-hid", "%s: HID mouse\n", d->a.path);
    d->state = 1;
    u64 last_report = 0;
    int errors = 0;
    for (;;) {
        u64 now = tick_ms();
        u64 wait = d->vector > 0 ? 100 : (now - last_report < 1000 ? 8 : 40);
        kevent_wait(&d->ev, wait);
        for (int i = 0; i < 16; i++) {
            int r = i2c_hid_poll(h, tick_ms());
            if (r < 0) { if (++errors > 50) { klog("i2c-hid", "%s: too many bus errors, giving up\n", d->a.path); d->state = -1; return; } sleep_ms(20); break; }
            errors = 0;
            if (r == 0) break;
            last_report = tick_ms();
        }
    }
}

static void cmd_touchpad(const char *args)
{
    (void)args;
    for (int i = 0; i < n_devs; i++) {
        hdev *d = &devs[i];
        i2c_hid *h = &d->h;
        kprintf("%s (%s): address 0x%02x on %s, %s\n", d->a.path, d->a.hid, d->a.addr, d->bus->name,
                d->state == 1 ? (h->kind == I2C_HID_PTP ? "precision touchpad" : "mouse") : d->state < 0 ? "failed" : "starting");
        if (d->state != 1) { if (d->state < 0) kprintf("  error %d\n", d->err); continue; }
        kprintf("  %u reports, %u empty reads, %u errors, %u interrupts (%s)\n", h->n_reports, h->n_empty, h->n_errors, d->irqs, d->vector > 0 ? "interrupt driven" : "polled");
        if (h->kind == I2C_HID_PTP)
            kprintf("  %u frames, %u taps, %u two-finger taps, %u scroll steps, %u palms ignored; %d fingers down\n", h->ptp->n_frames, h->ptp->n_taps,
                    h->ptp->n_rtaps, h->ptp->n_scrolls, h->ptp->n_palm, h->ptp->nfingers);
    }
    if (!n_devs) kprintf("no HID over I2C devices\n");
}

static int i2c_hid_init(void)
{
    if (!acpi_ready || !acpi_ready() || !i2c_count) return 0;
    i2c_hid_acpi_dev found[MAX_DEV];
    int n = i2c_hid_acpi_find(found, MAX_DEV);
    for (int i = 0; i < n; i++) {
        i2c_bus *bus = i2c_find_acpi(found[i].bus_node);
        if (!bus) { klog("i2c-hid", "%s: its I2C controller %s has no driver\n", found[i].path, found[i].bus_path); continue; }
        hdev *d = &devs[n_devs++];
        d->a = found[i]; d->bus = bus;
        kevent_init(&d->ev, 0, 0);
        kthread_create("i2c-hid", dev_thread, d);
    }
    if (n_devs) kapi_shell_command("touchpad", "touchpad  HID over I2C touchpads and their counters", cmd_touchpad);
    return 0;
}

static driver_t i2c_hid_driver = { "i2c-hid", i2c_hid_init, NULL };
KAPI_DRIVER(i2c_hid_driver);
