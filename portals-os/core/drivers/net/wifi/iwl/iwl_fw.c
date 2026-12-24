/*
 * iwl_fw.c - Intel's firmware file format (.ucode, "TLV" kind): a header
 * (magic "IWL\n", a readable version string) and then type-length-value
 * records, each padded to 4 bytes: the code sections (with their load
 * address), what the firmware can do (capability and API bit sets), which
 * version of every host command it speaks, the PHY configuration, the image
 * loader for AX210 cards. The .pnvm companion file has the same record
 * format.
 *
 * ************************************************************************
 * UNTESTED ON HARDWARE. This driver has only ever talked to the simulated
 * card of tests/net/wifi/iwlsim.c, which was written from the same
 * understanding of the firmware interface - it cannot catch a fact both
 * got wrong. Expect the first start on a real card to stop somewhere;
 * README.md says what to send back.
 * ************************************************************************
 */
#include "iwl.h"

typedef struct { u32 zero, magic; u8 human[64]; u32 ver, build; u64 ignore; } PK fw_hdr;

int iwl_fw_parse(iwl_fw *fw, u8 *file, u32 len, const char *name)
{
    memset(fw, 0, sizeof *fw);
    fmt_snprintf(fw->name, sizeof fw->name, "%s", name);
    if (len < sizeof(fw_hdr)) { ILOG("%s: too short (%u bytes)\n", name, len); return -1; }
    const fw_hdr *h = (const fw_hdr *)file;
    if (h->zero != 0 || h->magic != FW_MAGIC) { ILOG("%s: not a TLV firmware file (magic %08x)\n", name, h->magic); return -1; }
    fw->file = file; fw->file_len = len;
    fw->ver = h->ver;
    memcpy(fw->version, h->human, 64);
    fw->version[64] = 0;
    for (int i = 0; fw->version[i]; i++) if ((u8)fw->version[i] < 32 || (u8)fw->version[i] > 126) fw->version[i] = ' ';
    u32 off = sizeof(fw_hdr);
    int n_tlv = 0;
    while (off + 8 <= len) {
        u32 type = le32(file + off), tl = le32(file + off + 4);
        const u8 *d = file + off + 8;
        if (tl > len - off - 8) { ILOG("%s: record %u at offset %u runs past the end of the file\n", name, type, off); return -1; }
        n_tlv++;
        switch (type) {
        case TLV_SEC_RT: case TLV_SECURE_SEC_RT:
            if (tl < 4) return -1;
            if (fw->n_sec >= IWL_MAX_SECTIONS) { ILOG("%s: more than %d sections\n", name, IWL_MAX_SECTIONS); return -1; }
            fw->sec[fw->n_sec].offset = le32(d);
            fw->sec[fw->n_sec].data = d + 4;
            fw->sec[fw->n_sec].len = tl - 4;
            fw->n_sec++;
            break;
        case TLV_PHY_SKU: if (tl >= 4) { fw->phy_config = le32(d); fw->have_phy_config = 1; } break;
        case TLV_API_CHANGES: if (tl >= 8 && le32(d) < 4) fw->api[le32(d)] = le32(d + 4); break;
        case TLV_CAPABILITIES: if (tl >= 8 && le32(d) < 4) fw->capa[le32(d)] = le32(d + 4); break;
        case TLV_N_SCAN_CHANNELS: if (tl >= 4) fw->n_scan_channels = le32(d); break;
        case TLV_CMD_VERSIONS:
            for (u32 i = 0; i + 4 <= tl && fw->n_vers < 256; i += 4) {
                fw->vers[fw->n_vers].cmd = d[i]; fw->vers[fw->n_vers].group = d[i + 1];
                fw->vers[fw->n_vers].cmd_ver = d[i + 2]; fw->vers[fw->n_vers].notif_ver = d[i + 3];
                fw->n_vers++;
            }
            break;
        case TLV_IML: fw->iml = d; fw->iml_len = tl; break;
        case TLV_UMAC_DEBUG_ADDRS: if (tl >= 4) fw->umac_error_tbl = le32(d) & ~3u; break;
        case TLV_LMAC_DEBUG_ADDRS: if (tl >= 4) fw->lmac_error_tbl = le32(d) & ~3u; break;
        default: break;                                    /* debug, paging, calibration defaults...: not needed */
        }
        off += 8 + ((tl + 3) & ~3u);
    }
    if (!fw->n_sec) { ILOG("%s: no runtime sections\n", name); return -1; }
    ILOG("firmware %s: \"%s\", %d records, %d sections, %d command versions%s\n", name, fw->version, n_tlv, fw->n_sec, fw->n_vers,
         fw->iml ? ", image loader" : "");
    return 0;
}

int iwl_fw_capa(const iwl_fw *fw, int bit) { return bit < 128 && (fw->capa[bit / 32] >> (bit % 32)) & 1; }
int iwl_fw_api(const iwl_fw *fw, int bit) { return bit < 128 && (fw->api[bit / 32] >> (bit % 32)) & 1; }

static int find_ver(const iwl_fw *fw, u32 id, int notif)
{
    u8 grp = (u8)(id >> 8), cmd = (u8)id;
    if (grp == GRP_LEGACY) grp = GRP_LONG;                 /* the table lists the old commands under the "long" group */
    for (int i = 0; i < fw->n_vers; i++)
        if (fw->vers[i].group == grp && fw->vers[i].cmd == cmd) return notif ? fw->vers[i].notif_ver : fw->vers[i].cmd_ver;
    return CMD_VER_UNKNOWN;
}
int iwl_fw_cmd_ver(const iwl_fw *fw, u32 id) { return find_ver(fw, id, 0); }
int iwl_fw_notif_ver(const iwl_fw *fw, u32 id) { return find_ver(fw, id, 1); }

/* The platform NVM file: blocks that start with a SKU record; in the block
 * for our SKU, if a hardware-type record matches the chip, the payloads of
 * the section records (after their 4-byte offset) concatenated are what the
 * firmware wants. Returns 0 and the data (in tmp), or -1. */
int iwl_pnvm_find(const u8 *file, u32 len, u32 hw_rev, const u32 sku_id[3], const u8 **data, u32 *dlen, u8 *tmp, u32 tmp_max)
{
    u32 off = 0, n = 0;
    int in_block = 0, hw_match = 0, any_block = 0;
    u16 mac_type = (u16)((hw_rev & 0xFFF0) >> 4);
    while (off + 8 <= len) {
        u32 type = le32(file + off), tl = le32(file + off + 4);
        const u8 *d = file + off + 8;
        if (tl > len - off - 8) return -1;
        if (type == TLV_PNVM_SKU) {
            if (in_block && hw_match && n) break;          /* our block is complete */
            in_block = tl >= 12 && le32(d) == sku_id[0] && le32(d + 4) == sku_id[1] && le32(d + 8) == sku_id[2];
            hw_match = 0; n = 0; any_block = 1;
        } else if (!any_block || in_block) {               /* files without SKU records: one block for everyone */
            if (type == TLV_HW_TYPE && tl >= 4 && le16(d) == mac_type) hw_match = 1;
            if (type == TLV_SEC_RT && tl > 4) {
                if (n + tl - 4 > tmp_max) return -1;
                memcpy(tmp + n, d + 4, tl - 4);
                n += tl - 4;
            }
        }
        off += 8 + ((tl + 3) & ~3u);
    }
    if (!n || (any_block && !hw_match)) return -1;
    *data = tmp; *dlen = n;
    return 0;
}
