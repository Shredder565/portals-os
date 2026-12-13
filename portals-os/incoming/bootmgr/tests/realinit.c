/*
 * realinit.c - /init of the tiny initramfs used with a real Linux kernel in
 * the QEMU test (REAL_KERNEL=... bootmgr/test.sh): prints the kernel command
 * line the boot manager passed and powers off. Built static for the host.
 */
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <unistd.h>

int main(void)
{
    char buf[4096];
    int n = 0;
    mount("proc", "/proc", "proc", 0, 0);
    int fd = open("/proc/cmdline", O_RDONLY);
    if (fd >= 0) { n = (int)read(fd, buf, sizeof buf - 1); close(fd); }
    if (n < 0) n = 0;
    buf[n] = 0;
    if (n && buf[n - 1] == '\n') buf[n - 1] = 0;
    printf("\nPORTALS-INIT cmdline=[%s]\n", buf);
    printf("PORTALS-INIT initramfs from the boot manager is running\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
