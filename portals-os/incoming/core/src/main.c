/*
 * main.c - the kernel's main line and its tiny text shell.
 *
 * boot.c leaves boot services and calls kmain() on our own stack. kmain
 * brings up the machine in this order: CPU tables (GDT, TSS, IDT), memory
 * (page allocator, page tables, heap), ACPI, the timer, the keyboard. Then
 * it runs every line of \PORTALS\STARTUP.TXT as a shell command and reads
 * commands from the keyboard or the serial port.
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
    " Milestone 2: our own kernel (no firmware after boot) running small Windows\n"
    " console programs (x64, under 2 MB).\n"
    " WARNING: early development. Test in a virtual machine only.\n\n";

void print_banner(void)
{
    con_set_attr(0x0E);             /* yellow on the dark background */
    con_puts(banner);
    con_set_attr(0x07);
}

/* Power off or restart: our own ACPI code first, the firmware's runtime
 * services only if that did not work. */
void sys_reset(int shutdown)
{
    kprintf("[portals] %s...\n", shutdown ? "shutting down" : "restarting");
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
    kprintf("  %-24s %8llu bytes%s\n", name, size, size > MAX_APP_SIZE ? "  (over 2 MB, will not run)" : "");
    (*count)++;
}

static void cmd_help(void)
{
    con_puts("Commands:\n"
             "  dir                 list programs in \\PORTALS\\APPS\n"
             "  <name> [args]       run a program, e.g. \"hello\" or \"args.exe a b\"\n"
             "  run <name> [args]   same as above\n"
             "  echo <text>         print text\n"
             "  ver                 show the version\n"
             "  mem                 show free memory\n"
             "  cls                 clear the screen\n"
             "  reboot / shutdown   restart or power off\n"
             "  help                this list\n");
}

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
        kprintf("Memory: %llu MB free of %llu MB\n", (u64)mm_free_pages() * PAGE_SIZE >> 20,
                (u64)mm_total_pages() * PAGE_SIZE >> 20);
    }
    else if (!strcmp(cmd, "cls") || !strcmp(cmd, "clear")) con_clear();
    else if (!strcmp(cmd, "echo")) kprintf("%s\n", rest);
    else if (!strcmp(cmd, "reboot")) sys_reset(0);
    else if (!strcmp(cmd, "shutdown") || !strcmp(cmd, "poweroff")) sys_reset(1);
    else if (!strcmp(cmd, "run")) { if (*rest) run_program(rest); else con_puts("usage: run <name> [args]\n"); }
    else run_program(line);
}

static void run_startup(void)
{
    const rd_file *f = fs_find("\\PORTALS\\STARTUP.TXT");
    if (!f || !f->data) { con_puts("[portals] no \\PORTALS\\STARTUP.TXT, skipping startup programs\n"); return; }
    char *text = kmalloc(f->size + 1);
    if (!text) return;
    memcpy(text, f->data, f->size + 1);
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

void kmain(void)
{
    cpu_init();
    kprintf("[portals] CPU: own GDT, TSS and IDT loaded\n");
    mm_init();
    acpi_init();                    /* before the firmware's boot memory is reused */
    mm_release_boot_memory();
    timer_init();
    sti();
    kbd_init();

    kprintf("[portals] screen: %ux%u framebuffer console; %llu MB free memory\n",
            boot.fb_width, boot.fb_height, (u64)mm_free_pages() * PAGE_SIZE >> 20);
    run_startup();

    con_puts("\nType \"help\" for commands.\n");
    for (;;) {
        char line[256];
        con_puts("portals> ");
        con_readline(line, sizeof line);
        shell_exec(line);
    }
}
