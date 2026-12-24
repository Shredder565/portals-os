/*
 * d3d9_draw.c - drawing: the device state becomes one pgl_draw_state and
 * one pgl_draw for the driver (drv.h), exactly what opengl32.dll hands it.
 *
 *   - programs: a vertex half and a pixel half, each either a translated
 *     shader (sm3_ir.c) or fixed-function GLSL (d3d9_ff.c), joined through
 *     the canonical varying slots of sm3_ir.h into one glsl_program and
 *     cached (d3d9_prog);
 *   - uniforms: the shader constants at their fixed slots (d3d9_layout),
 *     the fixed-function uniforms behind them;
 *   - vertices: the declaration's elements are converted to float[4]
 *     streams for the attribute sources the program reads (shader input
 *     registers by usage, or the fixed-function attributes);
 *   - render states -> rasteriser / depth / stencil / blend state, sampler
 *     states -> pgl_sampler, in GL's vocabulary (the driver interface's).
 */
#include "d3d9_priv.h"

const sm3_layout d3d9_layout = { 0, 256, 272, 288, 512, 528, 560, 544, 564, 565 };

/* ==== programs =========================================================== */
static void prog_free(d3d9_device *dev, d3d9_prog *p)
{
    if (!p->used) return;
    dev->drv->program_destroy(dev->drv, p->dp);
    if (p->ff && p->ff != p->gp) glsl_program_free(p->ff);
    glsl_program_free(p->gp);
    memset(p, 0, sizeof *p);
}
void d3d9_progs_flush(d3d9_device *dev, int shader_id)
{
    for (int i = 0; i < D3D9_PROG_CACHE; i++) {
        d3d9_prog *p = &dev->progs[i];
        if (p->used && (!shader_id || p->vs_id == shader_id || p->ps_id == shader_id)) prog_free(dev, p);
    }
}

static const char stub_vs_src[] =
    "#version 120\nvarying vec4 v_c0; varying vec4 v_c1; varying vec4 v_t0; varying vec4 v_t1; varying vec4 v_t2; varying vec4 v_t3; varying vec4 v_t4; varying vec4 v_t5;"
    " varying vec4 v_t6; varying vec4 v_t7; varying vec4 v_fog;\n"
    "void main() { v_c0 = v_c1 = v_t0 = v_t1 = v_t2 = v_t3 = v_t4 = v_t5 = v_t6 = v_t7 = v_fog = vec4(0.0); gl_Position = vec4(0.0); }\n";
static const char stub_fs_src[] =
    "#version 120\nvarying vec4 v_c0; varying vec4 v_c1; varying vec4 v_t0; varying vec4 v_t1; varying vec4 v_t2; varying vec4 v_t3; varying vec4 v_t4; varying vec4 v_t5;"
    " varying vec4 v_t6; varying vec4 v_t7; varying vec4 v_fog;\n"
    "void main() { gl_FragColor = v_c0 + v_c1 + v_t0 + v_t1 + v_t2 + v_t3 + v_t4 + v_t5 + v_t6 + v_t7 + v_fog; }\n";

static int ff_slot(const glsl_program *ff, const char *name, int base)
{
    int e, i = glsl_find_uniform(ff, name, &e);
    return i < 0 ? -1 : ff->uniforms[i].slot + base;
}
static int canon_of_name(const char *name)
{
    for (int k = 0; k < SM3_V_COUNT; k++) if (d3d9_ff_vary_names[k] && !strcmp(d3d9_ff_vary_names[k], name)) return k;
    return -1;
}
static int ff_vs_reg(const glsl_program *ff, int canon)
{
    if (!d3d9_ff_vary_names[canon]) return -1;
    for (int s = 0; s < ff->nvary; s++) if (!strcmp(ff->vary_name[s], d3d9_ff_vary_names[canon])) return ff->vary[s].reg;
    return -1;
}

static int prog_build(d3d9_device *dev, d3d9_prog *p)
{
    const sm3_shader *vs = p->vtr, *ps = p->ptr;
    glsl_program *ff = NULL;
    if (!vs || !ps) {
        char *vsrc = vs ? NULL : d3d9_ff_vertex_source(&p->vkey), *fsrc = ps ? NULL : d3d9_ff_pixel_source(&p->pkey), *log = NULL, *l2 = NULL, *l3 = NULL;
        if (!dev->stub_vs) dev->stub_vs = glsl_compile(GLSL_VERTEX, stub_vs_src, NULL);
        if (!dev->stub_fs) dev->stub_fs = glsl_compile(GLSL_FRAGMENT, stub_fs_src, NULL);
        glsl_shader *v = vsrc ? glsl_compile(GLSL_VERTEX, vsrc, &log) : dev->stub_vs, *f = fsrc ? glsl_compile(GLSL_FRAGMENT, fsrc, &l2) : dev->stub_fs;
        if (v && f) ff = glsl_link(v, f, d3d9_ff_attribs, NULL, &l3);
        if (!ff) {
            OutputDebugStringA("d3d9: the fixed-function shader does not build: ");
            OutputDebugStringA(log && *log ? log : l2 && *l2 ? l2 : l3 ? l3 : "?"); OutputDebugStringA("\n");
        }
        if (vsrc) glsl_shader_free(v);
        if (fsrc) glsl_shader_free(f);
        free(vsrc); free(fsrc); free(log); free(l2); free(l3);
        if (!ff) return 0;
    }
    glsl_program *gp;
    if (!vs && !ps) { gp = ff; p->ff_base = 0; gp->frag_broadcast = 0; }
    else {
        int base = D3D9_FF_BASE;
        gp = pgl_program_new();
        p->ff_base = base;
        if (vs) {
            ir_clone(&gp->vs, &vs->ir, 0);
            for (int i = 0; i < vs->nin; i++) { gp->vs_in[gp->nvs_in].reg = vs->in[i].reg; gp->vs_in[gp->nvs_in].src = (u8)vs->in[i].reg; gp->nvs_in++; }
            gp->pos_reg = vs->pos_reg; gp->psize_reg = vs->psize_reg;
        } else {
            ir_clone(&gp->vs, &ff->vs, base);
            memcpy(gp->vs_in, ff->vs_in, sizeof gp->vs_in); gp->nvs_in = ff->nvs_in;
            gp->pos_reg = ff->pos_reg; gp->psize_reg = ff->psize_reg; gp->clipdist_reg = ff->clipdist_reg; gp->nclipdist = ff->nclipdist;
        }
        /* the varyings the pixel half reads, by canonical slot */
        int compact[SM3_V_COUNT], n = 0;
        for (int k = 0; k < SM3_V_COUNT; k++) compact[k] = -1;
        #define NEED(k) do { if ((k) >= 0 && (k) < SM3_V_COUNT && compact[k] < 0) compact[k] = n++; } while (0)
        if (ps) { for (int i = 0; i < ps->nps_in; i++) if (ps->ps_in[i].src < PGL_FIN_FRAGCOORD) NEED(ps->ps_in[i].src); }
        else for (int i = 0; i < ff->nfs_in; i++) if (ff->fs_in[i].src < PGL_FIN_FRAGCOORD) { int k = canon_of_name(ff->vary_name[ff->fs_in[i].src]); NEED(k); }
        #undef NEED
        for (int k = 0; k < SM3_V_COUNT; k++) if (compact[k] >= 0) {
            int j = compact[k];
            gp->vary[j].reg = (s16)(vs ? vs->out[k] : ff_vs_reg(ff, k));
            gp->vary[j].back = -1; gp->vary[j].ncomp = 4;
            gp->vary[j].flags = (u8)(k < 2 ? PGL_VARY_COLOR : 0);
        }
        gp->nvary = n;
        if (ps) {
            ir_clone(&gp->fs, &ps->ir, 0);
            for (int i = 0; i < ps->nps_in; i++) {
                gp->fs_in[gp->nfs_in].reg = ps->ps_in[i].reg;
                gp->fs_in[gp->nfs_in].src = (s16)(ps->ps_in[i].src >= PGL_FIN_FRAGCOORD ? ps->ps_in[i].src : compact[ps->ps_in[i].src]);
                gp->nfs_in++;
            }
            for (int i = 0; i < 4; i++) gp->color_reg[i] = ps->color_reg[i];
            gp->depth_reg = ps->depth_reg;
        } else {
            ir_clone(&gp->fs, &ff->fs, base);
            for (int i = 0; i < ff->nfs_in; i++) {
                int src = ff->fs_in[i].src;
                if (src < PGL_FIN_FRAGCOORD) { int k = canon_of_name(ff->vary_name[src]); if (k < 0) continue; src = compact[k]; }
                gp->fs_in[gp->nfs_in].reg = ff->fs_in[i].reg; gp->fs_in[gp->nfs_in].src = (s16)src; gp->nfs_in++;
            }
            gp->color_reg[0] = ff->color_reg[0]; gp->depth_reg = ff->depth_reg;
        }
        gp->nslots = ff ? base + ff->nslots : base;
    }
    p->gp = gp; p->ff = ff; p->nslots = gp->nslots;
    p->dp = dev->drv->program_create(dev->drv, gp);
    #define U(field, name) p->field = ff ? ff_slot(ff, name, p->ff_base) : -1
    U(u_wv, "u_wv"); U(u_proj, "u_proj"); U(u_nrm, "u_nrm"); U(u_ambient, "u_ambient"); U(u_md, "u_md"); U(u_ma, "u_ma"); U(u_ms, "u_ms"); U(u_me, "u_me"); U(u_power, "u_power");
    U(u_lpos, "u_lpos"); U(u_ldir, "u_ldir"); U(u_ldif, "u_ldif"); U(u_lspec, "u_lspec"); U(u_lamb, "u_lamb"); U(u_latt, "u_latt"); U(u_lspot, "u_lspot");
    U(u_texmat, "u_texmat"); U(u_fog, "u_fog"); U(u_fogcolor, "u_fogcolor"); U(u_tfactor, "u_tfactor"); U(u_vp, "u_vp"); U(u_clip, "u_clip"); U(u_psize, "u_psize");
    for (int i = 0; i < 8; i++) {
        char nm[16];
        pgl_snprintf(nm, sizeof nm, "u_tex%d", i);
        U(u_tex[i], nm);
        p->u_stconst[i] = -1;
    }
    U(u_stconst[0], "u_stconst");
    if (p->u_stconst[0] >= 0) for (int i = 1; i < 8; i++) p->u_stconst[i] = p->u_stconst[0] + i;
    #undef U
    return p->dp != NULL;
}

static d3d9_prog *prog_get(d3d9_device *dev, const sm3_shader *vtr, int vs_id, const d3d9_ffv_key *vk, const sm3_shader *ptr, int ps_id, const d3d9_ffp_key *pk)
{
    d3d9_prog *slot = NULL, *oldest = NULL;
    for (int i = 0; i < D3D9_PROG_CACHE; i++) {
        d3d9_prog *p = &dev->progs[i];
        if (!p->used) { if (!slot) slot = p; continue; }
        if (p->vs_id == vs_id && p->ps_id == ps_id && (vs_id || !memcmp(&p->vkey, vk, sizeof *vk)) && (ps_id || !memcmp(&p->pkey, pk, sizeof *pk))) { p->stamp = ++dev->prog_stamp; return p; }
        if (!oldest || p->stamp < oldest->stamp) oldest = p;
    }
    if (!slot) { dev->drv->flush(dev->drv); prog_free(dev, oldest); slot = oldest; }
    memset(slot, 0, sizeof *slot);
    slot->vs_id = vs_id; slot->ps_id = ps_id; slot->vtr = vtr; slot->ptr = ptr;
    if (!vs_id) slot->vkey = *vk;
    if (!ps_id) slot->pkey = *pk;
    slot->used = 1; slot->stamp = ++dev->prog_stamp;
    if (!prog_build(dev, slot)) { if (slot->gp) glsl_program_free(slot->gp); memset(slot, 0, sizeof *slot); return NULL; }
    return slot;
}

/* ==== render state -> draw state ========================================= */
static float fbits(DWORD v) { float f; memcpy(&f, &v, 4); return f; }
static u16 gl_cmp(DWORD f) { return (u16)(f >= D3DCMP_NEVER && f <= D3DCMP_ALWAYS ? GL_NEVER + (f - 1) : GL_ALWAYS); }
static u16 gl_stencil_op(DWORD o)
{
    static const u16 t[9] = { GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
    return o <= 8 ? t[o] : GL_KEEP;
}
static u16 gl_blend(DWORD b, int dst)
{
    switch (b) {
    case D3DBLEND_ZERO: return GL_ZERO;
    case D3DBLEND_ONE: return GL_ONE;
    case D3DBLEND_SRCCOLOR: return GL_SRC_COLOR;
    case D3DBLEND_INVSRCCOLOR: return GL_ONE_MINUS_SRC_COLOR;
    case D3DBLEND_SRCALPHA: return GL_SRC_ALPHA;
    case D3DBLEND_INVSRCALPHA: return GL_ONE_MINUS_SRC_ALPHA;
    case D3DBLEND_DESTALPHA: return GL_DST_ALPHA;
    case D3DBLEND_INVDESTALPHA: return GL_ONE_MINUS_DST_ALPHA;
    case D3DBLEND_DESTCOLOR: return GL_DST_COLOR;
    case D3DBLEND_INVDESTCOLOR: return GL_ONE_MINUS_DST_COLOR;
    case D3DBLEND_SRCALPHASAT: return GL_SRC_ALPHA_SATURATE;
    case D3DBLEND_BOTHSRCALPHA: return dst ? GL_ONE_MINUS_SRC_ALPHA : GL_SRC_ALPHA;
    case D3DBLEND_BOTHINVSRCALPHA: return dst ? GL_SRC_ALPHA : GL_ONE_MINUS_SRC_ALPHA;
    case D3DBLEND_BLENDFACTOR: return GL_CONSTANT_COLOR;
    case D3DBLEND_INVBLENDFACTOR: return GL_ONE_MINUS_CONSTANT_COLOR;
    }
    return dst ? GL_ZERO : GL_ONE;
}
static u16 gl_blend_op(DWORD o)
{
    switch (o) {
    case D3DBLENDOP_SUBTRACT: return GL_FUNC_SUBTRACT;
    case D3DBLENDOP_REVSUBTRACT: return GL_FUNC_REVERSE_SUBTRACT;
    case D3DBLENDOP_MIN: return GL_MIN;
    case D3DBLENDOP_MAX: return GL_MAX;
    }
    return GL_FUNC_ADD;
}
static u16 gl_wrap(DWORD a)
{
    switch (a) {
    case D3DTADDRESS_MIRROR: return GL_MIRRORED_REPEAT;
    case D3DTADDRESS_CLAMP: case D3DTADDRESS_MIRRORONCE: return GL_CLAMP_TO_EDGE;
    case D3DTADDRESS_BORDER: return GL_CLAMP_TO_BORDER;
    }
    return GL_REPEAT;
}
static void fill_sampler(const d3d9_device *dev, int unit, const d3d9_texture *t, pgl_sampler *s)
{
    const DWORD *ss = dev->st.ss[unit];
    DWORD mn = ss[D3DSAMP_MINFILTER], mg = ss[D3DSAMP_MAGFILTER], mp = ss[D3DSAMP_MIPFILTER];
    int lin = mn >= D3DTEXF_LINEAR;
    memset(s, 0, sizeof *s);
    s->mag_filter = mg >= D3DTEXF_LINEAR ? GL_LINEAR : GL_NEAREST;
    if (mp == D3DTEXF_NONE || t->levels < 2) s->min_filter = lin ? GL_LINEAR : GL_NEAREST;
    else if (mp == D3DTEXF_POINT) s->min_filter = lin ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
    else s->min_filter = lin ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    s->wrap_s = gl_wrap(ss[D3DSAMP_ADDRESSU]); s->wrap_t = gl_wrap(ss[D3DSAMP_ADDRESSV]); s->wrap_r = gl_wrap(ss[D3DSAMP_ADDRESSW]);
    s->lod_bias = fbits(ss[D3DSAMP_MIPMAPLODBIAS]);
    s->min_lod = 0; s->max_lod = 1000;
    DWORD basel = ss[D3DSAMP_MAXMIPLEVEL] > t->lod ? ss[D3DSAMP_MAXMIPLEVEL] : t->lod;
    s->base_level = (int)(basel < t->levels ? basel : t->levels - 1); s->max_level = (int)t->levels - 1;
    DWORD bc = ss[D3DSAMP_BORDERCOLOR];
    s->border[0] = (float)((bc >> 16) & 255) / 255.0f; s->border[1] = (float)((bc >> 8) & 255) / 255.0f; s->border[2] = (float)(bc & 255) / 255.0f; s->border[3] = (float)(bc >> 24) / 255.0f;
    s->compare_mode = GL_NONE; s->compare_func = GL_LEQUAL;
}

void d3d9_fill_targets(d3d9_device *dev, pgl_draw_state *st)
{
    for (int i = 0; i < 4; i++) if (dev->rt[i]) { st->color[i] = dev->rt[i]->img; d3d9_surface_touched(dev->rt[i]); }
    if (dev->ds && dev->rt[0] && dev->ds->w >= dev->rt[0]->w && dev->ds->h >= dev->rt[0]->h) st->depth = dev->ds->img;
    st->fb_width = dev->rt[0] ? (int)dev->rt[0]->w : 0; st->fb_height = dev->rt[0] ? (int)dev->rt[0]->h : 0;
}

static void fill_state(d3d9_device *dev, pgl_draw_state *st, int point_list)
{
    const DWORD *rs = dev->st.rs;
    const D3DVIEWPORT9 *vp = &dev->st.vp;
    memset(st, 0, sizeof *st);
    d3d9_fill_targets(dev, st);
    /* pixel centres at integer coordinates, y down: see d3d9_priv.h */
    st->vp_x = (float)vp->X + 0.5f; st->vp_w = (float)vp->Width;
    st->vp_y = (float)(vp->Y + vp->Height) + 0.5f; st->vp_h = -(float)vp->Height;
    st->depth_near = vp->MinZ; st->depth_far = vp->MaxZ;
    st->clip_z01 = 1; st->flat_first = 1;
    /* nothing is drawn outside the viewport */
    st->scissor_on = 1;
    int x0 = (int)vp->X, y0 = (int)vp->Y, x1 = (int)(vp->X + vp->Width), y1 = (int)(vp->Y + vp->Height);
    if (rs[D3DRS_SCISSORTESTENABLE]) {
        const RECT *r = &dev->st.scissor;
        x0 = PGL_MAX(x0, r->left); y0 = PGL_MAX(y0, r->top); x1 = PGL_MIN(x1, r->right); y1 = PGL_MIN(y1, r->bottom);
    }
    st->scissor[0] = x0; st->scissor[1] = y0; st->scissor[2] = x1 > x0 ? x1 - x0 : 0; st->scissor[3] = y1 > y0 ? y1 - y0 : 0;
    st->front_ccw = 1;                       /* clockwise on Direct3D's screen (y down) = counter-clockwise in image rows */
    st->cull = rs[D3DRS_CULLMODE] == D3DCULL_CCW ? 2 : rs[D3DRS_CULLMODE] == D3DCULL_CW ? 1 : 0;
    u16 fill = rs[D3DRS_FILLMODE] == D3DFILL_POINT ? GL_POINT : rs[D3DRS_FILLMODE] == D3DFILL_WIREFRAME ? GL_LINE : GL_FILL;
    st->poly_front = st->poly_back = fill;
    st->flatshade = rs[D3DRS_SHADEMODE] == D3DSHADE_FLAT;
    float bias = fbits(rs[D3DRS_DEPTHBIAS]), slope = fbits(rs[D3DRS_SLOPESCALEDEPTHBIAS]);
    if (bias != 0.0f || slope != 0.0f) { st->offset_fill = st->offset_line = st->offset_point = 1; st->offset_units = bias * 16777216.0f; st->offset_factor = slope; }
    st->point_size = fbits(rs[D3DRS_POINTSIZE]); st->line_width = 1.0f;
    st->point_sprite = rs[D3DRS_POINTSPRITEENABLE] != 0;
    st->program_point_size = (u8)point_list;
    st->clip_planes = 0;
    st->alpha_test = rs[D3DRS_ALPHATESTENABLE] != 0; st->alpha_func = gl_cmp(rs[D3DRS_ALPHAFUNC]); st->alpha_ref = (float)(rs[D3DRS_ALPHAREF] & 255) / 255.0f;
    st->depth_test = rs[D3DRS_ZENABLE] != D3DZB_FALSE && st->depth; st->depth_write = rs[D3DRS_ZWRITEENABLE] != 0; st->depth_func = gl_cmp(rs[D3DRS_ZFUNC]);
    st->stencil_test = rs[D3DRS_STENCILENABLE] != 0 && st->depth;
    pgl_stencil_side *f = &st->stencil[0], *b = &st->stencil[1];
    f->func = gl_cmp(rs[D3DRS_STENCILFUNC]); f->sfail = gl_stencil_op(rs[D3DRS_STENCILFAIL]); f->zfail = gl_stencil_op(rs[D3DRS_STENCILZFAIL]); f->zpass = gl_stencil_op(rs[D3DRS_STENCILPASS]);
    f->ref = (u8)rs[D3DRS_STENCILREF]; f->mask = (u8)rs[D3DRS_STENCILMASK]; f->wmask = (u8)rs[D3DRS_STENCILWRITEMASK];
    *b = *f;
    if (rs[D3DRS_TWOSIDEDSTENCILMODE]) {
        b->func = gl_cmp(rs[D3DRS_CCW_STENCILFUNC]); b->sfail = gl_stencil_op(rs[D3DRS_CCW_STENCILFAIL]); b->zfail = gl_stencil_op(rs[D3DRS_CCW_STENCILZFAIL]); b->zpass = gl_stencil_op(rs[D3DRS_CCW_STENCILPASS]);
    }
    st->blend = rs[D3DRS_ALPHABLENDENABLE] != 0;
    st->blend_src_rgb = gl_blend(rs[D3DRS_SRCBLEND], 0); st->blend_dst_rgb = gl_blend(rs[D3DRS_DESTBLEND], 1); st->blend_eq_rgb = gl_blend_op(rs[D3DRS_BLENDOP]);
    if (rs[D3DRS_SRCBLEND] == D3DBLEND_BOTHSRCALPHA) st->blend_dst_rgb = GL_ONE_MINUS_SRC_ALPHA;
    if (rs[D3DRS_SRCBLEND] == D3DBLEND_BOTHINVSRCALPHA) st->blend_dst_rgb = GL_SRC_ALPHA;
    if (rs[D3DRS_SEPARATEALPHABLENDENABLE]) { st->blend_src_a = gl_blend(rs[D3DRS_SRCBLENDALPHA], 0); st->blend_dst_a = gl_blend(rs[D3DRS_DESTBLENDALPHA], 1); st->blend_eq_a = gl_blend_op(rs[D3DRS_BLENDOPALPHA]); }
    else { st->blend_src_a = st->blend_src_rgb; st->blend_dst_a = st->blend_dst_rgb; st->blend_eq_a = st->blend_eq_rgb; }
    DWORD bf = rs[D3DRS_BLENDFACTOR];
    st->blend_color[0] = (float)((bf >> 16) & 255) / 255.0f; st->blend_color[1] = (float)((bf >> 8) & 255) / 255.0f; st->blend_color[2] = (float)(bf & 255) / 255.0f; st->blend_color[3] = (float)(bf >> 24) / 255.0f;
    st->color_mask = (u8)(rs[D3DRS_COLORWRITEENABLE] & 15);
}

/* ==== vertices =========================================================== */
static inline float half_to_float(u16 h)
{
    u32 s = (u32)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023, v;
    if (e == 0) { if (!m) v = s; else { e = 1; while (!(m & 1024)) { m <<= 1; e--; } m &= 1023; v = s | ((e + 112) << 23) | (m << 13); } }
    else if (e == 31) v = s | 0x7F800000u | (m << 13);
    else v = s | ((e + 112) << 23) | (m << 13);
    float f; memcpy(&f, &v, 4); return f;
}
static void decode(int type, const u8 *p, float *o)
{
    o[0] = o[1] = o[2] = 0; o[3] = 1;
    switch (type) {
    case D3DDECLTYPE_FLOAT1: memcpy(o, p, 4); break;
    case D3DDECLTYPE_FLOAT2: memcpy(o, p, 8); break;
    case D3DDECLTYPE_FLOAT3: memcpy(o, p, 12); break;
    case D3DDECLTYPE_FLOAT4: memcpy(o, p, 16); break;
    case D3DDECLTYPE_D3DCOLOR: o[0] = (float)p[2] * (1.0f / 255.0f); o[1] = (float)p[1] * (1.0f / 255.0f); o[2] = (float)p[0] * (1.0f / 255.0f); o[3] = (float)p[3] * (1.0f / 255.0f); break;
    case D3DDECLTYPE_UBYTE4: for (int i = 0; i < 4; i++) o[i] = (float)p[i]; break;
    case D3DDECLTYPE_UBYTE4N: for (int i = 0; i < 4; i++) o[i] = (float)p[i] * (1.0f / 255.0f); break;
    case D3DDECLTYPE_SHORT2: { s16 v[2]; memcpy(v, p, 4); o[0] = v[0]; o[1] = v[1]; break; }
    case D3DDECLTYPE_SHORT4: { s16 v[4]; memcpy(v, p, 8); for (int i = 0; i < 4; i++) o[i] = v[i]; break; }
    case D3DDECLTYPE_SHORT2N: { s16 v[2]; memcpy(v, p, 4); o[0] = (float)v[0] * (1.0f / 32767.0f); o[1] = (float)v[1] * (1.0f / 32767.0f); break; }
    case D3DDECLTYPE_SHORT4N: { s16 v[4]; memcpy(v, p, 8); for (int i = 0; i < 4; i++) o[i] = (float)v[i] * (1.0f / 32767.0f); break; }
    case D3DDECLTYPE_USHORT2N: { u16 v[2]; memcpy(v, p, 4); o[0] = (float)v[0] * (1.0f / 65535.0f); o[1] = (float)v[1] * (1.0f / 65535.0f); break; }
    case D3DDECLTYPE_USHORT4N: { u16 v[4]; memcpy(v, p, 8); for (int i = 0; i < 4; i++) o[i] = (float)v[i] * (1.0f / 65535.0f); break; }
    case D3DDECLTYPE_FLOAT16_2: { u16 v[2]; memcpy(v, p, 4); o[0] = half_to_float(v[0]); o[1] = half_to_float(v[1]); break; }
    case D3DDECLTYPE_FLOAT16_4: { u16 v[4]; memcpy(v, p, 8); for (int i = 0; i < 4; i++) o[i] = half_to_float(v[i]); break; }
    case D3DDECLTYPE_UDEC3: { u32 v; memcpy(&v, p, 4); o[0] = (float)(v & 1023); o[1] = (float)((v >> 10) & 1023); o[2] = (float)((v >> 20) & 1023); break; }
    case D3DDECLTYPE_DEC3N: { u32 v; memcpy(&v, p, 4); for (int i = 0; i < 3; i++) { s32 c = (s32)((v >> (10 * i)) & 1023); if (c & 512) c -= 1024; o[i] = (float)c * (1.0f / 511.0f); } break; }
    }
}
static const UINT type_size[] = { 4, 8, 12, 16, 4, 4, 4, 8, 4, 4, 8, 4, 8, 4, 4, 4, 8 };

/* the declaration element an attribute source of the program reads: usage and index */
static const D3DVERTEXELEMENT9 *find_element(const d3d9_vdecl *d, int usage, int index)
{
    for (UINT i = 0; i < d->nel; i++) if (d->el[i].Usage == usage && d->el[i].UsageIndex == index) return &d->el[i];
    if (usage == D3DDECLUSAGE_POSITION && index == 0) return find_element(d, D3DDECLUSAGE_POSITIONT, 0);
    return NULL;
}
static void ff_attr_semantic(int a, int *usage, int *index)
{
    *index = 0;
    if (a == FFA_POS) *usage = D3DDECLUSAGE_POSITION;
    else if (a == FFA_NORMAL) *usage = D3DDECLUSAGE_NORMAL;
    else if (a == FFA_DIFFUSE) *usage = D3DDECLUSAGE_COLOR;
    else if (a == FFA_SPECULAR) { *usage = D3DDECLUSAGE_COLOR; *index = 1; }
    else if (a == FFA_PSIZE) *usage = D3DDECLUSAGE_PSIZE;
    else { *usage = D3DDECLUSAGE_TEXCOORD; *index = a - FFA_TEX0; }
}

HRESULT d3d9_draw(d3d9_device *dev, D3DPRIMITIVETYPE type, int base_vertex, UINT min_index, UINT num_verts, UINT start, UINT prim_count,
                  const void *up_verts, UINT up_stride, const void *up_idx, D3DFORMAT up_idx_fmt, int indexed)
{
    d3d9_state *S = &dev->st;
    pgl_driver *drv = dev->drv;
    u32 mode; UINT vcount;
    switch (type) {
    case D3DPT_POINTLIST: mode = GL_POINTS; vcount = prim_count; break;
    case D3DPT_LINELIST: mode = GL_LINES; vcount = prim_count * 2; break;
    case D3DPT_LINESTRIP: mode = GL_LINE_STRIP; vcount = prim_count + 1; break;
    case D3DPT_TRIANGLELIST: mode = GL_TRIANGLES; vcount = prim_count * 3; break;
    case D3DPT_TRIANGLESTRIP: mode = GL_TRIANGLE_STRIP; vcount = prim_count + 2; break;
    case D3DPT_TRIANGLEFAN: mode = GL_TRIANGLE_FAN; vcount = prim_count + 2; break;
    default: return D3DERR_INVALIDCALL;
    }
    if (!prim_count || prim_count > 0x1FFFFFFF) return D3D_OK;
    const d3d9_vdecl *decl = S->decl;
    if (!decl || !dev->rt[0]) return D3DERR_INVALIDCALL;
    (void)num_verts;

    /* 1. indices and the range of vertices they use */
    UINT first = start, nv = vcount;
    u32 *idx = NULL;
    if (indexed) {
        const u8 *ib; int wide;
        if (up_idx) { ib = up_idx; wide = up_idx_fmt == D3DFMT_INDEX32; }
        else {
            if (!S->ib) return D3DERR_INVALIDCALL;
            wide = S->ib->fmt == D3DFMT_INDEX32;
            if ((u64)(start + vcount) * (wide ? 4 : 2) > S->ib->size) return D3DERR_INVALIDCALL;
            ib = S->ib->data + (size_t)start * (wide ? 4 : 2);
        }
        if (dev->idx_cap < vcount) { free(dev->idx_buf); dev->idx_cap = vcount + 1024; dev->idx_buf = malloc(dev->idx_cap * 4); }
        idx = dev->idx_buf;
        u32 lo = 0xFFFFFFFFu, hi = 0;
        for (UINT i = 0; i < vcount; i++) {
            u32 v = wide ? ((const u32 *)ib)[i] : ((const u16 *)ib)[i];
            idx[i] = v; if (v < lo) lo = v; if (v > hi) hi = v;
        }
        if (hi - lo > (64u << 20)) return D3DERR_INVALIDCALL;
        for (UINT i = 0; i < vcount; i++) idx[i] -= lo;
        min_index = lo; nv = hi - lo + 1;
        first = (UINT)(base_vertex + (int)min_index);
        if (up_verts) first = min_index;
    } else if (up_verts) first = 0;

    /* 2. the program */
    d3d9_ffv_key vk; d3d9_ffp_key pk;
    const sm3_shader *vtr = NULL, *ptr = NULL;
    int vs_id = 0, ps_id = 0;
    int positiont = find_element(decl, D3DDECLUSAGE_POSITIONT, 0) && !find_element(decl, D3DDECLUSAGE_POSITION, 0);
    if (S->vs && !positiont) { vtr = &S->vs->tr; vs_id = S->vs->id; }
    if (S->ps) {
        sm3_options o = { SM3_FOG_NONE, 0 };
        if (S->rs[D3DRS_FOGENABLE]) { DWORD tm = S->rs[D3DRS_FOGTABLEMODE]; o.fog = tm == D3DFOG_LINEAR ? SM3_FOG_LINEAR : tm == D3DFOG_EXP ? SM3_FOG_EXP : tm == D3DFOG_EXP2 ? SM3_FOG_EXP2 : SM3_FOG_VERTEX; }
        for (int i = 0; i < 8; i++) if (S->tex[i] && S->tex[i]->is_cube) o.cube_mask |= 1u << i;
        ptr = d3d9_shader_variant(S->ps, &o, &ps_id);
    }
    if (!vtr || !ptr) d3d9_ff_keys(dev, decl, vtr ? NULL : &vk, ptr ? NULL : &pk);
    d3d9_prog *p = prog_get(dev, vtr, vs_id, &vk, ptr, ps_id, &pk);
    if (!p) return D3DERR_INVALIDCALL;
    const glsl_program *gp = p->gp;

    /* 3. uniforms */
    if (dev->uniform_cap < p->nslots + 1) { free(dev->uniforms); dev->uniform_cap = p->nslots + 64; dev->uniforms = calloc((size_t)dev->uniform_cap, 16); }
    float (*U)[4] = dev->uniforms;
    if (vtr) {
        memcpy(U[d3d9_layout.vs_c], S->vs_c, sizeof(float[4]) * (size_t)vtr->max_const);
        for (int i = 0; i < 16; i++) { for (int c = 0; c < 4; c++) U[d3d9_layout.vs_i + i][c] = (float)S->vs_i[i][c]; U[d3d9_layout.vs_b + i][0] = S->vs_b[i] ? 1.0f : 0.0f; }
        for (int i = 0; i < 4; i++) U[d3d9_layout.vs_samp + i][0] = (float)(16 + i);
    }
    if (ptr) {
        memcpy(U[d3d9_layout.ps_c], S->ps_c, sizeof(float[4]) * (size_t)ptr->max_const);
        for (int i = 0; i < 16; i++) { for (int c = 0; c < 4; c++) U[d3d9_layout.ps_i + i][c] = (float)S->ps_i[i][c]; U[d3d9_layout.ps_b + i][0] = S->ps_b[i] ? 1.0f : 0.0f; U[d3d9_layout.ps_samp + i][0] = (float)i; }
        DWORD fc = S->rs[D3DRS_FOGCOLOR];
        float fs = fbits(S->rs[D3DRS_FOGSTART]), fe = fbits(S->rs[D3DRS_FOGEND]);
        float *o = U[d3d9_layout.fog_color];
        o[0] = (float)((fc >> 16) & 255) / 255.0f; o[1] = (float)((fc >> 8) & 255) / 255.0f; o[2] = (float)(fc & 255) / 255.0f; o[3] = 1;
        o = U[d3d9_layout.fog_params];
        o[0] = fs; o[1] = fe; o[2] = fbits(S->rs[D3DRS_FOGDENSITY]); o[3] = fe != fs ? 1.0f / (fe - fs) : 0.0f;
    }
    if (p->ff) d3d9_ff_uniforms(dev, p, U);

    /* 4. state, textures */
    pgl_draw_state st;
    fill_state(dev, &st, type == D3DPT_POINTLIST && (gp->psize_reg >= 0));
    if (!vtr) st.clip_planes = vk.clip_mask;
    st.program = p->dp; st.uniforms = (const float (*)[4])U; st.nslots = p->nslots;
    u32 units = ptr ? ptr->samp_used & 0xFFFF : 0;
    if (!ptr) for (int i = 0; i < 8; i++) if (pk.st[i].cop && pk.st[i].tex) units |= 1u << i;
    if (vtr) units |= (vtr->samp_used & 15) << 16;
    for (int u = 0; u < D3D9_SAMPLERS; u++) if ((units & (1u << u)) && S->tex[u]) { st.tex[u] = S->tex[u]->drv; fill_sampler(dev, u, S->tex[u], &st.samp[u]); }

    /* 5. vertex streams for the attribute sources the vertex program reads */
    pgl_draw dr;
    memset(&dr, 0, sizeof dr);
    dr.mode = mode; dr.count = (int)vcount; dr.indices = idx; dr.nverts = (int)nv;
    int instances = 1;
    if (!up_verts && (S->stream[0].freq & D3DSTREAMSOURCE_INDEXEDDATA)) instances = (int)(S->stream[0].freq & 0x3FFFFFFF);
    if (instances < 1) instances = 1;
    struct { int src; const D3DVERTEXELEMENT9 *el; const u8 *base; UINT stride, avail; int per_instance; } at[PGL_ATTR_COUNT];
    int nat = 0;
    for (int i = 0; i < gp->nvs_in; i++) {
        int src = gp->vs_in[i].src, usage, index;
        if (src >= 16) continue;
        if (vtr) { usage = D3DDECLUSAGE_POSITION; index = 0; for (int k = 0; k < vtr->nin; k++) if (vtr->in[k].reg == src) { usage = vtr->in[k].usage; index = vtr->in[k].index; } }
        else ff_attr_semantic(src, &usage, &index);
        const D3DVERTEXELEMENT9 *el = find_element(decl, usage, index);
        float *c = dr.attr_const[src];
        c[0] = c[1] = c[2] = 0; c[3] = 1;
        if (usage == D3DDECLUSAGE_COLOR && index == 0) c[0] = c[1] = c[2] = 1;
        if (usage == D3DDECLUSAGE_COLOR && index == 1) c[3] = 0;
        if (!el) continue;
        const u8 *base; UINT stride, avail;
        int per_inst = 0;
        if (up_verts) { if (el->Stream != 0) continue; base = (const u8 *)up_verts + el->Offset; stride = up_stride; avail = 0xFFFFFFFFu; }
        else {
            const d3d9_buffer *vb = S->stream[el->Stream].vb;
            if (!vb) continue;
            stride = S->stream[el->Stream].stride;
            UINT off = S->stream[el->Stream].offset + el->Offset;
            if (off + type_size[el->Type] > vb->size) continue;
            base = vb->data + off;
            avail = stride ? (vb->size - off - type_size[el->Type]) / stride + 1 : 1;
            per_inst = (S->stream[el->Stream].freq & D3DSTREAMSOURCE_INSTANCEDATA) != 0;
        }
        at[nat].src = src; at[nat].el = el; at[nat].base = base; at[nat].stride = stride; at[nat].avail = avail; at[nat].per_instance = per_inst;
        nat++;
    }
    size_t need = (size_t)nat * nv;
    if (dev->attr_cap < need) { free(dev->attr_buf); dev->attr_cap = need + 4096; dev->attr_buf = malloc(dev->attr_cap * 16); }
    for (int a = 0; a < nat; a++) {
        if (at[a].per_instance) continue;
        float (*out)[4] = dev->attr_buf + (size_t)a * nv;
        const u8 *sp = at[a].base + (size_t)first * at[a].stride;
        UINT n = nv;
        if (first >= at[a].avail) n = 0; else if (first + n > at[a].avail) n = at[a].avail - first;
        int ty = at[a].el->Type;
        if (ty == D3DDECLTYPE_FLOAT3) for (UINT v = 0; v < n; v++, sp += at[a].stride) { memcpy(out[v], sp, 12); out[v][3] = 1.0f; }
        else if (ty == D3DDECLTYPE_FLOAT2) for (UINT v = 0; v < n; v++, sp += at[a].stride) { memcpy(out[v], sp, 8); out[v][2] = 0.0f; out[v][3] = 1.0f; }
        else for (UINT v = 0; v < n; v++, sp += at[a].stride) decode(ty, sp, out[v]);
        for (UINT v = n; v < nv; v++) { out[v][0] = out[v][1] = out[v][2] = 0; out[v][3] = 1; }
        dr.attr[at[a].src] = (const float (*)[4])out;
    }
    for (int inst = 0; inst < instances; inst++) {
        for (int a = 0; a < nat; a++) if (at[a].per_instance) {
            if ((UINT)inst < at[a].avail) decode(at[a].el->Type, at[a].base + (size_t)inst * at[a].stride, dr.attr_const[at[a].src]);
        }
        dr.instance_id = inst;
        drv->draw(drv, &st, &dr);
    }
    dev->draws++;
    return D3D_OK;
}

HRESULT d3d9_clear(d3d9_device *dev, DWORD count, const D3DRECT *rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
    pgl_draw_state st;
    if (!dev->rt[0]) return D3DERR_INVALIDCALL;
    if (count && !rects) return D3DERR_INVALIDCALL;
    memset(&st, 0, sizeof st);
    d3d9_fill_targets(dev, &st);
    if ((flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) && !st.depth) { flags &= ~(DWORD)(D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL); if (!flags) return D3DERR_INVALIDCALL; }
    st.color_mask = 15; st.depth_write = 1; st.scissor_on = 1;
    float c[4] = { (float)((color >> 16) & 255) / 255.0f, (float)((color >> 8) & 255) / 255.0f, (float)(color & 255) / 255.0f, (float)(color >> 24) / 255.0f };
    const D3DVIEWPORT9 *vp = &dev->st.vp;
    int vx0 = (int)vp->X, vy0 = (int)vp->Y, vx1 = (int)(vp->X + vp->Width), vy1 = (int)(vp->Y + vp->Height);
    if (dev->st.rs[D3DRS_SCISSORTESTENABLE]) { const RECT *r = &dev->st.scissor; vx0 = PGL_MAX(vx0, r->left); vy0 = PGL_MAX(vy0, r->top); vx1 = PGL_MIN(vx1, r->right); vy1 = PGL_MIN(vy1, r->bottom); }
    for (DWORD i = 0; i < (count ? count : 1); i++) {
        int x0 = vx0, y0 = vy0, x1 = vx1, y1 = vy1;
        if (count) { x0 = PGL_MAX(x0, rects[i].x1); y0 = PGL_MAX(y0, rects[i].y1); x1 = PGL_MIN(x1, rects[i].x2); y1 = PGL_MIN(y1, rects[i].y2); }
        if (x1 <= x0 || y1 <= y0) continue;
        st.scissor[0] = x0; st.scissor[1] = y0; st.scissor[2] = x1 - x0; st.scissor[3] = y1 - y0;
        dev->drv->clear(dev->drv, &st, (int)(flags & 7), c, z, (int)stencil, 0xFF);
    }
    return D3D_OK;
}
