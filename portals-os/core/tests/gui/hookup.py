#!/usr/bin/env python3
"""hookup.py CORE_DIR - apply the core-side integration of the GUI to a COPY of
core/ (used by tests/gui/run.sh on a scratch copy; never run it on the real
tree). Every change is a small, exact old -> new replacement; the same list
is in win32/gui/README.md ("Integration").

  1. kapi.h: three hooks the GUI needs (thread exit notification, shell
     commands, program start / power) - see README.md "What we need from kapi.h".
  2. process.c: accept GUI programs (subsystem 2); call the thread-exit hooks.
  3. keyboard.c: leave mouse bytes for the PS/2 mouse driver instead of
     dropping them; do not type into the text console while the desktop owns
     the screen.
  4. console.c / core.h: con_screen_released().
  5. main.c: shell commands registered by kernel modules ("desktop").
"""
import sys, os

root = sys.argv[1]

# Already part of core/src (integrated December 2026): nothing to do.
if ("kapi_process_start" in open(os.path.join(root, "src/process.c")).read()
        and "kapi_on_thread_exit" in open(os.path.join(root, "src/kapi.h")).read()):
    print("hookup: already in core/src")
    sys.exit(0)


def patch(rel, old, new, count=1, marker=None):
    p = os.path.join(root, rel)
    s = open(p).read()
    if new in s or (marker and marker in s):   # already in core/src (integrated)
        return
    if s.count(old) < 1:
        sys.exit("hookup: %s: text not found:\n%s" % (rel, old))
    s = s.replace(old, new, count)
    open(p, "w").write(s)


# 1. kapi.h
patch("src/kapi.h", "/* ---- system call extension (stable) -------------------------------------- */",
      """/* ---- hooks for the GUI (proposed for KAPI v1.1) --------------------------- */
/* Called in the ending thread, before its address space goes (thread context). */
#define KAPI_THREAD_EXIT_HOOK 1
typedef void (*kapi_thread_exit_fn)(u32 tid, u32 pid, int last_in_process);
int  kapi_on_thread_exit(kapi_thread_exit_fn fn);
/* A shell command implemented by a kernel module; fn runs in the shell's thread. */
#define KAPI_SHELL_COMMANDS 1
int  kapi_shell_command(const char *name, const char *help, void (*fn)(const char *args));
/* Start a program from \\PORTALS\\APPS ("name args"); returns its pid, 0 on failure. */
#define KAPI_PROCESS_START 1
u32  kapi_process_start(const char *cmdline);
/* Power off (shutdown = 1) or restart; returns only if both failed. */
void kapi_power(int shutdown);

/* ---- system call extension (stable) -------------------------------------- */""")

# 2. process.c
patch("src/process.c", "    if (is_exe && nt->oh.Subsystem != 3) {",
      "    if (is_exe && nt->oh.Subsystem != 3 && nt->oh.Subsystem != 2) {     /* console or GUI (win32/gui) */")
patch("src/process.c", "void process_thread_exited(thread_t *t)\n{\n    process_t *p = t->proc;",
      """static kapi_thread_exit_fn exit_hooks[8];
static int n_exit_hooks;
int kapi_on_thread_exit(kapi_thread_exit_fn fn)
{
    if (n_exit_hooks >= 8) return -1;
    exit_hooks[n_exit_hooks++] = fn;
    return 0;
}

u32 kapi_process_start(const char *cmdline)
{
    u32 err = 0;
    process_t *p = process_create(cmdline, NULL, 0, NULL, &err);
    if (!p) return 0;
    u32 pid = p->pid;
    kobj_unref(&p->h);
    return pid;
}

void process_thread_exited(thread_t *t)
{
    process_t *p = t->proc;""")
patch("src/process.c", """    spin_unlock_irqrestore(&proc_lock, f);
    if (!last) {                                       /* free this thread's stack and TEB */""",
      """    spin_unlock_irqrestore(&proc_lock, f);
    for (int i = 0; i < n_exit_hooks; i++) exit_hooks[i](t->tid, p->pid, last);   /* GUI: its windows go */
    if (!last) {                                       /* free this thread's stack and TEB */""")

# 3. keyboard.c
patch("src/keyboard.c", "    if (typed) con_input_push((u8)typed);",
      "    if (typed && !con_screen_released()) con_input_push((u8)typed);   /* the desktop has the keyboard */")
patch("src/keyboard.c", "        if (!(st & 0x20)) handle_scancode(sc);          /* bit 5 set = mouse byte: ignore */",
      "        if (st & 0x20) break;                           /* a mouse byte: the mouse driver (IRQ 12) reads it */\n        u8 sc = inb(KBD_DATA);\n        handle_scancode(sc);")
patch("src/keyboard.c", """        u8 st = inb(KBD_STATUS);
        u8 sc = inb(KBD_DATA);
        if (st & 0x20) break;""", """        u8 st = inb(KBD_STATUS);
        if (st & 0x20) break;""")

# 4. console.c / core.h
patch("src/console.c", "void con_release_screen(int release)",
      "int con_screen_released(void) { return fb_released; }\n\nvoid con_release_screen(int release)")
patch("src/core.h", "void con_input_push(u8 c);", "int  con_screen_released(void);              /* a GUI owns the screen (kapi.h con_release_screen) */\nvoid con_input_push(u8 c);")

# 5. main.c
patch("src/main.c", "static void cmd_help(void)", """static struct { const char *name, *help; void (*fn)(const char *); } ext_cmds[16];
static int n_ext_cmds;
int kapi_shell_command(const char *name, const char *help, void (*fn)(const char *args))
{
    if (n_ext_cmds >= 16) return -1;
    ext_cmds[n_ext_cmds].name = name; ext_cmds[n_ext_cmds].help = help; ext_cmds[n_ext_cmds].fn = fn;
    n_ext_cmds++;
    return 0;
}

void kapi_power(int shutdown) { sys_reset(shutdown); }

static void cmd_help(void)""")
patch("src/main.c", "    else run_program(line, 0);", """    else {
        for (int k = 0; k < n_ext_cmds; k++)
            if (!strcmp(cmd, ext_cmds[k].name)) { ext_cmds[k].fn(rest); return; }
        run_program(line, 0);
    }""", marker="ext_cmds[k].fn(rest); return; }")
# 6. msvcrt.c: what mingw's GUI start-up code (WinMainCRTStartup) calls
patch("src/user/msvcrt.c", "static int WINAPI crt__isatty(int fd) { return fd >= 0 && fd < 3; }",
      """static int WINAPI crt__isatty(int fd) { return fd >= 0 && fd < 3; }
static int WINAPI crt__ismbblead(unsigned c) { (void)c; return 0; }      /* single-byte code page: never a lead byte */
static int WINAPI crt__ismbbtrail(unsigned c) { (void)c; return 0; }""")
patch("src/user/msvcrt.c", "X(_initterm), X(_initterm_e), X(_invalid_parameter_noinfo), X(_isatty),",
      "X(_initterm), X(_initterm_e), X(_invalid_parameter_noinfo), X(_isatty), X(_ismbblead), X(_ismbbtrail),")

print("hookup: applied to", root)
