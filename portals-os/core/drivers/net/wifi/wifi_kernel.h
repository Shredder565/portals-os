/*
 * wifi_kernel.h - for Wi-Fi drivers and for the rest of the kernel.
 */
#ifndef PORTALS_WIFI_KERNEL_H
#define PORTALS_WIFI_KERNEL_H
struct wifi_dev;
/* A driver that found its card (PCI probe) registers it; start() runs later,
 * in the wifi thread, once C: is mounted (firmware files), and returns the
 * attached device or NULL. */
void wifi_kernel_add_adapter(const char *desc, struct wifi_dev *(*start)(void *arg), void *arg);
void wifi_kernel_wake(void);          /* interrupt handlers: let the wifi thread run now */
/* For the desktop's tray (declare it weak, like acpi_power_tray): returns 0
 * if there is no Wi-Fi adapter; state 0 disconnected .. 6 connected (wlan_abi.h),
 * signal 0..100, the network's name. */
int wifi_tray_status(int *state, int *signal_percent, char *ssid, int max);
#endif
