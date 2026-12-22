/*
 * kproc.c - kglue.h's ng_process_name: the calling program's name, for the
 * firewall's per-program rules (net/fw.c). A file of its own because it needs
 * core.h (process_t), whose declarations clash with kglue.c's helpers.
 */
#include "../../src/core.h"

const char *ng_process_name(void)
{
    process_t *p = current_process();
    return p ? p->name : "";
}
