/*
 * d3d9_ff.c - the fixed-function pipeline of Direct3D 9 as shaders: like
 * gl_ff.c does for OpenGL, the state that shapes the code becomes a key,
 * the key becomes GLSL 1.20 text and goes through our GLSL compiler; the
 * state that is only data becomes uniforms. A backend never sees
 * "fixed function".
 *
 * Vertex half (d3d9_ffv_key): world-view and projection transform (or
 * pre-transformed XYZRHW vertices), camera-space lighting with up to 8
 * lights (directional, point, spot; attenuation, range, theta / phi /
 * falloff), material and colour-vertex sources, specular with local or
 * infinite viewer, vertex fog (linear, exp, exp2, range based), texture
 * coordinate sources (D3DTSS_TEXCOORDINDEX: a coordinate set, camera space
 * normal / position / reflection vector, sphere map) and texture
 * transforms (D3DTTFF_COUNT2..4, projected), point size, user clip planes.
 * It always writes the canonical varyings v_c0, v_c1, v_t0..v_t7, v_fog,
 * so it pairs with a pixel shader as well.
 *
 * Pixel half (d3d9_ffp_key): the texture stage cascade (all D3DTOP
 * operations except the bump-map ones, D3DTA arguments with complement and
 * alpha replicate, result to TEMP, per-stage constants, the texture
 * factor), specular add, fog (vertex factor or table fog from the depth).
 * The alpha test is driver state.
 *
 * Not here: vertex blending (D3DRS_VERTEXBLEND, indexed or not), tweening,
 * D3DTOP_BUMPENVMAP(LUMINANCE), W-based table fog, per-stage
 * D3DTSS_BUMPENV*.
 */
#include "d3d9_priv.h"
#include <stdarg.h>

const glsl_binding d3d9_ff_attribs[] = {
    { "a_pos", FFA_POS }, { "a_nrm", FFA_NORMAL }, { "a_dif", FFA_DIFFUSE }, { "a_spec", FFA_SPECULAR }, { "a_tc0", FFA_TEX0 }, { "a_tc1", FFA_TEX0 + 1 },
    { "a_tc2", FFA_TEX0 + 2 }, { "a_tc3", FFA_TEX0 + 3 }, { "a_tc4", FFA_TEX0 + 4 }, { "a_tc5", FFA_TEX0 + 5 }, { "a_tc6", FFA_TEX0 + 6 }, { "a_tc7", FFA_TEX0 + 7 },
    { "a_psize", FFA_PSIZE }, { NULL, 0 },
};
const char *const d3d9_ff_vary_names[SM3_V_COUNT] = { "v_c0", "v_c1", "v_t0", "v_t1", "v_t2", "v_t3", "v_t4", "v_t5", "v_t6", "v_t7", NULL, NULL, "v_fog" };

typedef struct { char *s; size_t n, cap; } sbuf;
static void sb(sbuf *b, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    extern int pgl_vsnprintf(char *, size_t, const char *, va_list);
    int n = pgl_vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof tmp) n = sizeof tmp - 1;
    if (b->n + (size_t)n + 1 > b->cap) { b->cap = (b->cap + (size_t)n) * 2 + 256; b->s = realloc(b->s, b->cap); }
    memcpy(b->s + b->n, tmp, (size_t)n + 1);
    b->n += (size_t)n;
}

/* ---- keys from the device state ---- */
static int decl_find(const d3d9_vdecl *d, int usage, int index, int *type)
{
    if (!d) return 0;
    for (UINT i = 0; i < d->nel; i++) if (d->el[i].Usage == usage && d->el[i].UsageIndex == index) { if (type) *type = d->el[i].Type; return 1; }
    return 0;
}
static int tc_components(int type)
{
    switch (type) {
    case D3DDECLTYPE_FLOAT1: return 1;
    case D3DDECLTYPE_FLOAT2: case D3DDECLTYPE_SHORT2: case D3DDECLTYPE_SHORT2N: case D3DDECLTYPE_USHORT2N: case D3DDECLTYPE_FLOAT16_2: return 2;
    case D3DDECLTYPE_FLOAT3: return 3;
    default: return 4;
    }
}
static int stage_uses_texture(const DWORD *t)
{
    DWORD cop = t[D3DTSS_COLOROP], aop = t[D3DTSS_ALPHAOP];
    int n = 0;
    if (cop != D3DTOP_DISABLE) {
        if ((t[D3DTSS_COLORARG1] & D3DTA_SELECTMASK) == D3DTA_TEXTURE && cop != D3DTOP_SELECTARG2) n = 1;
        if ((t[D3DTSS_COLORARG2] & D3DTA_SELECTMASK) == D3DTA_TEXTURE && cop != D3DTOP_SELECTARG1) n = 1;
        if ((t[D3DTSS_COLORARG0] & D3DTA_SELECTMASK) == D3DTA_TEXTURE && (cop == D3DTOP_MULTIPLYADD || cop == D3DTOP_LERP)) n = 1;
        if (cop == D3DTOP_BLENDTEXTUREALPHA || cop == D3DTOP_BLENDTEXTUREALPHAPM) n = 1;
        if ((t[D3DTSS_ALPHAARG1] & D3DTA_SELECTMASK) == D3DTA_TEXTURE && aop != D3DTOP_SELECTARG2 && aop != D3DTOP_DISABLE) n = 1;
        if ((t[D3DTSS_ALPHAARG2] & D3DTA_SELECTMASK) == D3DTA_TEXTURE && aop != D3DTOP_SELECTARG1 && aop != D3DTOP_DISABLE) n = 1;
    }
    return n;
}

void d3d9_ff_keys(d3d9_device *dev, const d3d9_vdecl *decl, d3d9_ffv_key *vk, d3d9_ffp_key *pk)
{
    const d3d9_state *st = &dev->st;
    const DWORD *rs = st->rs;
    int fog_on = rs[D3DRS_FOGENABLE] != 0, table = fog_on ? (int)rs[D3DRS_FOGTABLEMODE] : 0, vfog = fog_on ? (int)rs[D3DRS_FOGVERTEXMODE] : 0;
    /* which stages run: the cascade ends at the first disabled stage; a stage that needs a texture that is not bound ends it too */
    int nstages = 0;
    u8 tex_kind[8];
    for (int i = 0; i < 8; i++) {
        tex_kind[i] = st->tex[i] ? (st->tex[i]->is_cube ? 2 : 1) : 0;
        if (nstages == i && st->tss[i][D3DTSS_COLOROP] != D3DTOP_DISABLE && !(stage_uses_texture(st->tss[i]) && !tex_kind[i])) nstages = i + 1;
    }
    if (vk) {
        memset(vk, 0, sizeof *vk);
        vk->positiont = (u8)decl_find(decl, D3DDECLUSAGE_POSITIONT, 0, NULL);
        vk->has_normal = (u8)decl_find(decl, D3DDECLUSAGE_NORMAL, 0, NULL);
        vk->has_diffuse = (u8)decl_find(decl, D3DDECLUSAGE_COLOR, 0, NULL);
        vk->has_specular = (u8)decl_find(decl, D3DDECLUSAGE_COLOR, 1, NULL);
        vk->has_psize = (u8)decl_find(decl, D3DDECLUSAGE_PSIZE, 0, NULL);
        for (int i = 0; i < 8; i++) { int ty = 0; if (decl_find(decl, D3DDECLUSAGE_TEXCOORD, i, &ty)) vk->tc_size[i] = (u8)tc_components(ty); }
        vk->lighting = (u8)(rs[D3DRS_LIGHTING] && !vk->positiont);
        vk->specular = (u8)(rs[D3DRS_SPECULARENABLE] != 0);
        if (vk->lighting) {
            vk->normalize = (u8)(rs[D3DRS_NORMALIZENORMALS] != 0);
            vk->local_viewer = (u8)(rs[D3DRS_LOCALVIEWER] != 0);
            int cv = rs[D3DRS_COLORVERTEX] != 0;
            #define SRC(rsid) (u8)(!cv ? D3DMCS_MATERIAL : (rs[rsid] == D3DMCS_COLOR1 && !vk->has_diffuse) || (rs[rsid] == D3DMCS_COLOR2 && !vk->has_specular) ? D3DMCS_MATERIAL : rs[rsid])
            vk->diffuse_src = SRC(D3DRS_DIFFUSEMATERIALSOURCE); vk->ambient_src = SRC(D3DRS_AMBIENTMATERIALSOURCE);
            vk->specular_src = SRC(D3DRS_SPECULARMATERIALSOURCE); vk->emissive_src = SRC(D3DRS_EMISSIVEMATERIALSOURCE);
            #undef SRC
            for (int i = 0; i < D3D9_MAX_LIGHTS && vk->nlights < 8; i++)
                if (st->light[i].enabled) vk->light_type[vk->nlights++] = (u8)st->light[i].l.Type;
        }
        if (fog_on && !vk->positiont) {
            if (table != D3DFOG_NONE) vk->fog = 0;
            else if (vfog != D3DFOG_NONE) { vk->fog = (u8)(vfog == D3DFOG_LINEAR ? 1 : vfog == D3DFOG_EXP ? 2 : 3); vk->range_fog = (u8)(rs[D3DRS_RANGEFOGENABLE] != 0); }
            else vk->fog = 4;
        } else if (fog_on && table == D3DFOG_NONE) vk->fog = 4;
        for (int i = 0; i < 8; i++) {
            DWORD tci = st->tss[i][D3DTSS_TEXCOORDINDEX], ttf = st->tss[i][D3DTSS_TEXTURETRANSFORMFLAGS];
            vk->tci[i] = (u8)(tci & 7); vk->tcgen[i] = (u8)((tci >> 16) & 7);
            if (vk->positiont) { vk->tcgen[i] = 0; continue; }
            vk->ttf[i] = (u8)((ttf & 0xFF) > 4 ? 0 : (ttf & 0xFF) == 1 ? 2 : (ttf & 0xFF));
            vk->ttf_proj[i] = (u8)((ttf & D3DTTFF_PROJECTED) != 0);
        }
        if (!vk->positiont) vk->clip_mask = (u8)(rs[D3DRS_CLIPPLANEENABLE] & 0x3F);
        vk->point_scale = (u8)(rs[D3DRS_POINTSCALEENABLE] && !vk->positiont);
    }
    if (pk) {
        memset(pk, 0, sizeof *pk);
        for (int i = 0; i < nstages; i++) {
            const DWORD *t = st->tss[i];
            pk->st[i].cop = (u8)t[D3DTSS_COLOROP]; pk->st[i].carg1 = (u8)t[D3DTSS_COLORARG1]; pk->st[i].carg2 = (u8)t[D3DTSS_COLORARG2]; pk->st[i].carg0 = (u8)t[D3DTSS_COLORARG0];
            pk->st[i].aop = (u8)t[D3DTSS_ALPHAOP]; pk->st[i].aarg1 = (u8)t[D3DTSS_ALPHAARG1]; pk->st[i].aarg2 = (u8)t[D3DTSS_ALPHAARG2]; pk->st[i].aarg0 = (u8)t[D3DTSS_ALPHAARG0];
            if (pk->st[i].aop == D3DTOP_DISABLE) { pk->st[i].aop = D3DTOP_SELECTARG1; pk->st[i].aarg1 = D3DTA_CURRENT; }
            /* an alpha argument that reads an unbound texture: Direct3D uses the diffuse alpha */
            if (!tex_kind[i]) {
                if ((pk->st[i].aarg1 & D3DTA_SELECTMASK) == D3DTA_TEXTURE) pk->st[i].aarg1 = D3DTA_DIFFUSE;
                if ((pk->st[i].aarg2 & D3DTA_SELECTMASK) == D3DTA_TEXTURE) pk->st[i].aarg2 = D3DTA_DIFFUSE;
            }
            pk->st[i].tex = tex_kind[i];
            pk->st[i].proj = (u8)((t[D3DTSS_TEXTURETRANSFORMFLAGS] & D3DTTFF_PROJECTED) ? (t[D3DTSS_TEXTURETRANSFORMFLAGS] & 0xFF) : 0);
            pk->st[i].result_temp = (u8)(t[D3DTSS_RESULTARG] == D3DTA_TEMP);
        }
        pk->specular = (u8)(rs[D3DRS_SPECULARENABLE] != 0);
        if (fog_on) pk->fog = (u8)(table == D3DFOG_LINEAR ? 2 : table == D3DFOG_EXP ? 3 : table == D3DFOG_EXP2 ? 4 : 1);
    }
}

/* ---- the vertex shader ---- */
char *d3d9_ff_vertex_source(const d3d9_ffv_key *k)
{
    sbuf b = { 0 };
    sb(&b, "#version 120\n"
           "attribute vec4 a_pos; attribute vec3 a_nrm; attribute vec4 a_dif; attribute vec4 a_spec; attribute float a_psize;\n"
           "attribute vec4 a_tc0; attribute vec4 a_tc1; attribute vec4 a_tc2; attribute vec4 a_tc3; attribute vec4 a_tc4; attribute vec4 a_tc5; attribute vec4 a_tc6; attribute vec4 a_tc7;\n"
           "uniform mat4 u_wv; uniform mat4 u_proj; uniform mat3 u_nrm; uniform vec4 u_ambient; uniform vec4 u_md; uniform vec4 u_ma; uniform vec4 u_ms; uniform vec4 u_me; uniform float u_power;\n"
           "uniform vec4 u_lpos[8]; uniform vec4 u_ldir[8]; uniform vec4 u_ldif[8]; uniform vec4 u_lspec[8]; uniform vec4 u_lamb[8]; uniform vec4 u_latt[8]; uniform vec4 u_lspot[8];\n"
           "uniform mat4 u_texmat[8]; uniform vec4 u_fog; uniform vec4 u_vp; uniform vec4 u_clip[6]; uniform vec4 u_psize;\n"
           "varying vec4 v_c0; varying vec4 v_c1; varying vec4 v_t0; varying vec4 v_t1; varying vec4 v_t2; varying vec4 v_t3; varying vec4 v_t4; varying vec4 v_t5; varying vec4 v_t6; varying vec4 v_t7; varying vec4 v_fog;\n"
           "void main() {\n");
    if (k->positiont) {
        sb(&b, " float w = a_pos.w != 0.0 ? 1.0 / a_pos.w : 1.0;\n"
               " gl_Position = vec4((a_pos.x - u_vp.x) * u_vp.z - 1.0, 1.0 - (a_pos.y - u_vp.y) * u_vp.w, a_pos.z, 1.0) * w;\n"
               " vec4 eye = vec4(0.0, 0.0, a_pos.z, 1.0); vec3 N = vec3(0.0, 0.0, -1.0);\n");
    } else {
        sb(&b, " vec4 eye = u_wv * vec4(a_pos.xyz, 1.0);\n gl_Position = u_proj * eye;\n");
        if (k->has_normal) sb(&b, " vec3 N = u_nrm * a_nrm;\n%s", k->normalize ? " N = normalize(N);\n" : "");
        else sb(&b, " vec3 N = vec3(0.0, 0.0, 0.0);\n");
    }
    const char *vdif = k->has_diffuse ? "a_dif" : "vec4(1.0)", *vspec = k->has_specular ? "a_spec" : "vec4(0.0)";
    if (k->lighting) {
        #define MSRC(src, mat) ((src) == D3DMCS_COLOR1 ? "a_dif" : (src) == D3DMCS_COLOR2 ? "a_spec" : (mat))
        sb(&b, " vec4 Cd = %s; vec4 Ca = %s; vec4 Cs = %s; vec4 Ce = %s;\n", MSRC(k->diffuse_src, "u_md"), MSRC(k->ambient_src, "u_ma"), MSRC(k->specular_src, "u_ms"), MSRC(k->emissive_src, "u_me"));
        #undef MSRC
        sb(&b, " vec3 amb = u_ambient.rgb; vec3 dif = vec3(0.0); vec3 spc = vec3(0.0);\n");
        sb(&b, " vec3 V = %s;\n", k->local_viewer ? "normalize(-eye.xyz)" : "vec3(0.0, 0.0, -1.0)");
        for (int i = 0; i < k->nlights; i++) {
            sb(&b, " {\n");
            if (k->light_type[i] == D3DLIGHT_DIRECTIONAL) sb(&b, "  vec3 L = -u_ldir[%d].xyz; float att = 1.0;\n", i);
            else {
                sb(&b, "  vec3 L = u_lpos[%d].xyz - eye.xyz; float d = length(L); L = L / max(d, 1e-12);\n"
                       "  float att = d > u_latt[%d].w ? 0.0 : 1.0 / (u_latt[%d].x + u_latt[%d].y * d + u_latt[%d].z * d * d);\n", i, i, i, i, i);
                if (k->light_type[i] == D3DLIGHT_SPOT)
                    sb(&b, "  float rho = dot(-L, u_ldir[%d].xyz);\n"
                           "  if (rho <= u_lspot[%d].y) att = 0.0; else if (rho < u_lspot[%d].x) att *= pow((rho - u_lspot[%d].y) / (u_lspot[%d].x - u_lspot[%d].y), u_lspot[%d].z);\n", i, i, i, i, i, i, i);
            }
            sb(&b, "  float nl = max(dot(N, L), 0.0);\n  amb += u_lamb[%d].rgb * att; dif += u_ldif[%d].rgb * (nl * att);\n", i, i);
            if (k->specular) sb(&b, "  if (nl > 0.0) { float nh = dot(N, normalize(L + V)); if (nh > 0.0) spc += u_lspec[%d].rgb * (pow(nh, u_power) * att); }\n", i);
            sb(&b, " }\n");
        }
        sb(&b, " v_c0 = clamp(vec4(Ce.rgb + Ca.rgb * amb + Cd.rgb * dif, Cd.a), 0.0, 1.0);\n v_c1 = clamp(vec4(Cs.rgb * spc, %s.a), 0.0, 1.0);\n", vspec);
    } else sb(&b, " v_c0 = clamp(%s, 0.0, 1.0);\n v_c1 = clamp(%s, 0.0, 1.0);\n", vdif, vspec);
    /* texture coordinates of each stage */
    for (int i = 0; i < 8; i++) {
        int set = k->tci[i], n = k->tc_size[set];
        char src[160];
        switch (k->tcgen[i]) {
        case 1: pgl_snprintf(src, sizeof src, "vec4(N, 1.0)"); n = 3; break;
        case 2: pgl_snprintf(src, sizeof src, "vec4(eye.xyz, 1.0)"); n = 3; break;
        case 3: pgl_snprintf(src, sizeof src, "vec4(reflect(normalize(eye.xyz), N), 1.0)"); n = 3; break;
        case 4: pgl_snprintf(src, sizeof src, "vec4(N.x * 0.5 + 0.5, N.y * 0.5 + 0.5, 0.0, 1.0)"); n = 2; break;
        default:
            if (!n) pgl_snprintf(src, sizeof src, "vec4(0.0, 0.0, 0.0, 1.0)");
            /* Direct3D's quirk: with a transform, the component after the last one of the set is 1 */
            else if (k->ttf[i] && n == 1) pgl_snprintf(src, sizeof src, "vec4(a_tc%d.x, 1.0, 0.0, 0.0)", set);
            else if (k->ttf[i] && n == 2) pgl_snprintf(src, sizeof src, "vec4(a_tc%d.xy, 1.0, 0.0)", set);
            else if (k->ttf[i] && n == 3) pgl_snprintf(src, sizeof src, "vec4(a_tc%d.xyz, 1.0)", set);
            else if (n == 1) pgl_snprintf(src, sizeof src, "vec4(a_tc%d.x, 0.0, 0.0, 1.0)", set);
            else if (n == 2) pgl_snprintf(src, sizeof src, "vec4(a_tc%d.xy, 0.0, 1.0)", set);
            else if (n == 3) pgl_snprintf(src, sizeof src, "vec4(a_tc%d.xyz, 1.0)", set);
            else pgl_snprintf(src, sizeof src, "a_tc%d", set);
        }
        if (k->ttf[i]) sb(&b, " v_t%d = u_texmat[%d] * %s;\n", i, i, src);
        else sb(&b, " v_t%d = %s;\n", i, src);
    }
    /* fog factor in v_fog.x; .y is the specular alpha Direct3D uses when no fog mode is set */
    switch (k->fog) {
    case 1: sb(&b, " float fd = %s;\n v_fog = vec4((u_fog.y - fd) * u_fog.w);\n", k->range_fog ? "length(eye.xyz)" : "abs(eye.z)"); break;
    case 2: sb(&b, " float fd = %s;\n v_fog = vec4(exp(-fd * u_fog.z));\n", k->range_fog ? "length(eye.xyz)" : "abs(eye.z)"); break;
    case 3: sb(&b, " float fd = %s * u_fog.z;\n v_fog = vec4(exp(-fd * fd));\n", k->range_fog ? "length(eye.xyz)" : "abs(eye.z)"); break;
    case 4: sb(&b, " v_fog = vec4(%s.a);\n", vspec); break;
    default: sb(&b, " v_fog = vec4(1.0);\n"); break;
    }
    if (k->point_scale) sb(&b, " float pd = length(eye.xyz);\n gl_PointSize = clamp(u_vp.w * %s * inversesqrt(u_psize.y + u_psize.z * pd + u_psize.w * pd * pd), 1.0, 256.0);\n", k->has_psize ? "a_psize" : "u_psize.x");
    else sb(&b, " gl_PointSize = %s;\n", k->has_psize ? "a_psize" : "u_psize.x");
    for (int i = 0; i < 6; i++) if (k->clip_mask & (1 << i)) sb(&b, " gl_ClipDistance[%d] = dot(eye, u_clip[%d]);\n", i, i);
    sb(&b, "}\n");
    return b.s;
}

/* ---- the pixel shader ---- */
static void arg(char *out, size_t n, int a, int stage, int alpha, const d3d9_ffp_key *k)
{
    const char *base;
    char t[24];
    switch (a & D3DTA_SELECTMASK) {
    case D3DTA_DIFFUSE: base = "v_c0"; break;
    case D3DTA_CURRENT: base = stage == 0 ? "v_c0" : "cur"; break;
    case D3DTA_TEXTURE: if (k->st[stage].tex) { pgl_snprintf(t, sizeof t, "t%d", stage); base = t; } else base = "vec4(0.0, 0.0, 0.0, 1.0)"; break;
    case D3DTA_TFACTOR: base = "u_tfactor"; break;
    case D3DTA_SPECULAR: base = "v_c1"; break;
    case D3DTA_TEMP: base = "tmpr"; break;
    case D3DTA_CONSTANT: pgl_snprintf(t, sizeof t, "u_stconst[%d]", stage); base = t; break;
    default: base = "vec4(0.0)"; break;
    }
    const char *sel = alpha ? ".a" : (a & D3DTA_ALPHAREPLICATE) ? ".aaa" : ".rgb";
    if (a & D3DTA_COMPLEMENT) pgl_snprintf(out, n, "(1.0 - %s%s)", base, sel);
    else pgl_snprintf(out, n, "%s%s", base, sel);
}
static void op_expr(sbuf *b, const char *dst, int op, const char *a1, const char *a2, const char *a0, int stage, int alpha, const d3d9_ffp_key *k)
{
    const char *zero = alpha ? "0.0" : "vec3(0.0)";
    char tx[8];
    pgl_snprintf(tx, sizeof tx, k->st[stage].tex ? "t%d" : "v_c0", stage);
    switch (op) {
    case D3DTOP_SELECTARG1: sb(b, " %s = %s;\n", dst, a1); break;
    case D3DTOP_SELECTARG2: sb(b, " %s = %s;\n", dst, a2); break;
    case D3DTOP_MODULATE: sb(b, " %s = %s * %s;\n", dst, a1, a2); break;
    case D3DTOP_MODULATE2X: sb(b, " %s = %s * %s * 2.0;\n", dst, a1, a2); break;
    case D3DTOP_MODULATE4X: sb(b, " %s = %s * %s * 4.0;\n", dst, a1, a2); break;
    case D3DTOP_ADD: sb(b, " %s = %s + %s;\n", dst, a1, a2); break;
    case D3DTOP_ADDSIGNED: sb(b, " %s = %s + %s - 0.5;\n", dst, a1, a2); break;
    case D3DTOP_ADDSIGNED2X: sb(b, " %s = (%s + %s - 0.5) * 2.0;\n", dst, a1, a2); break;
    case D3DTOP_SUBTRACT: sb(b, " %s = %s - %s;\n", dst, a1, a2); break;
    case D3DTOP_ADDSMOOTH: sb(b, " %s = %s + %s - %s * %s;\n", dst, a1, a2, a1, a2); break;
    case D3DTOP_BLENDDIFFUSEALPHA: sb(b, " %s = mix(%s, %s, v_c0.a);\n", dst, a2, a1); break;
    case D3DTOP_BLENDTEXTUREALPHA: sb(b, " %s = mix(%s, %s, %s.a);\n", dst, a2, a1, tx); break;
    case D3DTOP_BLENDFACTORALPHA: sb(b, " %s = mix(%s, %s, u_tfactor.a);\n", dst, a2, a1); break;
    case D3DTOP_BLENDTEXTUREALPHAPM: sb(b, " %s = %s + %s * (1.0 - %s.a);\n", dst, a1, a2, tx); break;
    case D3DTOP_BLENDCURRENTALPHA: sb(b, " %s = mix(%s, %s, %s.a);\n", dst, a2, a1, stage ? "cur" : "v_c0"); break;
    case D3DTOP_PREMODULATE: sb(b, " %s = %s;\n", dst, a1); break;
    case D3DTOP_MODULATEALPHA_ADDCOLOR: if (alpha) sb(b, " %s = %s;\n", dst, a1); else sb(b, " %s = %s + %s * %s.a;\n", dst, a1, a2, stage ? "cur" : "v_c0"); break;
    case D3DTOP_MODULATECOLOR_ADDALPHA: if (alpha) sb(b, " %s = %s;\n", dst, a1); else sb(b, " %s = %s * %s + %s.a;\n", dst, a1, a2, stage ? "cur" : "v_c0"); break;
    case D3DTOP_MODULATEINVALPHA_ADDCOLOR: if (alpha) sb(b, " %s = %s;\n", dst, a1); else sb(b, " %s = %s + %s * (1.0 - %s.a);\n", dst, a1, a2, stage ? "cur" : "v_c0"); break;
    case D3DTOP_MODULATEINVCOLOR_ADDALPHA: if (alpha) sb(b, " %s = %s;\n", dst, a1); else sb(b, " %s = (1.0 - %s) * %s + %s.a;\n", dst, a1, a2, stage ? "cur" : "v_c0"); break;
    case D3DTOP_DOTPRODUCT3:
        if (alpha) sb(b, " %s = %s;\n", dst, a1);
        else sb(b, " %s = vec3(clamp(dot(%s - 0.5, %s - 0.5) * 4.0, 0.0, 1.0));\n", dst, a1, a2);
        break;
    case D3DTOP_MULTIPLYADD: sb(b, " %s = %s + %s * %s;\n", dst, a0, a1, a2); break;
    case D3DTOP_LERP: sb(b, " %s = mix(%s, %s, %s);\n", dst, a2, a1, a0); break;
    default: sb(b, " %s = %s;\n", dst, op == D3DTOP_DISABLE ? (alpha ? "cur.a" : "cur.rgb") : zero); break;      /* bump mapping: not supported, black */
    }
}

char *d3d9_ff_pixel_source(const d3d9_ffp_key *k)
{
    sbuf b = { 0 };
    sb(&b, "#version 120\n"
           "varying vec4 v_c0; varying vec4 v_c1; varying vec4 v_fog;\n"
           "uniform vec4 u_tfactor; uniform vec4 u_stconst[8]; uniform vec4 u_fog; uniform vec4 u_fogcolor;\n");
    for (int i = 0; i < 8; i++) if (k->st[i].cop && k->st[i].cop != D3DTOP_DISABLE && k->st[i].tex)
        sb(&b, "varying vec4 v_t%d; uniform %s u_tex%d;\n", i, k->st[i].tex == 2 ? "samplerCube" : "sampler2D", i);
    sb(&b, "void main() {\n vec4 cur = v_c0; vec4 tmpr = vec4(0.0); vec3 rc; float ra;\n");
    for (int i = 0; i < 8; i++) {
        if (!k->st[i].cop || k->st[i].cop == D3DTOP_DISABLE) break;
        if (k->st[i].tex == 2) sb(&b, " vec4 t%d = textureCube(u_tex%d, v_t%d.xyz);\n", i, i, i);
        else if (k->st[i].tex) {
            if (k->st[i].proj >= 2) sb(&b, " vec4 t%d = texture2D(u_tex%d, v_t%d.xy / v_t%d.%c);\n", i, i, i, i, "xyzw"[(k->st[i].proj > 4 ? 4 : k->st[i].proj) - 1]);
            else sb(&b, " vec4 t%d = texture2D(u_tex%d, v_t%d.xy);\n", i, i, i);
        }
        char c1[64], c2[64], c0[64], a1[64], a2[64], a0[64];
        arg(c1, sizeof c1, k->st[i].carg1, i, 0, k); arg(c2, sizeof c2, k->st[i].carg2, i, 0, k); arg(c0, sizeof c0, k->st[i].carg0, i, 0, k);
        arg(a1, sizeof a1, k->st[i].aarg1, i, 1, k); arg(a2, sizeof a2, k->st[i].aarg2, i, 1, k); arg(a0, sizeof a0, k->st[i].aarg0, i, 1, k);
        op_expr(&b, "rc", k->st[i].cop, c1, c2, c0, i, 0, k);
        op_expr(&b, "ra", k->st[i].aop, a1, a2, a0, i, 1, k);
        /* DOTPRODUCT3 as the colour operation also replaces the alpha */
        if (k->st[i].cop == D3DTOP_DOTPRODUCT3) sb(&b, " ra = rc.r;\n");
        sb(&b, " %s = clamp(vec4(rc, ra), 0.0, 1.0);\n", k->st[i].result_temp ? "tmpr" : "cur");
    }
    if (k->specular) sb(&b, " cur.rgb += v_c1.rgb;\n");
    switch (k->fog) {
    case 1: sb(&b, " cur.rgb = mix(u_fogcolor.rgb, cur.rgb, clamp(v_fog.x, 0.0, 1.0));\n"); break;
    case 2: sb(&b, " cur.rgb = mix(u_fogcolor.rgb, cur.rgb, clamp((u_fog.y - gl_FragCoord.z) * u_fog.w, 0.0, 1.0));\n"); break;
    case 3: sb(&b, " cur.rgb = mix(u_fogcolor.rgb, cur.rgb, clamp(exp(-gl_FragCoord.z * u_fog.z), 0.0, 1.0));\n"); break;
    case 4: sb(&b, " float fz = gl_FragCoord.z * u_fog.z;\n cur.rgb = mix(u_fogcolor.rgb, cur.rgb, clamp(exp(-fz * fz), 0.0, 1.0));\n"); break;
    }
    sb(&b, " gl_FragColor = cur;\n}\n");
    return b.s;
}

/* ---- uniforms ---- */
static void mat_mul(const float *a, const float *b, float *o)      /* row-major, Direct3D order: o = a * b */
{
    float t[16];
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) t[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
    memcpy(o, t, sizeof t);
}
static void color4(float *o, const D3DCOLORVALUE *c) { o[0] = c->r; o[1] = c->g; o[2] = c->b; o[3] = c->a; }
static void dcolor(float *o, D3DCOLOR c) { o[0] = (float)((c >> 16) & 255) / 255.0f; o[1] = (float)((c >> 8) & 255) / 255.0f; o[2] = (float)(c & 255) / 255.0f; o[3] = (float)(c >> 24) / 255.0f; }
static float fbits(DWORD v) { float f; memcpy(&f, &v, 4); return f; }

void d3d9_ff_uniforms(d3d9_device *dev, const d3d9_prog *p, float (*U)[4])
{
    const d3d9_state *st = &dev->st;
    const DWORD *rs = st->rs;
    float wv[16];
    const float *view = &st->view.m[0][0];
    mat_mul(&st->world[0].m[0][0], view, wv);
    #define HAS(u) ((u) >= 0)
    if (HAS(p->u_wv)) memcpy(U[p->u_wv], wv, 64);
    if (HAS(p->u_proj)) memcpy(U[p->u_proj], &st->proj, 64);
    if (HAS(p->u_nrm)) {
        /* normals: the inverse transpose of the upper 3x3 of world * view, as a GLSL mat3 (columns = Direct3D rows of the transform we want) */
        float m[16], inv[16];
        for (int i = 0; i < 16; i++) m[i] = wv[i];
        m[3] = m[7] = m[11] = 0; m[12] = m[13] = m[14] = 0; m[15] = 1;
        extern float sw_mat_inverse(const float *m, float *out, int n);
        if (sw_mat_inverse(m, inv, 4) == 0.0f) memcpy(inv, m, sizeof inv);
        /* n' = n * transpose(inverse(M)): row vector times transpose(inv) -> as GLSL: mat3 with columns = rows of transpose(inv) = columns of inv */
        for (int c = 0; c < 3; c++) { U[p->u_nrm + c][0] = inv[0 * 4 + c]; U[p->u_nrm + c][1] = inv[1 * 4 + c]; U[p->u_nrm + c][2] = inv[2 * 4 + c]; U[p->u_nrm + c][3] = 0; }
    }
    if (HAS(p->u_ambient)) dcolor(U[p->u_ambient], rs[D3DRS_AMBIENT]);
    if (HAS(p->u_md)) color4(U[p->u_md], &st->material.Diffuse);
    if (HAS(p->u_ma)) color4(U[p->u_ma], &st->material.Ambient);
    if (HAS(p->u_ms)) color4(U[p->u_ms], &st->material.Specular);
    if (HAS(p->u_me)) color4(U[p->u_me], &st->material.Emissive);
    if (HAS(p->u_power)) U[p->u_power][0] = st->material.Power;
    int n = 0;
    for (int i = 0; i < D3D9_MAX_LIGHTS && n < 8; i++) {
        if (!st->light[i].enabled) continue;
        const D3DLIGHT9 *l = &st->light[i].l;
        if (HAS(p->u_lpos)) { float *o = U[p->u_lpos + n]; for (int c = 0; c < 3; c++) o[c] = l->Position.x * view[c] + l->Position.y * view[4 + c] + l->Position.z * view[8 + c] + view[12 + c]; o[3] = 1; }
        if (HAS(p->u_ldir)) {
            float *o = U[p->u_ldir + n], len;
            for (int c = 0; c < 3; c++) o[c] = l->Direction.x * view[c] + l->Direction.y * view[4 + c] + l->Direction.z * view[8 + c];
            len = pgl_sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
            if (len > 0) { o[0] /= len; o[1] /= len; o[2] /= len; }
            o[3] = 0;
        }
        if (HAS(p->u_ldif)) color4(U[p->u_ldif + n], &l->Diffuse);
        if (HAS(p->u_lspec)) color4(U[p->u_lspec + n], &l->Specular);
        if (HAS(p->u_lamb)) color4(U[p->u_lamb + n], &l->Ambient);
        if (HAS(p->u_latt)) { float *o = U[p->u_latt + n]; o[0] = l->Attenuation0; o[1] = l->Attenuation1; o[2] = l->Attenuation2; o[3] = l->Range; }
        if (HAS(p->u_lspot)) { float *o = U[p->u_lspot + n]; o[0] = pgl_cos(l->Theta * 0.5f); o[1] = pgl_cos(l->Phi * 0.5f); o[2] = l->Falloff; o[3] = 0; }
        n++;
    }
    if (HAS(p->u_texmat)) for (int i = 0; i < 8; i++) memcpy(U[p->u_texmat + i * 4], &st->texmat[i], 64);
    if (HAS(p->u_fog)) {
        float s = fbits(rs[D3DRS_FOGSTART]), e = fbits(rs[D3DRS_FOGEND]);
        U[p->u_fog][0] = s; U[p->u_fog][1] = e; U[p->u_fog][2] = fbits(rs[D3DRS_FOGDENSITY]); U[p->u_fog][3] = e != s ? 1.0f / (e - s) : 0.0f;
    }
    if (HAS(p->u_fogcolor)) dcolor(U[p->u_fogcolor], rs[D3DRS_FOGCOLOR]);
    if (HAS(p->u_tfactor)) dcolor(U[p->u_tfactor], rs[D3DRS_TEXTUREFACTOR]);
    if (HAS(p->u_vp)) { U[p->u_vp][0] = (float)st->vp.X; U[p->u_vp][1] = (float)st->vp.Y; U[p->u_vp][2] = 2.0f / (float)(st->vp.Width ? st->vp.Width : 1); U[p->u_vp][3] = 2.0f / (float)(st->vp.Height ? st->vp.Height : 1); }
    if (HAS(p->u_clip)) {
        /* planes are given in world space: p_eye = p_world * transpose(inverse(view)) */
        float inv[16];
        extern float sw_mat_inverse(const float *m, float *out, int n);
        if (sw_mat_inverse(view, inv, 4) == 0.0f) memset(inv, 0, sizeof inv);
        for (int i = 0; i < 6; i++) for (int c = 0; c < 4; c++) U[p->u_clip + i][c] = inv[c * 4] * st->clip[i][0] + inv[c * 4 + 1] * st->clip[i][1] + inv[c * 4 + 2] * st->clip[i][2] + inv[c * 4 + 3] * st->clip[i][3];
    }
    if (HAS(p->u_psize)) {
        float *o = U[p->u_psize];
        o[0] = fbits(rs[D3DRS_POINTSIZE]); o[1] = fbits(rs[D3DRS_POINTSCALE_A]); o[2] = fbits(rs[D3DRS_POINTSCALE_B]); o[3] = fbits(rs[D3DRS_POINTSCALE_C]);
        if (rs[D3DRS_POINTSCALEENABLE] && HAS(p->u_vp)) U[p->u_vp][3] = (float)st->vp.Height;
    }
    for (int i = 0; i < 8; i++) {
        if (HAS(p->u_tex[i])) U[p->u_tex[i]][0] = (float)i;
        if (HAS(p->u_stconst[i])) dcolor(U[p->u_stconst[i]], st->tss[i][D3DTSS_CONSTANT]);
    }
    #undef HAS
}
