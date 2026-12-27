/*
 * main.c - the kernel's main line and its tiny text shell.
 *
 * boot.c leaves boot services and calls kmain() on our own stack. kmain
 * brings up the machine in this order: CPU tables (GDT, TSS, IDT, SYSCALL),
 * memory (page allocator, page tables, heap), ACPI, the timer, the
 * scheduler, the other CPUs, PCI, the keyboard and the drivers. Then the
 * boot code becomes CPU 0's idle thread and the shell runs as a kernel
 * thread: it runs every line of \PORTALS\STARTUP.TXT, then reads commands
 * from the keyboard or the serial port. Programs run as processes in ring 3;
 * the shell waits for a foreground program (Ctrl+C ends it) or lets it run
 * in the background ("start").
 */
#include "core.h"

static const char *banner =
    "\n"
    "  ____            _        _\n"
    " |  _ \\ ___  _ __| |_ __ _| |___\n"
    " | |_) / _ \\| '__| __/ _` | / __|\n"
    " |  __/ (_) | |  | || (_| | \\__ \\\n"
    " |_|   \\___/|_|   \\__\\__,_|_|___/   Core " PORTALS_VERSION "\n"
    "\n"
    " Milestone 3: our own kernel; Windows programs (x64)\n"
    " run as processes in user mode, with threads and exceptions.\n"
    " WARNING: early development. Test in a virtual machine only.\n\n";

void print_banner(void)
{
    con_set_attr(0x0E);             /* yellow on the dark background */
    con_puts(banner);
    con_set_attr(0x07);
}

/* Power off or restart: our own ACPI code first, the firmware's runtime
 * services only if that did not work. */
int vfs_sync(void) __attribute__((weak));        /* core/fs: write everything out first */
void acpi_enter_s5(void) __attribute__((weak));  /* drivers/acpi: \_PTS(5), \_S5 from the AML namespace, PM1 control */

void sys_reset(int shutdown)
{
    kprintf("[portals] %s...\n", shutdown ? "shutting down" : "restarting");
    cm_shutdown();                               /* the registry's changes first */
    if (vfs_sync) vfs_sync();
    if (shutdown && acpi_enter_s5) acpi_enter_s5();   /* returns only if the machine is still on */
    if (shutdown) acpi_poweroff(); else acpi_reboot();
    kprintf("[portals] ACPI %s did not work; asking the UEFI firmware\n", shutdown ? "power off" : "restart");
    cli();
    boot.rt->ResetSystem(shutdown ? EfiResetShutdown : EfiResetCold, EFI_SUCCESS, 0, NULL);
    kprintf("[portals] the machine is still on; you can switch it off now.\n");
    for (;;) __asm__ volatile("cli; hlt");
}

static void dir_entry(const char *name, u64 size, void *ctx)
{
    int *count = ctx;
    size_t n = strlen(name);
    if (n < 4 || stricmp_(name + n - 4, ".exe") != 0) return;
    kprintf("  %-24s %8llu bytes%s\n", name, size, size > RAMDISK_MAX_FILE ? "  (not in the RAM disk)" : "");
    (*count)++;
}

static struct { const char *name, *help; void (*fn)(const char *); } ext_cmds[40];
static int n_ext_cmds;
int kapi_shell_command(const char *name, const char *help, void (*fn)(const char *args))
{
    if (n_ext_cmds >= 40) return -1;
    ext_cmds[n_ext_cmds].name = name; ext_cmds[n_ext_cmds].help = help; ext_cmds[n_ext_cmds].fn = fn;
    n_ext_cmds++;
    return 0;
}

void kapi_power(int shutdown) { sys_reset(shutdown); }

static void cmd_help(void)
{
    con_puts("Commands:\n"
             "  dir [path]          list a folder (the current one; without disks: \\PORTALS\\APPS)\n"
             "  cd [path]           show or change the current folder (also \"D:\")\n"
             "  type <file>         show a text file\n"
             "  copy <from> <to>    copy a file\n"
             "  del <file>          delete a file\n"
             "  mkdir / rmdir <dir> make or remove a folder\n"
             "  drives              list the drives (C: is the boot partition)\n"
             "  <name> [args]       run a program, e.g. \"hello\" or \"args.exe a b\"\n"
             "  run <name> [args]   same as above\n"
             "  start <name> [args] run a program in the background\n"
             "  set NAME=VALUE      an environment variable for the programs started here\n"
             "  ps                  list running programs\n"
             "  kill <pid>          end a program\n"
             "  Ctrl+C              end the program running in the foreground\n"
             "  echo <text>         print text\n"
             "  ver                 show the version\n"
             "  mem                 show free memory\n"
             "  cls                 clear the screen\n"
             "  net                 network status (also: ping, nslookup, wget, echod)\n"
             "  reboot / shutdown   restart or power off\n"
             "  help                this list\n");
}

static void run_program(const char *cmdline, int background);
void shell_setenv(const char *nv);                        /* process.c */
int net_shell(const char *cmd, const char *args) __attribute__((weak));   /* drivers/net */
int winfile_shell(const char *cmd, const char *args) __attribute__((weak));   /* fs/win32: dir, cd, type, copy... */

/* Run one shell command line. */
static void shell_exec(char *line)
{
    while (*line == ' ' || *line == '\t') line++;
    size_t n = strlen(line);
    while (n && (line[n - 1] == ' ' || line[n - 1] == '\t' || line[n - 1] == '\r')) line[--n] = 0;
    if (!n || line[0] == '#') return;

    char cmd[16];
    int i = 0;
    while (line[i] && line[i] != ' ' && i < 15) { cmd[i] = (char)tolower_((u8)line[i]); i++; }
    cmd[i] = 0;
    const char *rest = line + i;
    while (*rest == ' ') rest++;

    if (winfile_shell && winfile_shell(cmd, rest)) return;     /* files on the disks (it leaves "dir" to us without one) */
    if (!strcmp(cmd, "help") || !strcmp(cmd, "?")) cmd_help();
    else if (!strcmp(cmd, "ver")) {
        kprintf("Portals Core %s (milestone %d), booted from UEFI firmware: %s rev 0x%x, up %llu s\n",
                PORTALS_VERSION, PORTALS_MILESTONE, boot.fw_vendor, boot.fw_revision, tick_ms() / 1000);
    }
    else if (!strcmp(cmd, "dir") || !strcmp(cmd, "ls")) {
        int count = 0;
        con_puts("Programs in \\PORTALS\\APPS:\n");
        if (fs_list_dir("\\PORTALS\\APPS", dir_entry, &count) < 0) con_puts("  (folder not found)\n");
        else kprintf("  %d program(s)\n", count);
    }
    else if (!strcmp(cmd, "mem")) {
        kprintf("Memory: %llu MB free of %llu MB (%llu KB free)\n", (u64)mm_free_pages() * PAGE_SIZE >> 20,
                (u64)mm_total_pages() * PAGE_SIZE >> 20, (u64)mm_free_pages() * 4);
    }
    else if (!strcmp(cmd, "cls") || !strcmp(cmd, "clear")) con_clear();
    else if (!strcmp(cmd, "echo")) kprintf("%s\n", rest);
    else if (!strcmp(cmd, "set")) shell_setenv(rest);
    else if (!strcmp(cmd, "reboot")) sys_reset(0);
    else if (!strcmp(cmd, "shutdown") || !strcmp(cmd, "poweroff")) sys_reset(1);
    else if (!strcmp(cmd, "run")) { if (*rest) run_program(rest, 0); else con_puts("usage: run <name> [args]\n"); }
    else if (!strcmp(cmd, "start")) { if (*rest) run_program(rest, 1); else con_puts("usage: start <name> [args]\n"); }
    else if (!strcmp(cmd, "ps")) process_list();
    else if (!strcmp(cmd, "kill")) {
        process_t *p = process_by_pid((u32)strtol(rest, NULL, 10));
        if (!p) kprintf("kill: no process %s\n", rest);
        else {
            process_terminate(p, 1);
            kobj *o = &p->h;
            kwait_multiple(&o, 1, 0, 5000);                /* until it is gone (its threads may be busy) */
            kobj_unref(o);
        }
    }
    else {
        for (int k = 0; k < n_ext_cmds; k++)
            if (!strcmp(cmd, ext_cmds[k].name)) { ext_cmds[k].fn(rest); return; }
        if (net_shell && net_shell(cmd, rest)) return;
        run_program(line, 0);
    }
}

/* Run a program: in the foreground (wait; Ctrl+C ends it) or the background. */
void shell_run_token(const char *cmdline, int background, struct token *tok)
{
    u32 err;
    process_t *p = process_create_ex(cmdline, NULL, 0, NULL, &err, tok);
    if (!p) { if (err == 740) kprintf("[portals] the program needs an administrator (elevation required)\n"); return; }
    if (background) {
        kprintf("[portals] started %s (process %u)\n", p->name, p->pid);
        kobj_unref(&p->h);
        return;
    }
    kevent_reset(&con_ctrl_c);
    kobj *objs[2] = { &p->h, (kobj *)&con_ctrl_c };
    for (;;) {
        u32 r = kwait_multiple(objs, 2, 0, KWAIT_INFINITE);
        if (r == WAIT_OBJECT_0) break;
        kprintf("^C\n");
        process_ctrl_event(p, 0);                          /* its handlers, or the end with STATUS_CONTROL_C_EXIT */
    }
    con_raw = 0;
    kobj_unref(&p->h);
}
static void run_program(const char *cmdline, int background) { shell_run_token(cmdline, background, NULL); }

static void run_startup(void)
{
    const rd_file *f = fs_find("\\PORTALS\\STARTUP.TXT");
    char *text = NULL;
    volume_t *v = f && f->data ? NULL : fs_volume('C');            /* installed: it is on C:, not in the RAM disk */
    void *h;
    if (v && v->fs->open(v->vol, "PORTALS\\STARTUP.TXT", FS_O_READ, &h) == 0) {
        u64 n = v->fs->size(h);
        if (n < 65536 && (text = kzalloc(n + 1)) && v->fs->read(h, 0, text, n) != (s64)n) { kfree(text); text = NULL; }
        v->fs->close(h);
    } else if (f && f->data && (text = kmalloc(f->size + 1))) memcpy(text, f->data, f->size + 1);
    if (!text) { con_puts("[portals] no \\PORTALS\\STARTUP.TXT, skipping startup programs\n"); return; }
    char *p = text;
    if ((u8)p[0] == 0xEF && (u8)p[1] == 0xBB && (u8)p[2] == 0xBF) p += 3;   /* UTF-8 BOM */
    while (*p) {
        char *line = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        char *t = line;
        while (*t == ' ' || *t == '\t') t++;
        if (*t && *t != '#' && *t != '\r') kprintf("portals> %s\n", t);
        shell_exec(line);
    }
    kfree(text);
}

void se_console_gate(void);
void live_init(void) __attribute__((weak));               /* drivers/setup */
static void shell_thread(void *arg)
{
    (void)arg;
    /* drivers may wait for their devices' interrupts: they start in thread context */
    drivers_init();
    if (live_init) live_init();     /* from a CD: C: in memory */
    fs_automount();
    /* a USB stick is found by the "usb" thread, after the drivers have started */
    for (int i = 0; i < 200 && boot.from_usb && storage_boot_guid_valid && !fs_volume('C'); i++) sleep_ms(50);
    if (storage_root_wanted && !fs_volume('C'))
        kprintf("\n[portals] THE PARTITION PORTALS IS INSTALLED ON WAS NOT FOUND. Was the disk removed or changed?\n"
                "[portals] Start from the installation stick and choose \"Repair start-up\". Nothing is written to other partitions.\n\n");
    cm_boot();                      /* the registry: hives from C:\PORTALS\CONFIG */
    se_boot();                      /* accounts, the logon session, the service control manager */
    kprintf("[portals] screen: %ux%u framebuffer console; %llu MB free memory; %d CPU(s)\n",
            boot.fb_width, boot.fb_height, (u64)mm_free_pages() * PAGE_SIZE >> 20, n_cpus);
    run_startup();
    con_puts("\nType \"help\" for commands.\n");
    for (;;) {
        char line[256];
        se_console_gate();              /* "secure_console on": an administrator signs in first */
        con_puts("portals> ");
        if (con_readline(line, sizeof line) < 0) continue;
        shell_exec(line);
    }
}

void smp_init(void);
void sched_idle_forever(void) __attribute__((noreturn));

void kmain(void)
{
    cpu_init();
    kprintf("[portals] CPU: own GDT, TSS and IDT loaded; SYSCALL/SYSRET ready\n");
    mm_init();
    acpi_init();                    /* before the firmware's boot memory is reused */
    mm_release_boot_memory();
    timer_init();
    sched_init();
    sti();
    smp_init();
    kuser_init();                   /* KUSER_SHARED_DATA: versions, CPUs, clocks */
    pci_init();
    kbd_init();
    kthread_create("shell", shell_thread, NULL);
    sched_idle_forever();
}
