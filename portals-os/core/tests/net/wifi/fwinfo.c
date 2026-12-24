/*
 * fwinfo.c - what the Intel driver's firmware loader (drivers/net/wifi/iwl/
 * iwl_fw.c) makes of a firmware file, on the build machine:
 *
 *     fwinfo iwlwifi-cc-a0-77.ucode [more files ...]
 *
 * Prints the version string, the sections, capabilities and the versions of
 * the commands the driver sends, and says for each whether the driver has
 * that version ("ok") or would refuse / is guessing ("NOT SUPPORTED",
 * "unknown"). Use it to pick a firmware file BEFORE trying a real card.
 * tests/net/wifi/run.sh runs it on real files when WIFI_FW_DIR points at a
 * folder of them (we ship none); the parser itself is tested there on a
 * synthesised file either way.
 */
#include <stdio.h>
#include <stdlib.h>
#include "../../../drivers/net/wifi/iwl/iwl.h"

static const char *verdict(int ver, const int *ok, int n, int unknown_ok)
{
    if (ver == CMD_VER_UNKNOWN) return unknown_ok ? "not listed (the old format is used)" : "NOT LISTED";
    for (int i = 0; i < n; i++) if (ok[i] == ver) return "ok";
    return "NOT SUPPORTED by the driver";
}

int main(int argc, char **argv)
{
    int bad = 0;
    for (int a = 1; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb");
        if (!f) { printf("%s: cannot open\n", argv[a]); bad = 1; continue; }
        fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
        u8 *d = malloc((size_t)len ? (size_t)len : 1);
        if (fread(d, 1, (size_t)len, f) != (size_t)len) { printf("%s: read error\n", argv[a]); fclose(f); free(d); bad = 1; continue; }
        fclose(f);
        static iwl_fw fw;
        const char *base = strrchr(argv[a], '/') ? strrchr(argv[a], '/') + 1 : argv[a];
        if (strlen(base) > 5 && !strcmp(base + strlen(base) - 5, ".pnvm")) {
            /* a platform NVM file: ask the loader for the data of every SKU block the file names (with that block's chip type) */
            int blocks = 0, found = 0;
            u8 *tmp = malloc((size_t)len + 1);
            for (u32 off = 0; off + 8 <= (u32)len; ) {
                u32 type = le32(d + off), tl = le32(d + off + 4);
                if (tl > (u32)len - off - 8) break;
                if (type == TLV_PNVM_SKU && tl >= 12 && off + 8 + 12 + 8 + 4 <= (u32)len) {
                    u32 sku[3] = { le32(d + off + 8), le32(d + off + 12), le32(d + off + 16) }, noff = off + 8 + ((tl + 3) & ~3u), hw = 0, dl = 0;
                    const u8 *data;
                    if (le32(d + noff) == TLV_HW_TYPE) hw = (u32)le16(d + noff + 8) << 4;
                    blocks++;
                    if (iwl_pnvm_find(d, (u32)len, hw, sku, &data, &dl, tmp, (u32)len) == 0 && dl) { found++; if (found == 1) printf("  first block: SKU %08x %08x %08x, chip type %03x -> %u bytes for the firmware\n", sku[0], sku[1], sku[2], hw >> 4, dl); }
                }
                off += 8 + ((tl + 3) & ~3u);
            }
            printf("RESULT %s %s: %d SKU blocks, the loader finds the data of %d\n", base, blocks && found == blocks ? "parsed" : "NOT UNDERSTOOD", blocks, found);
            if (!blocks || found != blocks) bad = 1;
            free(tmp); free(d);
            continue;
        }
        if (iwl_fw_parse(&fw, d, (u32)len, base) < 0) { printf("RESULT %s REFUSED by the loader\n", base); free(d); bad = 1; continue; }
        u32 total = 0; int seps = 0;
        for (int i = 0; i < fw.n_sec; i++) { total += fw.sec[i].len; if (fw.sec[i].offset == 0xFFFFCCCC || fw.sec[i].offset == 0xFFFFAAAA) seps++; }
        printf("  %ld bytes; %d sections (%d separators), %u bytes of code and data; PHY config %08x%s; %u scan channels\n",
               len, fw.n_sec, seps, total, fw.phy_config, fw.have_phy_config ? "" : " (none)", fw.n_scan_channels);
        printf("  capabilities %08x %08x %08x %08x, API bits %08x %08x; error tables: UMAC %08x, LMAC %08x%s\n", fw.capa[0], fw.capa[1], fw.capa[2], fw.capa[3],
               fw.api[0], fw.api[1], fw.umac_error_tbl, fw.lmac_error_tbl, fw.iml ? "; has an image loader (AX210 family)" : "");
        static const int scan_ok[] = { 14, 15, 16, 17 }, phy_ok[] = { 3, 4 }, tlc_ok[] = { 3, 4 }, q_ok[] = { 3 };
        int scan = iwl_fw_cmd_ver(&fw, CMD_SCAN_REQ_UMAC), phy = iwl_fw_cmd_ver(&fw, CMD_PHY_CONTEXT), tlc = iwl_fw_cmd_ver(&fw, CMD_TLC_MNG_CONFIG), q = iwl_fw_cmd_ver(&fw, CMD_SCD_QUEUE_CONFIG);
        const char *v1 = verdict(scan, scan_ok, 4, 0), *v2 = verdict(phy, phy_ok, 2, 0), *v3 = verdict(tlc, tlc_ok, 2, 0), *v4 = verdict(q, q_ok, 1, 1);
        printf("  scan request v%d: %s\n  PHY context v%d: %s\n  rate control (TLC) config v%d: %s\n  queue config v%d: %s\n", scan, v1, phy, v2, tlc, v3, q, v4);
        printf("  also: RLC config v%d, session protection %s, TX result notification v%d, RX MPDU notification v%d, %d command versions listed\n",
               iwl_fw_cmd_ver(&fw, CMD_RLC_CONFIG), iwl_fw_capa(&fw, CAPA_SESSION_PROT) ? "yes" : "no (time events would be needed: not in the driver)",
               iwl_fw_notif_ver(&fw, CMD_TX), iwl_fw_notif_ver(&fw, CMD_RX_MPDU), fw.n_vers);
        int usable = !strcmp(v1, "ok") && !strcmp(v2, "ok") && !strcmp(v3, "ok") && strncmp(v4, "NOT", 3) && iwl_fw_capa(&fw, CAPA_SESSION_PROT);
        printf("RESULT %s parsed; the driver %s\n", base, usable ? "has every command version this firmware asks for" : "does NOT have every command version this firmware asks for: choose another file");
        free(d);
    }
    return bad;
}
