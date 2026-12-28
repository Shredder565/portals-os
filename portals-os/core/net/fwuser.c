/*
 * fwuser.c - the user-mode half of the Portals firewall (part of portals.dll,
 * built with ws2_32): the rules live in the registry, the kernel's packet
 * filter (net/fw.c) gets them through the NET_SYS_FW system call.
 *
 * Registry (our own format, in Windows' place for firewall policy):
 *   HKLM\SYSTEM\CurrentControlSet\Services\SharedAccess\Parameters\FirewallPolicy
 *     EnableFirewall   REG_DWORD  1 (default when missing) or 0
 *     FirewallRules\<rule name>  REG_SZ
 *       "v1|Action=Allow|Dir=In|Protocol=6|LPort=5555|App=fwtest.exe|Active=TRUE|"
 *       Action Allow|Block; Protocol 6 (TCP), 17 (UDP) or 256 (any); LPort N or N-M
 *       (missing: any); App a program file name or * (missing: any); Active TRUE|FALSE.
 *
 * Loading: ws2_32's listen() and bind() call fw_user_ensure_loaded() (the first
 * program that waits for inbound traffic loads the rules once per boot), and
 * firewall.exe calls PortalsFwReload after a change. Exported from
 * "firewallapi.dll": PortalsFwReload, PortalsFwState, PortalsFwSetRule,
 * PortalsFwDeleteRule, PortalsFwEnable (used by firewall.exe).
 */
#include "../src/user/user.h"
#include "sock_sys.h"

typedef int BOOL;
typedef khandle HKEY;
typedef int (WINAPI *reg_open_t)(HKEY, const wchar *, u32, u32, HKEY *);
typedef int (WINAPI *reg_create_t)(HKEY, const wchar *, u32, wchar *, u32, u32, void *, HKEY *, u32 *);
typedef int (WINAPI *reg_query_t)(HKEY, const wchar *, u32 *, u32 *, void *, u32 *);
typedef int (WINAPI *reg_set_t)(HKEY, const wchar *, u32, u32, const void *, u32);
typedef int (WINAPI *reg_enum_t)(HKEY, u32, wchar *, u32 *, u32 *, u32 *, void *, u32 *);
typedef int (WINAPI *reg_delv_t)(HKEY, const wchar *);
typedef int (WINAPI *reg_close_t)(HKEY);
static void *adv(const char *n) { return find_export(find_dll("advapi32.dll"), n); }
#define HKLM ((HKEY)(uptr)0x80000002)

#ifdef __i386__
static s64 fw_sys(u64 op, u64 a, u64 b) { return (s64)kcall(NET_SYS_BASE + NET_SYS_FW, (const u64[6]){ op, a, b, 0, 0, 0 }); }
#else
static s64 fw_sys(u64 op, u64 a, u64 b)
{
    register u64 r10 __asm__("r10") = op, rdx __asm__("rdx") = a, r8 __asm__("r8") = b, r9 __asm__("r9") = 0;
    u64 ret;
    __asm__ volatile("syscall" : "=a"(ret), "+r"(r10), "+r"(rdx), "+r"(r8), "+r"(r9)
                     : "a"((u64)(NET_SYS_BASE + NET_SYS_FW)) : "rcx", "r11", "memory");
    return (s64)ret;
}
#endif

static const char POLICY[] = "SYSTEM\\CurrentControlSet\\Services\\SharedAccess\\Parameters\\FirewallPolicy";
static void wcopy(wchar *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = (u8)s[i]; d[i] = 0; }

static int field(const char *s, const char *key, char *out, int max)   /* "|Key=value|" */
{
    size_t kl = strlen(key);
    for (const char *p = s; *p; p++) {
        if ((p == s || p[-1] == '|') && !strncmp(p, key, kl) && p[kl] == '=') {
            const char *v = p + kl + 1;
            int n = 0;
            while (v[n] && v[n] != '|' && n < max - 1) { out[n] = v[n]; n++; }
            out[n] = 0;
            return 1;
        }
    }
    return 0;
}

static int parse_rule(const char *name, const char *text, fw_rule *r)
{
    char v[64];
    memset(r, 0, sizeof *r);
    size_t nl = strlen(name) < sizeof r->name - 1 ? strlen(name) : sizeof r->name - 1;
    memcpy(r->name, name, nl);
    if (field(text, "Active", v, sizeof v) && !stricmp_(v, "FALSE")) return -1;
    if (field(text, "Dir", v, sizeof v) && stricmp_(v, "In")) return -1;   /* outbound rules: nothing to do */
    r->action = field(text, "Action", v, sizeof v) && !stricmp_(v, "Block") ? FW_BLOCK : FW_ALLOW;
    r->proto = 0;
    if (field(text, "Protocol", v, sizeof v)) {
        if (!stricmp_(v, "TCP") || !strcmp(v, "6")) r->proto = 6;
        else if (!stricmp_(v, "UDP") || !strcmp(v, "17")) r->proto = 17;
    }
    r->port_lo = 0; r->port_hi = 65535;
    if (field(text, "LPort", v, sizeof v) && stricmp_(v, "Any")) {
        char *e;
        long lo = strtol(v, &e, 10), hi = lo;
        if (*e == '-') hi = strtol(e + 1, NULL, 10);
        if (lo < 0 || lo > 65535 || hi < lo || hi > 65535) return -1;
        r->port_lo = (u16)lo; r->port_hi = (u16)hi;
    }
    if (field(text, "App", v, sizeof v)) {
        const char *base = v;                    /* a full path counts by its file name */
        for (const char *p = v; *p; p++) if (*p == '\\' || *p == '/') base = p + 1;
        size_t al = strlen(base) < sizeof r->app - 1 ? strlen(base) : sizeof r->app - 1;
        memcpy(r->app, base, al);
    }
    return 0;
}

/* read the registry, hand the rules to the kernel; returns the number of rules or < 0 */
int fw_user_reload(void)
{
    reg_open_t open = (reg_open_t)adv("RegOpenKeyExW");
    reg_query_t query = (reg_query_t)adv("RegQueryValueExW");
    reg_enum_t enumv = (reg_enum_t)adv("RegEnumValueW");
    reg_close_t close = (reg_close_t)adv("RegCloseKey");
    if (!open || !query || !enumv || !close) return -1;
    fw_rule *rules = proc_alloc(sizeof(fw_rule) * FW_MAX_RULES);
    if (!rules) return -1;
    int n = 0, enabled = 1;
    wchar path[160], vn[32];
    HKEY k;
    wcopy(path, POLICY, 160);
    if (!open(HKLM, path, 0, 0x20019, &k)) {
        u32 type, v = 1, size = 4;
        wcopy(vn, "EnableFirewall", 32);
        if (!query(k, vn, NULL, &type, &v, &size) && type == 4) enabled = v != 0;
        close(k);
    }
    char p2[200];
    fmt_snprintf(p2, sizeof p2, "%s\\FirewallRules", POLICY);
    wcopy(path, p2, 160);
    if (!open(HKLM, path, 0, 0x20019, &k)) {
        for (u32 i = 0; n < FW_MAX_RULES; i++) {
            wchar name[64], data[256];
            u32 nl = 64, dl = sizeof data, type;
            if (enumv(k, i, name, &nl, NULL, &type, data, &dl)) break;
            if (type != 1) continue;
            char an[64], ad[256];
            size_t a = utf16_to_utf8(name, nl, an, sizeof an - 1); an[a] = 0;
            size_t dn = dl / 2;
            while (dn && !data[dn - 1]) dn--;
            a = utf16_to_utf8(data, dn, ad, sizeof ad - 1); ad[a] = 0;
            if (!parse_rule(an, ad, &rules[n])) n++;
        }
        close(k);
    }
    s64 r = fw_sys(NET_FW_SET, KA(rules), (u64)n | (u64)enabled << 16);
    proc_free(rules);
    return r < 0 ? (int)r : n;
}

void fw_user_ensure_loaded(void)
{
    fw_state_hdr h;
    u8 buf[sizeof h + FW_MAX_RULES * sizeof(fw_rule) + 16 * 120];
    if (fw_sys(NET_FW_GET, KA(buf), sizeof buf) < (s64)sizeof h) return;
    memcpy(&h, buf, sizeof h);
    if (!h.loaded) fw_user_reload();
}

/* ---- for firewall.exe ----------------------------------------------------------------------- */
static int WINAPI PortalsFwReload(void) { return fw_user_reload(); }
static int WINAPI PortalsFwState(void *buf, int size) { return (int)fw_sys(NET_FW_GET, KA(buf), (u64)size); }

static int write_value(const char *sub, const char *name, u32 type, const void *data, u32 size, int del)
{
    reg_create_t create = (reg_create_t)adv("RegCreateKeyExW");
    reg_set_t set = (reg_set_t)adv("RegSetValueExW");
    reg_delv_t delv = (reg_delv_t)adv("RegDeleteValueW");
    reg_close_t close = (reg_close_t)adv("RegCloseKey");
    char p[220];
    fmt_snprintf(p, sizeof p, "%s%s%s", POLICY, sub ? "\\" : "", sub ? sub : "");
    wchar wp[220], wn[64];
    wcopy(wp, p, 220);
    size_t nl = utf8_to_utf16(name, strlen(name), wn, 63);
    wn[nl] = 0;
    HKEY k;
    if (create(HKLM, wp, 0, NULL, 0, 0xF003F, NULL, &k, NULL)) return -1;
    int r = del ? delv(k, wn) : set(k, wn, 0, type, data, size);
    close(k);
    return r ? -1 : 0;
}

/* action "allow"/"block", proto "tcp"/"udp"/"any", ports "N" or "N-M" or "any", app or NULL */
static int WINAPI PortalsFwSetRule(const char *name, const char *action, const char *proto, const char *ports, const char *app)
{
    char text[256];
    const char *pn = !stricmp_(proto, "tcp") ? "6" : !stricmp_(proto, "udp") ? "17" : "256";
    fmt_snprintf(text, sizeof text, "v1|Action=%s|Dir=In|Protocol=%s|%s%s%s%s%s%sActive=TRUE|Name=%s|",
                 !stricmp_(action, "block") ? "Block" : "Allow", pn,
                 ports && stricmp_(ports, "any") ? "LPort=" : "", ports && stricmp_(ports, "any") ? ports : "", ports && stricmp_(ports, "any") ? "|" : "",
                 app && *app ? "App=" : "", app && *app ? app : "", app && *app ? "|" : "", name);
    wchar w[256];
    size_t n = utf8_to_utf16(text, strlen(text), w, 255);
    w[n] = 0;
    if (write_value("FirewallRules", name, 1, w, (u32)(n + 1) * 2, 0)) return -1;
    return fw_user_reload();
}
static int WINAPI PortalsFwDeleteRule(const char *name)
{
    if (write_value("FirewallRules", name, 0, NULL, 0, 1)) return -1;
    return fw_user_reload();
}
static int WINAPI PortalsFwEnable(int on)
{
    u32 v = on ? 1 : 0;
    if (write_value(NULL, "EnableFirewall", 4, &v, 4, 0)) return -1;
    return fw_user_reload();
}

static const export_t fw_exports[] = {
    { "PortalsFwReload", (void *)PortalsFwReload }, { "PortalsFwState", (void *)PortalsFwState },
    { "PortalsFwSetRule", (void *)PortalsFwSetRule }, { "PortalsFwDeleteRule", (void *)PortalsFwDeleteRule },
    { "PortalsFwEnable", (void *)PortalsFwEnable }, { NULL, NULL }
};
USER_DLL(firewallapi, "firewallapi.dll", fw_exports);
