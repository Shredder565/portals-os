/*
 * firewall.c - the "firewall" command of Portals (a program: the shell runs
 * it by name). Shows and changes the inbound rules of the packet filter
 * (core/net/fw.c); the rules are kept in the registry by firewallapi.dll
 * (core/net/fwuser.c) and loaded into the kernel right away.
 *
 *   firewall                        state, rules, recent blocked connections
 *   firewall add NAME allow|block tcp|udp|any PORT[-PORT]|any [PROGRAM.EXE|*]
 *   firewall delete NAME
 *   firewall on | off
 *   firewall reload                 load the registry rules again
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

typedef struct { char name[32]; unsigned char action, proto; unsigned short port_lo, port_hi; char app[32]; } fw_rule;
typedef struct { unsigned int enabled, loaded, nrules, nlog; unsigned long long blocked; } fw_state_hdr;
typedef int (WINAPI *reload_t)(void);
typedef int (WINAPI *state_t)(void *, int);
typedef int (WINAPI *set_t)(const char *, const char *, const char *, const char *, const char *);
typedef int (WINAPI *del_t)(const char *);
typedef int (WINAPI *enable_t)(int);

static void narrow(const wchar_t *w, char *s, int max) { int i = 0; for (; w[i] && i < max - 1; i++) s[i] = (char)w[i]; s[i] = 0; }

static int show(state_t state)
{
    static unsigned char buf[16384];
    int n = state(buf, sizeof buf);
    if (n < (int)sizeof(fw_state_hdr)) { printf("firewall: cannot read the state (%d)\n", n); return 1; }
    fw_state_hdr h;
    memcpy(&h, buf, sizeof h);
    printf("Firewall: %s%s, %llu unsolicited inbound connection(s) blocked since boot\n", h.enabled ? "on" : "OFF",
           h.loaded ? "" : " (defaults: registry rules not loaded yet)", h.blocked);
    printf("Inbound rules (%u):\n", h.nrules);
    fw_rule *r = (fw_rule *)(buf + sizeof h);
    for (unsigned i = 0; i < h.nrules; i++) {
        char ports[16];
        if (r[i].port_lo == 0 && r[i].port_hi == 65535) strcpy(ports, "any");
        else if (r[i].port_lo == r[i].port_hi) sprintf(ports, "%u", r[i].port_lo);
        else sprintf(ports, "%u-%u", r[i].port_lo, r[i].port_hi);
        printf("  %-20s %-5s %-3s %-11s %s\n", r[i].name, r[i].action == 2 ? "block" : "allow",
               r[i].proto == 6 ? "tcp" : r[i].proto == 17 ? "udp" : "any", ports, r[i].app[0] ? r[i].app : "*");
    }
    printf("Defaults: outbound and replies allowed, loopback and ICMP allowed, other inbound TCP/UDP dropped.\n");
    if (h.nlog) printf("Recent log:\n");
    const char *l = (const char *)(r + h.nrules);
    for (unsigned i = 0; i < h.nlog; i++) { printf("  %s\n", l); l += strlen(l) + 1; }
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    HMODULE m = LoadLibraryW(L"firewallapi.dll");
    reload_t reload = m ? (reload_t)GetProcAddress(m, "PortalsFwReload") : NULL;
    state_t state = m ? (state_t)GetProcAddress(m, "PortalsFwState") : NULL;
    set_t set = m ? (set_t)GetProcAddress(m, "PortalsFwSetRule") : NULL;
    del_t del = m ? (del_t)GetProcAddress(m, "PortalsFwDeleteRule") : NULL;
    enable_t enable = m ? (enable_t)GetProcAddress(m, "PortalsFwEnable") : NULL;
    if (!reload || !state || !set || !del || !enable) { printf("firewall: firewallapi.dll is missing (not Portals?)\n"); return 1; }
    char a[6][64] = { "" };
    for (int i = 1; i < argc && i <= 6; i++) narrow(argv[i], a[i - 1], 64);
    if (argc < 2 || !_stricmp(a[0], "show")) return show(state);
    if (!_stricmp(a[0], "add") && argc >= 6) {
        if (_stricmp(a[2], "allow") && _stricmp(a[2], "block")) { printf("firewall: action must be allow or block\n"); return 2; }
        int r = set(a[1], a[2], a[3], a[4], argc > 6 ? a[5] : NULL);
        printf(r >= 0 ? "firewall: rule %s added (%d rule(s) active)\n" : "firewall: could not add %s\n", a[1], r);
        return r < 0;
    }
    if ((!_stricmp(a[0], "delete") || !_stricmp(a[0], "del")) && argc >= 3) {
        int r = del(a[1]);
        printf(r >= 0 ? "firewall: rule %s deleted (%d rule(s) active)\n" : "firewall: could not delete %s\n", a[1], r);
        return r < 0;
    }
    if (!_stricmp(a[0], "on") || !_stricmp(a[0], "off")) {
        int r = enable(!_stricmp(a[0], "on"));
        printf(r >= 0 ? "firewall: %s\n" : "firewall: could not switch %s\n", a[0]);
        return r < 0;
    }
    if (!_stricmp(a[0], "reload")) { int r = reload(); printf("firewall: %d rule(s) loaded\n", r); return r < 0; }
    printf("usage: firewall [show] | add NAME allow|block tcp|udp|any PORT[-PORT]|any [PROGRAM.EXE] | delete NAME | on | off | reload\n");
    return 2;
}
