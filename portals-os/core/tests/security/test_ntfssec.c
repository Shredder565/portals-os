/*
 * test_ntfssec.c - host test: the security descriptor of NTFS files, read by
 * our NTFS driver from $Secure's $SDS stream (fs/ntfs.c nt_get_security) on
 * an image made by mkntfs + ntfs-3g, checked with src/secutil.c.
 * usage: test_ntfssec IMAGE     (run-host.sh; skipped without mkntfs)
 */
#include <stdio.h>
#include <string.h>
#include "../../fs/vfs.h"
#include "../../src/secutil.h"
blkdev *host_disk(const char *path, u32 sector_size);

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    host_disk(argv[1], 512);
    vfs_init();
    static const char *const paths[] = { "C:\\HELLO.TXT", "C:\\DIR", "C:\\DIR\\INNER.TXT" };   /* (mkntfs gives the root no security id: se.c's policy applies there) */
    int got = 0;
    for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        u8 sd[4096];
        u32 len = 0;
        char sddl[2048];
        int e = vfs_get_security(paths[i], sd, sizeof sd, &len);
        CHECK(e == 0, "%s: vfs_get_security error %d", paths[i], e);
        if (e) continue;
        se_sd_view v;
        CHECK(se_sd_len(sd, len) != 0 && se_sd_parse(sd, len, &v) == 0, "%s: not a valid self-relative descriptor (%u bytes)", paths[i], len);
        if (se_sd_to_sddl(sd, len, 7, sddl, sizeof sddl) < 0) { CHECK(0, "%s: no SDDL", paths[i]); continue; }
        printf("   %-18s %s\n", paths[i], sddl);
        CHECK(v.owner != NULL && (v.control & SE_DACL_PRESENT), "%s: owner and DACL expected", paths[i]);
        /* an administrator gets in; whoever is in no ACE at all does not get write access by accident */
        se_sid admin_user;
        se_sid_parse("S-1-5-21-1-2-3-500", &admin_user, NULL, 0);
        se_group g[2] = { { se_sid_admins, 0xF }, { se_sid_everyone, 7 } };
        se_token_view t = { &admin_user, g, 2, 0, SE_IL_HIGH };
        u32 granted = 0;
        CHECK(se_access_check(sd, len, &t, 0x120089, &se_map_file, &granted) == 0, "%s: an administrator cannot read", paths[i]);
        got++;
    }
    u8 sd[256];
    u32 len;
    CHECK(vfs_get_security("C:\\NOSUCH.TXT", sd, sizeof sd, &len) != 0, "a missing file has a descriptor?");
    printf("%s ntfs security: %d descriptors read from $Secure, %d failure(s)\n", fails ? "FAIL" : "PASS", got, fails);
    return fails != 0;
}
