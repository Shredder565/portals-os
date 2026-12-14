/*
 * intel_ids.c - PCI device ids of Intel integrated graphics -> platform and
 * display engine version, and the PCH (south display) type.
 *
 * Ids from Intel's datasheets / the Linux i915_pciids.h tables. A device id
 * not listed here is never touched (the GOP framebuffer stays in charge).
 */
#include "intel_gpu.h"

enum { P_SKL, P_KBL, P_CFL, P_CML, P_ICL, P_EHL, P_JSL, P_TGL, P_RKL, P_ADLS, P_RPLS, P_ADLP, P_ADLN, P_RPLP,
       P_BXT, P_GLK, P_DG1, P_MTL, P_ARL, P_LNL, P_DG2, P_BDW, P_HSW };

static const intel_platform_t platforms[] = {
    [P_SKL]  = { "Skylake",          9,  9, 1, 3, NULL },
    [P_KBL]  = { "Kaby Lake",        9,  9, 1, 3, NULL },
    [P_CFL]  = { "Coffee Lake",      9,  9, 1, 3, NULL },
    [P_CML]  = { "Comet Lake",       9,  9, 1, 3, NULL },
    [P_ICL]  = { "Ice Lake",         11, 11, 1, 3, NULL },
    [P_EHL]  = { "Elkhart Lake",     11, 11, 1, 3, NULL },
    [P_JSL]  = { "Jasper Lake",      11, 11, 1, 3, NULL },
    [P_TGL]  = { "Tiger Lake",       12, 12, 1, 4, NULL },
    [P_RKL]  = { "Rocket Lake",      12, 12, 1, 3, NULL },
    [P_ADLS] = { "Alder Lake-S",     12, 12, 1, 4, NULL },
    [P_RPLS] = { "Raptor Lake-S",    12, 12, 1, 4, NULL },
    [P_ADLP] = { "Alder Lake-P",     12, 13, 1, 4, NULL },
    [P_ADLN] = { "Alder Lake-N",     12, 13, 1, 4, NULL },
    [P_RPLP] = { "Raptor Lake-P/U",  12, 13, 1, 4, NULL },
    [P_BXT]  = { "Broxton/Apollo Lake", 9, 9, 0, 3, "Gen9 LP (Atom): other DDI PHYs, backlight and GMBUS pins - not implemented" },
    [P_GLK]  = { "Gemini Lake",      9, 10, 0, 3, "display version 10 (Gen9 LP Atom) - not implemented" },
    [P_DG1]  = { "DG1 (discrete)",   12, 12, 0, 4, "discrete GPU with local memory - not implemented" },
    [P_MTL]  = { "Meteor Lake",      12, 14, 0, 4, "display version 14 (Xe-LPD+): new interrupt and PHY layout - not implemented" },
    [P_ARL]  = { "Arrow Lake",       12, 14, 0, 4, "display version 14 - not implemented" },
    [P_LNL]  = { "Lunar Lake",       20, 20, 0, 4, "display version 20 (Xe2) - not implemented" },
    [P_DG2]  = { "Arc (DG2, discrete)", 12, 13, 0, 4, "discrete GPU with local memory - not implemented" },
    [P_BDW]  = { "Broadwell",        8,  8, 0, 3, "display version 8 - not implemented" },
    [P_HSW]  = { "Haswell",          7,  7, 0, 3, "display version 7 - not implemented" },
};

static const struct { u16 id; u8 p; } ids[] = {
    /* Skylake */
    { 0x1902, P_SKL }, { 0x1906, P_SKL }, { 0x190A, P_SKL }, { 0x190B, P_SKL }, { 0x190E, P_SKL },
    { 0x1912, P_SKL }, { 0x1913, P_SKL }, { 0x1915, P_SKL }, { 0x1916, P_SKL }, { 0x1917, P_SKL },
    { 0x191A, P_SKL }, { 0x191B, P_SKL }, { 0x191D, P_SKL }, { 0x191E, P_SKL }, { 0x1921, P_SKL },
    { 0x1923, P_SKL }, { 0x1926, P_SKL }, { 0x1927, P_SKL }, { 0x192A, P_SKL }, { 0x192B, P_SKL },
    { 0x192D, P_SKL }, { 0x1932, P_SKL }, { 0x193A, P_SKL }, { 0x193B, P_SKL }, { 0x193D, P_SKL },
    /* Kaby Lake (+ Amber Lake 0x87C0) */
    { 0x5902, P_KBL }, { 0x5906, P_KBL }, { 0x5908, P_KBL }, { 0x590A, P_KBL }, { 0x590B, P_KBL },
    { 0x590E, P_KBL }, { 0x5912, P_KBL }, { 0x5913, P_KBL }, { 0x5915, P_KBL }, { 0x5916, P_KBL },
    { 0x5917, P_KBL }, { 0x591A, P_KBL }, { 0x591B, P_KBL }, { 0x591C, P_KBL }, { 0x591D, P_KBL },
    { 0x591E, P_KBL }, { 0x5921, P_KBL }, { 0x5923, P_KBL }, { 0x5926, P_KBL }, { 0x5927, P_KBL },
    { 0x593B, P_KBL }, { 0x87C0, P_KBL },
    /* Coffee Lake, Whiskey Lake, Amber Lake 0x87CA */
    { 0x3E90, P_CFL }, { 0x3E91, P_CFL }, { 0x3E92, P_CFL }, { 0x3E93, P_CFL }, { 0x3E94, P_CFL },
    { 0x3E96, P_CFL }, { 0x3E98, P_CFL }, { 0x3E99, P_CFL }, { 0x3E9A, P_CFL }, { 0x3E9B, P_CFL },
    { 0x3E9C, P_CFL }, { 0x3EA0, P_CFL }, { 0x3EA1, P_CFL }, { 0x3EA2, P_CFL }, { 0x3EA3, P_CFL },
    { 0x3EA4, P_CFL }, { 0x3EA5, P_CFL }, { 0x3EA6, P_CFL }, { 0x3EA7, P_CFL }, { 0x3EA8, P_CFL },
    { 0x3EA9, P_CFL }, { 0x87CA, P_CFL },
    /* Comet Lake */
    { 0x9B21, P_CML }, { 0x9B41, P_CML }, { 0x9BA0, P_CML }, { 0x9BA2, P_CML }, { 0x9BA4, P_CML },
    { 0x9BA5, P_CML }, { 0x9BA8, P_CML }, { 0x9BAA, P_CML }, { 0x9BAB, P_CML }, { 0x9BAC, P_CML },
    { 0x9BC0, P_CML }, { 0x9BC2, P_CML }, { 0x9BC4, P_CML }, { 0x9BC5, P_CML }, { 0x9BC6, P_CML },
    { 0x9BC8, P_CML }, { 0x9BCA, P_CML }, { 0x9BCB, P_CML }, { 0x9BCC, P_CML }, { 0x9BE6, P_CML },
    { 0x9BF6, P_CML },
    /* Ice Lake */
    { 0x8A50, P_ICL }, { 0x8A51, P_ICL }, { 0x8A52, P_ICL }, { 0x8A53, P_ICL }, { 0x8A54, P_ICL },
    { 0x8A56, P_ICL }, { 0x8A57, P_ICL }, { 0x8A58, P_ICL }, { 0x8A59, P_ICL }, { 0x8A5A, P_ICL },
    { 0x8A5B, P_ICL }, { 0x8A5C, P_ICL }, { 0x8A5D, P_ICL }, { 0x8A71, P_ICL },
    /* Elkhart Lake, Jasper Lake */
    { 0x4541, P_EHL }, { 0x4551, P_EHL }, { 0x4555, P_EHL }, { 0x4557, P_EHL }, { 0x4570, P_EHL },
    { 0x4571, P_EHL }, { 0x4E51, P_JSL }, { 0x4E55, P_JSL }, { 0x4E57, P_JSL }, { 0x4E61, P_JSL },
    { 0x4E71, P_JSL },
    /* Tiger Lake */
    { 0x9A40, P_TGL }, { 0x9A49, P_TGL }, { 0x9A59, P_TGL }, { 0x9A60, P_TGL }, { 0x9A68, P_TGL },
    { 0x9A70, P_TGL }, { 0x9A78, P_TGL }, { 0x9AC0, P_TGL }, { 0x9AC9, P_TGL }, { 0x9AD9, P_TGL },
    { 0x9AF8, P_TGL },
    /* Rocket Lake */
    { 0x4C80, P_RKL }, { 0x4C8A, P_RKL }, { 0x4C8B, P_RKL }, { 0x4C8C, P_RKL }, { 0x4C90, P_RKL },
    { 0x4C9A, P_RKL },
    /* Alder Lake-S, Raptor Lake-S */
    { 0x4680, P_ADLS }, { 0x4682, P_ADLS }, { 0x4688, P_ADLS }, { 0x468A, P_ADLS }, { 0x468B, P_ADLS },
    { 0x4690, P_ADLS }, { 0x4692, P_ADLS }, { 0x4693, P_ADLS },
    { 0xA780, P_RPLS }, { 0xA781, P_RPLS }, { 0xA782, P_RPLS }, { 0xA783, P_RPLS }, { 0xA788, P_RPLS },
    { 0xA789, P_RPLS }, { 0xA78A, P_RPLS }, { 0xA78B, P_RPLS },
    /* Alder Lake-P, Alder Lake-N, Raptor Lake-P/U */
    { 0x46A0, P_ADLP }, { 0x46A1, P_ADLP }, { 0x46A2, P_ADLP }, { 0x46A3, P_ADLP }, { 0x46A6, P_ADLP },
    { 0x46A8, P_ADLP }, { 0x46AA, P_ADLP }, { 0x462A, P_ADLP }, { 0x4626, P_ADLP }, { 0x4628, P_ADLP },
    { 0x46B0, P_ADLP }, { 0x46B1, P_ADLP }, { 0x46B2, P_ADLP }, { 0x46B3, P_ADLP }, { 0x46C0, P_ADLP },
    { 0x46C1, P_ADLP }, { 0x46C2, P_ADLP }, { 0x46C3, P_ADLP },
    { 0x46D0, P_ADLN }, { 0x46D1, P_ADLN }, { 0x46D2, P_ADLN }, { 0x46D3, P_ADLN }, { 0x46D4, P_ADLN },
    { 0xA720, P_RPLP }, { 0xA721, P_RPLP }, { 0xA7A0, P_RPLP }, { 0xA7A1, P_RPLP }, { 0xA7A8, P_RPLP },
    { 0xA7A9, P_RPLP }, { 0xA7AA, P_RPLP }, { 0xA7AB, P_RPLP }, { 0xA7AC, P_RPLP }, { 0xA7AD, P_RPLP },
    /* known, refused */
    { 0x0A84, P_BXT }, { 0x1A84, P_BXT }, { 0x1A85, P_BXT }, { 0x5A84, P_BXT }, { 0x5A85, P_BXT },
    { 0x3184, P_GLK }, { 0x3185, P_GLK },
    { 0x4905, P_DG1 }, { 0x4906, P_DG1 }, { 0x4907, P_DG1 }, { 0x4908, P_DG1 }, { 0x4909, P_DG1 },
    { 0x7D40, P_MTL }, { 0x7D45, P_MTL }, { 0x7D55, P_MTL }, { 0x7D60, P_MTL }, { 0x7DD5, P_MTL },
    { 0x7D41, P_ARL }, { 0x7D51, P_ARL }, { 0x7D67, P_ARL }, { 0x7DD1, P_ARL },
    { 0x6420, P_LNL }, { 0x64A0, P_LNL }, { 0x64B0, P_LNL },
    { 0x5690, P_DG2 }, { 0x5691, P_DG2 }, { 0x5692, P_DG2 }, { 0x56A0, P_DG2 }, { 0x56A1, P_DG2 },
    { 0x56A5, P_DG2 }, { 0x56A6, P_DG2 },
    { 0x1616, P_BDW }, { 0x161E, P_BDW }, { 0x1626, P_BDW }, { 0x162B, P_BDW },
    { 0x0412, P_HSW }, { 0x0416, P_HSW }, { 0x041E, P_HSW }, { 0x0A16, P_HSW }, { 0x0A26, P_HSW },
};

const intel_platform_t *intel_lookup(u16 device_id)
{
    for (unsigned i = 0; i < sizeof ids / sizeof ids[0]; i++)
        if (ids[i].id == device_id) return &platforms[ids[i].p];
    return NULL;
}

/* The PCH's LPC/eSPI bridge (00:1f.0) device id, masked with 0xFF80 (i915's
 * INTEL_PCH_DEVICE_ID_MASK). */
int intel_pch_type(u16 id)
{
    switch (id & 0xFF80) {
    case 0xA100: case 0x9D00: return PCH_SPT;          /* Sunrise Point (-LP) */
    case 0xA280: case 0xA380: return PCH_KBP;          /* Union Point; Comet Lake-V (KBP compatible) */
    case 0xA300: case 0x9D80: return PCH_CNP;          /* Cannon Point (-LP) */
    case 0x0280: case 0x0680: return PCH_CMP;          /* Comet Point (CNP compatible) */
    case 0x3480: case 0x3880: return PCH_ICP;          /* Ice Point */
    case 0x4B00: return PCH_MCC;                       /* Mule Creek Canyon (Elkhart Lake) */
    case 0x4D80: return PCH_JSP;                       /* Jasper Point */
    case 0xA080: case 0x4380: return PCH_TGP;          /* Tiger Point (-H) */
    case 0x7A80: case 0x5180: case 0x7A00: case 0x5480: return PCH_ADP;   /* Alder/Raptor Point */
    }
    /* Raptor Lake-S PCH (Raptor Point-S, 0x7A00/0x7A80 family) is covered above */
    return PCH_UNKNOWN;
}

const char *intel_pch_name(int pch)
{
    static const char *n[] = { "none", "Sunrise Point", "Union Point", "Cannon Point", "Comet Point", "Ice Point",
                               "Mule Creek Canyon", "Jasper Point", "Tiger Point", "Alder Point", "unknown" };
    return pch >= 0 && pch <= PCH_UNKNOWN ? n[pch] : "?";
}
