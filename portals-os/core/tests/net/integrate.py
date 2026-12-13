#!/usr/bin/env python3
"""integrate.py DIR - apply the network hookup to a COPY of core/ in DIR.

These are exactly the edits Portals Core needs outside core/drivers/net,
core/net and core/tests/net (build.sh already compiles core/drivers/net,
whose netstack.c pulls in core/net). Every edit is "old text -> new text"
and must match exactly once. All hooks are weak: if the network group is
left out of a build, the core still links and runs.
"""
import pathlib, sys

WEAK_SHELL = "int net_shell(const char *cmd, const char *args) __attribute__((weak));   /* drivers/net */\n"
EDITS = [
    # 1. shell: network commands (net, ping, nslookup, wget, echod, nettest)
    ("src/main.c", "static void run_program(const char *cmdline, int background);\n",
     "static void run_program(const char *cmdline, int background);\n" + WEAK_SHELL),
    ("src/main.c", "    else run_program(line, 0);\n}",
     "    else if (net_shell && net_shell(cmd, rest)) ;\n    else run_program(line, 0);\n}"),
    ("src/main.c", '             "  reboot / shutdown   restart or power off\\n"',
     '             "  net                 network status (also: ping, nslookup, wget, echod)\\n"\n'
     '             "  reboot / shutdown   restart or power off\\n"'),
    # 2. a finished process: close the sockets it left open
    ("src/process.c", "void process_thread_exited(thread_t *t)\n{",
     "void net_process_exit(u32 pid) __attribute__((weak));      /* drivers/net */\n\n"
     "void process_thread_exited(thread_t *t)\n{"),
    ("src/process.c", "    handles_close_all(p);\n    as_switch(kernel_pml4);",
     "    handles_close_all(p);\n    if (net_process_exit) net_process_exit(p->pid);\n    as_switch(kernel_pml4);"),
    # 3. the loader: ws2_32/wsock32 imports by ordinal (Microsoft's ws2_32.lib)
    ("src/user/ntdll.c", "            if (lookup[i] >> 63) fname = (const char *)(uintptr_t)(lookup[i] & 0xFFFF);\n",
     "            if (lookup[i] >> 63) {\n"
     "                fname = (const char *)(uintptr_t)(lookup[i] & 0xFFFF);\n"
     "                const char *byname = dll && ws2_32_ordinal_name && (!strcmp(dll->name, \"ws2_32.dll\") ||\n"
     "                                     !strcmp(dll->name, \"wsock32.dll\")) ? ws2_32_ordinal_name((u16)lookup[i]) : NULL;\n"
     "                if (byname) addr = find_export(dll, byname);\n"
     "            }\n"),
    ("src/user/user.h", "const dll_t *find_dll(const char *name);\n",
     "const dll_t *find_dll(const char *name);\n"
     "const char *ws2_32_ordinal_name(u16 ordinal) __attribute__((weak));   /* core/net/ws2_32.c */\n"),
    # 4. test programs may use Winsock
    ("build.sh", '        *)     "$CC" -O2 -s -o "$OUT/apps/$name.exe" "$src" ;;',
     '        *)     "$CC" -O2 -s -o "$OUT/apps/$name.exe" "$src" -lws2_32 ;;'),
]
NEW_FILES = {
    # 5. ws2_32.dll joins portals.dll (build.sh links every core/win32/*/user/*.c into it)
    "win32/ws2_32/user/ws2_32.c": '/* Winsock for programs: the code lives in core/net/ws2_32.c. */\n#include "../../../net/ws2_32.c"\n',
}


def main():
    root = pathlib.Path(sys.argv[1])
    for path, old, new in EDITS:
        f = root / path
        text = f.read_text()
        if text.count(old) != 1:
            sys.exit("integrate.py: %s: expected text found %d times:\n%s" % (path, text.count(old), old))
        f.write_text(text.replace(old, new))
    for path, text in NEW_FILES.items():
        (root / path).parent.mkdir(parents=True, exist_ok=True)
        (root / path).write_text(text)
    print("integrate.py: %d edits, %d new file(s) in %s" % (len(EDITS), len(NEW_FILES), root))


if __name__ == "__main__":
    main()
