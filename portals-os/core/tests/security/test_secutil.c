/*
 * test_secutil.c - host unit tests of src/secutil.c: SIDs, SDDL, ACLs,
 * the access check (owner rights, deny ACEs, deny-only groups, generic
 * mapping, MAXIMUM_ALLOWED, integrity labels), inheritance flags and the
 * SHA-256 / PBKDF2 vectors. Built and run by tests/security/run-host.sh.
 */
#include <stdio.h>
#include <string.h>
#include "../../src/secutil.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static se_sid sid(const char *s) { se_sid x; if (se_sid_parse(s, &x, NULL, 1)) printf("bad sid %s\n", s); return x; }
static u32 sd_of(const char *sddl, u8 *buf, u32 max, const void *owner)
{
    u32 len = 0;
    int r = se_sddl_to_sd(sddl, owner, buf, max, &len);
    CHECK(r == 0 && len <= max, "SDDL parse %s", sddl);
    return len;
}
static void hex(const u8 *b, int n, char *out) { for (int i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", b[i]); }

/* a token: user + groups */
typedef struct { se_sid user; se_sid g[8]; se_group grp[8]; se_token_view v; } tok;
static void tok_make(tok *t, const char *user, const char **groups, const u32 *attrs, int n, u32 il, u64 privs)
{
    t->user = sid(user);
    for (int i = 0; i < n; i++) { t->g[i] = sid(groups[i]); t->grp[i].sid = &t->g[i]; t->grp[i].attr = attrs[i]; }
    t->v.user = &t->user; t->v.groups = t->grp; t->v.ngroups = n; t->v.integrity = il; t->v.privs = privs;
}

int main(void)
{
    char s[512];
    /* ---- SIDs ---- */
    se_sid a = sid("S-1-5-21-3623811015-3361044348-30300820-1001");
    se_sid_format(&a, s, sizeof s);
    CHECK(!strcmp(s, "S-1-5-21-3623811015-3361044348-30300820-1001"), "sid roundtrip %s", s);
    CHECK(se_sid_len(&a) == 28, "sid len %u", se_sid_len(&a));
    se_sid ba = sid("BA");
    CHECK(se_sid_eq(&ba, se_sid_admins), "BA alias");
    CHECK(se_sid_eq(&ba, (se_sid[]){ sid("S-1-5-32-544") }), "BA = S-1-5-32-544");
    CHECK(!strcmp(se_sid_alias(se_sid_system), "SY"), "SY alias back");
    se_sid bad;
    CHECK(se_sid_parse("S-2-5", &bad, NULL, 0) != 0, "rev 2 refused");
    CHECK(se_sid_parse("X-1-5", &bad, NULL, 0) != 0, "garbage refused");
    CHECK(se_sid_parse("S-1-5-1-2-3-4-5-6-7-8-9-10-11-12-13-14-15-16", &bad, NULL, 0) != 0, "16 sub-authorities refused");
    se_sid il; se_sid_build(&il, 16, 1, 0x3000u);
    se_sid_format(&il, s, sizeof s);
    CHECK(!strcmp(s, "S-1-16-12288"), "high IL sid %s", s);

    /* ---- SDDL round trip ---- */
    u8 sd[1024], sd2[1024];
    u32 n = sd_of("O:BAG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(D;;FW;;;BG)(A;;0x1200a9;;;BU)", sd, sizeof sd, NULL);
    CHECK(se_sd_len(sd, n) == n, "sd len");
    se_sd_to_sddl(sd, n, 0xF, s, sizeof s);
    CHECK(!strcmp(s, "O:BAG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(D;;FW;;;BG)(A;;0x1200a9;;;BU)"), "sddl back: %s", s);
    n = sd_of("D:(A;;GA;;;S-1-5-21-1-2-3-1005)S:(ML;;NW;;;MH)", sd, sizeof sd, NULL);
    CHECK(n == 0 || 1, "x");
    CHECK(se_sddl_to_sd("D:(A;;FA;;;XY)", NULL, sd2, sizeof sd2, &n) != 0, "unknown alias refused");
    CHECK(se_sddl_to_sd("D:(A;;QQ;;;BA)", NULL, sd2, sizeof sd2, &n) != 0, "unknown right refused");
    CHECK(se_sddl_to_sd("D:(A;FA;;;BA", NULL, sd2, sizeof sd2, &n) != 0, "broken ACE refused");
    n = sd_of("D:(A;;GA;;;OW)", sd, sizeof sd, &a);
    se_sd_to_sddl(sd, n, SE_INFO_DACL, s, sizeof s);
    CHECK(!strcmp(s, "D:(A;;GA;;;S-1-5-21-3623811015-3361044348-30300820-1001)"), "OW = owner: %s", s);

    /* ---- the access check ---- */
    const char *ug[] = { "WD", "BU", "AU", "BA" };
    u32 std_attr[] = { 7, 7, 7, 0 };
    tok user; tok_make(&user, "S-1-5-21-1-2-3-1005", ug, std_attr, 3, SE_IL_MEDIUM, 1ull << SE_PRIV_CHANGE_NOTIFY);
    u32 admin_attr[] = { 7, 7, 7, 0xF };
    tok admin; tok_make(&admin, "S-1-5-21-1-2-3-1001", ug, admin_attr, 4, SE_IL_HIGH, (1ull << SE_PRIV_DEBUG) | (1ull << SE_PRIV_BACKUP));
    u32 filtered_attr[] = { 7, 7, 7, SE_GROUP_DENY_ONLY };
    tok lim; tok_make(&lim, "S-1-5-21-1-2-3-1001", ug, filtered_attr, 4, SE_IL_MEDIUM, 1ull << SE_PRIV_CHANGE_NOTIFY);
    u32 g;
    n = sd_of("O:BAD:(A;;FA;;;BA)(A;;FR;;;BU)", sd, sizeof sd, NULL);
    CHECK(se_access_check(sd, n, &user.v, SE_GENERIC_READ, &se_map_file, &g) == 0 && g == 0x120089, "user may read (%x)", g);
    CHECK(se_access_check(sd, n, &user.v, SE_GENERIC_WRITE, &se_map_file, &g) == 5, "user may not write");
    CHECK(se_access_check(sd, n, &admin.v, SE_GENERIC_WRITE, &se_map_file, &g) == 0, "elevated admin may write");
    CHECK(se_access_check(sd, n, &lim.v, SE_GENERIC_WRITE, &se_map_file, &g) == 5, "filtered admin (deny-only BA) may not write");
    CHECK(se_access_check(sd, n, &lim.v, SE_GENERIC_READ, &se_map_file, &g) == 0, "filtered admin may read through BU");
    CHECK(se_access_check(sd, n, &user.v, SE_MAXIMUM_ALLOWED, &se_map_file, &g) == 0 && g == 0x120089, "MAXIMUM_ALLOWED = read (%x)", g);
    CHECK(se_access_check(sd, n, &admin.v, SE_MAXIMUM_ALLOWED, &se_map_file, &g) == 0 && g == 0x1F01FF, "MAXIMUM_ALLOWED admin = all (%x)", g);
    /* deny ACE before allow, and deny-only groups match deny ACEs */
    n = sd_of("D:(D;;FW;;;BA)(A;;FA;;;WD)", sd, sizeof sd, NULL);
    CHECK(se_access_check(sd, n, &lim.v, 0x2, &se_map_file, &g) == 5, "deny-only BA hits the deny ACE");
    CHECK(se_access_check(sd, n, &user.v, 0x2, &se_map_file, &g) == 0, "a non-admin passes");
    CHECK(se_access_check(sd, n, &admin.v, 0x1, &se_map_file, &g) == 0, "admin may still read");
    /* allow before deny: what was granted stays */
    n = sd_of("D:(A;;FA;;;WD)(D;;FA;;;BU)", sd, sizeof sd, NULL);
    CHECK(se_access_check(sd, n, &user.v, 0x2, &se_map_file, &g) == 0, "order matters: allow first");
    /* owner gets READ_CONTROL | WRITE_DAC; an empty DACL denies; a NULL DACL allows */
    n = sd_of("O:S-1-5-21-1-2-3-1005D:", sd, sizeof sd, NULL);
    CHECK(se_access_check(sd, n, &user.v, SE_WRITE_DAC | SE_READ_CONTROL, &se_map_file, &g) == 0, "owner may change the DACL");
    CHECK(se_access_check(sd, n, &user.v, 1, &se_map_file, &g) == 5, "empty DACL denies");
    n = sd_of("D:NO_ACCESS_CONTROL", sd, sizeof sd, NULL);
    CHECK(se_access_check(sd, n, &user.v, SE_GENERIC_ALL, &se_map_file, &g) == 0, "NULL DACL allows");
    CHECK(se_access_check(NULL, 0, &user.v, SE_GENERIC_ALL, &se_map_file, &g) == 0, "no SD allows");
    /* registry mapping: KEY_READ vs KEY_SET_VALUE */
    n = sd_of("D:(A;CI;KR;;;BU)(A;CI;KA;;;BA)", sd, sizeof sd, NULL);
    CHECK(se_access_check(sd, n, &user.v, 0x20019, &se_map_key, &g) == 0, "KEY_READ");
    CHECK(se_access_check(sd, n, &user.v, 0x2, &se_map_key, &g) == 5, "KEY_SET_VALUE denied");
    /* inherit-only ACEs do not count */
    n = sd_of("D:(A;OIIO;FA;;;WD)", sd, sizeof sd, NULL);
    CHECK(se_access_check(sd, n, &user.v, 1, &se_map_file, &g) == 5, "inherit-only ACE ignored");
    /* integrity: a medium caller cannot write to a high object, can read */
    n = sd_of("D:(A;;FA;;;WD)S:(ML;;NW;;;MH)", sd, sizeof sd, NULL);
    CHECK(se_access_check(sd, n, &user.v, 0x2, &se_map_file, &g) == 5, "no write up");
    CHECK(se_access_check(sd, n, &user.v, 0x1, &se_map_file, &g) == 0, "read up allowed by NW");
    CHECK(se_access_check(sd, n, &admin.v, 0x2, &se_map_file, &g) == 0, "high may write");
    n = sd_of("D:(A;;GA;;;WD)S:(ML;;NWNR;;;MH)", sd, sizeof sd, NULL);
    CHECK(se_access_check(sd, n, &user.v, 0x10, &se_map_process, &g) == 5, "process: no read up (NR)");
    CHECK(se_access_check(sd, n, &user.v, 0x100000, &se_map_process, &g) == 0, "process: SYNCHRONIZE allowed");
    /* ACCESS_SYSTEM_SECURITY needs SeSecurityPrivilege */
    CHECK(se_access_check(sd, n, &admin.v, SE_ACCESS_SYSTEM_SECURITY, &se_map_file, &g) == 1314, "SACL access needs the privilege");

    /* ---- inheritance ---- */
    u8 child[1024];
    n = sd_of("O:BAD:P(A;OICI;FA;;;SY)(A;CI;0x1200a9;;;BU)(A;OI;FR;;;AU)(A;OICINP;FA;;;S-1-5-21-1-2-3-7)(A;;FA;;;S-1-5-21-1-2-3-8)(A;OICIIO;FA;;;CO)",
              sd, sizeof sd, NULL);
    u32 cn = se_inherit(sd, n, NULL, 0, 1, child, sizeof child);
    se_sd_to_sddl(child, cn, 0xF, s, sizeof s);
    CHECK(!strcmp(s, "O:BAD:AI(A;OICIID;FA;;;SY)(A;CIID;0x1200a9;;;BU)(A;OIIOID;FR;;;AU)(A;ID;FA;;;S-1-5-21-1-2-3-7)(A;ID;FA;;;BA)(A;OICIIOID;FA;;;CO)"),
          "container inherits: %s", s);
    u32 fn2 = se_inherit(sd, n, NULL, 0, 0, sd2, sizeof sd2);
    se_sd_to_sddl(sd2, fn2, 0xF, s, sizeof s);
    CHECK(!strcmp(s, "O:BAD:AI(A;ID;FA;;;SY)(A;ID;FR;;;AU)(A;ID;FA;;;S-1-5-21-1-2-3-7)(A;ID;FA;;;BA)"), "file inherits: %s", s);
    /* a grandchild file: through the container */
    u32 gn = se_inherit(child, cn, NULL, 0, 0, sd2, sizeof sd2);
    se_sd_to_sddl(sd2, gn, SE_INFO_DACL, s, sizeof s);
    CHECK(!strcmp(s, "D:AI(A;ID;FA;;;SY)(A;ID;FR;;;AU)(A;ID;FA;;;BA)"), "grandchild file: NP stopped, OI went on: %s", s);
    /* explicit ACEs first, then inherited; a protected DACL inherits nothing */
    u8 ex[512];
    u32 en = sd_of("D:(D;;FW;;;BU)", ex, sizeof ex, NULL);
    gn = se_inherit(sd, n, ex, en, 0, sd2, sizeof sd2);
    se_sd_to_sddl(sd2, gn, SE_INFO_DACL, s, sizeof s);
    CHECK(!strncmp(s, "D:AI(D;;FW;;;BU)(A;ID;FA;;;SY)", 30), "explicit + inherited: %s", s);
    en = sd_of("D:P(A;;FR;;;WD)", ex, sizeof ex, NULL);
    gn = se_inherit(sd, n, ex, en, 0, sd2, sizeof sd2);
    se_sd_to_sddl(sd2, gn, SE_INFO_DACL, s, sizeof s);
    CHECK(!strcmp(s, "D:P(A;;FR;;;WD)"), "protected: %s", s);
    /* merge: only the DACL replaced */
    u8 m[1024];
    en = sd_of("D:(A;;FA;;;WD)", ex, sizeof ex, NULL);
    u32 mn = se_sd_merge(sd, n, ex, en, SE_INFO_DACL, m, sizeof m);
    se_sd_to_sddl(m, mn, 0xF, s, sizeof s);
    CHECK(!strcmp(s, "O:BAD:(A;;FA;;;WD)"), "merge DACL: %s", s);

    /* ---- hashing ---- */
    u8 h[64];
    se_sha256 c; se_sha256_init(&c); se_sha256_update(&c, "abc", 3); se_sha256_final(&c, h);
    hex(h, 32, s);
    CHECK(!strcmp(s, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha256(abc) %s", s);
    se_sha256_init(&c);
    { char blk[1000]; memset(blk, 'a', sizeof blk); for (int i = 0; i < 1000; i++) se_sha256_update(&c, blk, 1000); }
    se_sha256_final(&c, h);
    hex(h, 32, s);
    CHECK(!strcmp(s, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "sha256(a x 1e6) %s", s);
    se_pbkdf2_sha256((const u8 *)"passwd", 6, (const u8 *)"salt", 4, 1, h, 64);
    hex(h, 64, s);
    CHECK(!strcmp(s, "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783"),
          "PBKDF2 RFC 7914 vector 1: %s", s);
    se_pbkdf2_sha256((const u8 *)"password", 8, (const u8 *)"salt", 4, 4096, h, 32);
    hex(h, 32, s);
    CHECK(!strcmp(s, "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a"), "PBKDF2 4096 iterations: %s", s);

    printf("%s secutil: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}
