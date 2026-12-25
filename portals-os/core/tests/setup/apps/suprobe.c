/* suprobe.c low | rules - system call 0x1E70 used against its rules (tests/setup/setup-test.py "refuse"):
 * low: every call from a program without administrator rights; rules: wrong, missing and outdated plan numbers, disks that must
 * be refused. Nothing it asks for may be done. */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "../../../drivers/setup/setup_abi.h"
static su64 sys(su64 op, su64 arg, void *buf, su64 size)
{
    register su64 r10 __asm__("r10") = op, rdx __asm__("rdx") = arg, r8 __asm__("r8") = (su64)buf, r9 __asm__("r9") = size, rax __asm__("rax") = SETUP_SYS;
    __asm__ volatile("syscall" : "+r"(rax), "+r"(r10), "+r"(rdx), "+r"(r8), "+r"(r9) : : "rcx", "r11", "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5");
    return rax;
}
static su_info in; static su_disk d; static su_plan p; static su_step s;
static unsigned plan(int disk, int mode, su64 need) { memset(&p, 0, sizeof p); p.disk = disk; p.mode = mode; p.need = need; return (unsigned)sys(SU_PLAN, 0, &p, sizeof p); }
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "low")) {
        unsigned a = (unsigned)sys(SU_INFO, 0, &in, sizeof in), b = (unsigned)sys(SU_DISKS, 0, &d, sizeof d), c = plan(0, SUM_WHOLE, 0);
        unsigned e = (unsigned)sys(SU_FORMAT, 0, &s, sizeof s), f = (unsigned)sys(SU_COMMIT, 0, &s, sizeof s), g = (unsigned)sys(SU_HEAL, 0, NULL, 0);
        printf("SUPROBE low info=%u disks=%u plan=%u format=%u commit=%u heal=%u\n", a, b, c, e, f, g);
        return 0;
    }
    int lvm = -1, mbr = -1, stick = -1;
    for (int i = 0; i < 32 && !sys(SU_DISKS, i, &d, sizeof d); i++) {
        if (strstr(d.what, "LVM")) lvm = i;
        if (!strcmp(d.table, "MBR") && !(d.flags & SUD_RUNNING)) mbr = i;
        if (d.flags & SUD_RUNNING) stick = i;
    }
    unsigned r[7];
    r[1] = (unsigned)sys(SU_FORMAT, 0, &s, sizeof s);
    r[2] = plan(lvm, SUM_WHOLE, 0); r[3] = plan(mbr, SUM_FREE, 0); r[4] = plan(stick, SUM_WHOLE, 0);
    unsigned ok = plan(mbr, SUM_WHOLE, 0);
    s.id = p.id + 1; r[0] = (unsigned)sys(SU_FORMAT, 0, &s, sizeof s);
    su64 first = p.id;
    ok |= plan(mbr, SUM_WHOLE, 0);                            /* a new plan makes the old number worthless */
    s.id = first; r[5] = (unsigned)sys(SU_FORMAT, 0, &s, sizeof s);
    s.id = p.id;
    ok |= (unsigned)sys(SU_COMMIT, 0, &s, sizeof s) != 87;    /* the right number, but nothing has been formatted */
    sys(SU_ABORT, 0, NULL, 0);
    printf("SUPROBE rules badid=%u noplan=%u lvm=%u mbrfree=%u stick=%u twice=%u ok=%u\n", r[0], r[1], r[2], r[3], r[4], r[5], ok);
    return 0;
}
