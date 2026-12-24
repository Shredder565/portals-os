/*
 * d3d11_ctx.c - the immediate context of d3d11.dll: pipeline state, draws,
 * clears, Map / Unmap / UpdateSubresource, copies, GenerateMips.
 *
 * A draw becomes what opengl32.dll and d3d9.dll hand the driver (drv.h):
 *   - the program: the bound vertex and pixel shader (translated DXBC,
 *     dxbc_ir.c) joined into one glsl_program - output register o# of the
 *     vertex shader feeds input register v# of the pixel shader - cached
 *     per pair;
 *   - the uniforms: the constant buffers each stage declares, copied to
 *     that stage's slots (16 bytes = one vec4 slot), and one slot per
 *     (texture, sampler) pair holding the texture unit we give it;
 *   - one pgl_draw_state from the blend / depth-stencil / rasterizer state
 *     objects, viewport 0, scissor 0 and the bound views;
 *   - vertex streams: the input layout's elements, matched to the vertex
 *     shader's input signature by semantic, decoded to float[4] (integer
 *     formats keep their bit patterns: the IR's integer instructions read
 *     them raw); per-instance elements are constants of one driver draw
 *     per instance.
 * Not implemented: geometry / hull / domain / compute stages, stream
 * output, unordered access views, predication, deferred contexts and
 * command lists, independent blend per render target (target 0's blend
 * applies to all), multisampling.
 */
#include "d3d11_priv.h"

typedef ID3D11DeviceContext CTX;
#define DEV(i) (((d3d11_context *)(i))->dev)

static void set_slot(void *slot_ptr, void *obj)
{
    d3d_obj **slot = slot_ptr, *o = obj;
    if (*slot == o) return;
    d3d11_bind_ref(o);
    d3d11_bind_unref(*slot);
    *slot = o;
}
static void get_slot(void *obj, void **out) { d3d_obj *o = obj; if (o) ((ULONG (WINAPI *)(d3d_obj *))o->vtbl[1])(o); *out = o; }
/* an interface pointer of ours of the wanted kind (NULL for foreign objects and other kinds) */
static void *K(void *iface, int kind) { d3d_obj *o = iface; return o && o->kind == kind ? o : NULL; }

void d3d11_pipeline_release(d3d11_device *dev)
{
    d3d11_pipeline *st = &dev->st;
    d3d11_stage *stages[2] = { &st->vs, &st->ps };
    for (int s = 0; s < 2; s++) {
        set_slot(&stages[s]->sh, NULL);
        for (int i = 0; i < D3D11_CB_SLOTS; i++) set_slot(&stages[s]->cb[i], NULL);
        for (int i = 0; i < D3D11_SRV_SLOTS; i++) set_slot(&stages[s]->srv[i], NULL);
        for (int i = 0; i < D3D11_SAMP_SLOTS; i++) set_slot(&stages[s]->samp[i], NULL);
    }
    set_slot(&st->layout, NULL); set_slot(&st->ib, NULL);
    for (int i = 0; i < D3D11_VB_SLOTS; i++) set_slot(&st->vb[i].b, NULL);
    for (int i = 0; i < 8; i++) set_slot(&st->rtv[i], NULL);
    set_slot(&st->dsv, NULL); set_slot(&st->blend, NULL); set_slot(&st->ds, NULL); set_slot(&st->rs, NULL);
}

/* ==== IUnknown / device child ============================================ */
static HRESULT WINAPI ctx_QueryInterface(CTX *i, REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_ID3D11DeviceChild) || IsEqualGUID(iid, &IID_ID3D11DeviceContext)) { d3d11_dev_addref(DEV(i)); *out = i; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI ctx_AddRef(CTX *i) { return d3d11_dev_addref(DEV(i)); }
static ULONG WINAPI ctx_Release(CTX *i) { return d3d11_dev_release(DEV(i)); }
static void WINAPI ctx_GetDevice(CTX *i, ID3D11Device **out) { if (out) { d3d11_dev_addref(DEV(i)); *out = (ID3D11Device *)DEV(i); } }
static HRESULT WINAPI ctx_GetPrivateData(CTX *i, REFGUID g, UINT *size, void *data) { (void)i; (void)g; (void)data; if (size) *size = 0; return DXGI_ERROR_NOT_FOUND; }
static HRESULT WINAPI ctx_SetPrivateData(CTX *i, REFGUID g, UINT size, const void *data) { (void)i; (void)g; (void)size; (void)data; return S_OK; }
static HRESULT WINAPI ctx_SetPrivateDataInterface(CTX *i, REFGUID g, const IUnknown *u) { (void)i; (void)g; (void)u; return S_OK; }

/* ==== state: stages ====================================================== */
static void set_cbs(d3d11_device *d, d3d11_stage *s, UINT start, UINT n, ID3D11Buffer *const *b)
{ LOCK(d); for (UINT k = 0; k < n && start + k < D3D11_CB_SLOTS; k++) set_slot(&s->cb[start + k], b ? K(b[k], K_BUFFER) : NULL); UNLOCK(d); }
static void set_srvs(d3d11_device *d, d3d11_stage *s, UINT start, UINT n, ID3D11ShaderResourceView *const *v)
{ LOCK(d); for (UINT k = 0; k < n && start + k < D3D11_SRV_SLOTS; k++) set_slot(&s->srv[start + k], v ? K(v[k], K_SRV) : NULL); UNLOCK(d); }
static void set_samps(d3d11_device *d, d3d11_stage *s, UINT start, UINT n, ID3D11SamplerState *const *v)
{ LOCK(d); for (UINT k = 0; k < n && start + k < D3D11_SAMP_SLOTS; k++) set_slot(&s->samp[start + k], v ? K(v[k], K_SAMPLER) : NULL); UNLOCK(d); }
static void get_objs(void *const *slots, UINT limit, UINT start, UINT n, void **out)
{ if (!out) return; for (UINT k = 0; k < n; k++) { if (start + k < limit) get_slot(slots[start + k], &out[k]); else out[k] = NULL; } }

static void WINAPI ctx_VSSetConstantBuffers(CTX *i, UINT s, UINT n, ID3D11Buffer *const *b) { set_cbs(DEV(i), &DEV(i)->st.vs, s, n, b); }
static void WINAPI ctx_PSSetConstantBuffers(CTX *i, UINT s, UINT n, ID3D11Buffer *const *b) { set_cbs(DEV(i), &DEV(i)->st.ps, s, n, b); }
static void WINAPI ctx_VSSetShaderResources(CTX *i, UINT s, UINT n, ID3D11ShaderResourceView *const *v) { set_srvs(DEV(i), &DEV(i)->st.vs, s, n, v); }
static void WINAPI ctx_PSSetShaderResources(CTX *i, UINT s, UINT n, ID3D11ShaderResourceView *const *v) { set_srvs(DEV(i), &DEV(i)->st.ps, s, n, v); }
static void WINAPI ctx_VSSetSamplers(CTX *i, UINT s, UINT n, ID3D11SamplerState *const *v) { set_samps(DEV(i), &DEV(i)->st.vs, s, n, v); }
static void WINAPI ctx_PSSetSamplers(CTX *i, UINT s, UINT n, ID3D11SamplerState *const *v) { set_samps(DEV(i), &DEV(i)->st.ps, s, n, v); }
static void WINAPI ctx_VSSetShader(CTX *i, ID3D11VertexShader *sh, ID3D11ClassInstance *const *ci, UINT n) { (void)ci; (void)n; LOCK(DEV(i)); set_slot(&DEV(i)->st.vs.sh, K(sh, K_VS)); UNLOCK(DEV(i)); }
static void WINAPI ctx_PSSetShader(CTX *i, ID3D11PixelShader *sh, ID3D11ClassInstance *const *ci, UINT n) { (void)ci; (void)n; LOCK(DEV(i)); set_slot(&DEV(i)->st.ps.sh, K(sh, K_PS)); UNLOCK(DEV(i)); }
static void WINAPI ctx_VSGetConstantBuffers(CTX *i, UINT s, UINT n, ID3D11Buffer **b) { get_objs((void *const *)DEV(i)->st.vs.cb, D3D11_CB_SLOTS, s, n, (void **)b); }
static void WINAPI ctx_PSGetConstantBuffers(CTX *i, UINT s, UINT n, ID3D11Buffer **b) { get_objs((void *const *)DEV(i)->st.ps.cb, D3D11_CB_SLOTS, s, n, (void **)b); }
static void WINAPI ctx_VSGetShaderResources(CTX *i, UINT s, UINT n, ID3D11ShaderResourceView **v) { get_objs((void *const *)DEV(i)->st.vs.srv, D3D11_SRV_SLOTS, s, n, (void **)v); }
static void WINAPI ctx_PSGetShaderResources(CTX *i, UINT s, UINT n, ID3D11ShaderResourceView **v) { get_objs((void *const *)DEV(i)->st.ps.srv, D3D11_SRV_SLOTS, s, n, (void **)v); }
static void WINAPI ctx_VSGetSamplers(CTX *i, UINT s, UINT n, ID3D11SamplerState **v) { get_objs((void *const *)DEV(i)->st.vs.samp, D3D11_SAMP_SLOTS, s, n, (void **)v); }
static void WINAPI ctx_PSGetSamplers(CTX *i, UINT s, UINT n, ID3D11SamplerState **v) { get_objs((void *const *)DEV(i)->st.ps.samp, D3D11_SAMP_SLOTS, s, n, (void **)v); }
static void WINAPI ctx_VSGetShader(CTX *i, ID3D11VertexShader **sh, ID3D11ClassInstance **ci, UINT *n) { (void)ci; if (n) *n = 0; if (sh) get_slot(DEV(i)->st.vs.sh, (void **)sh); }
static void WINAPI ctx_PSGetShader(CTX *i, ID3D11PixelShader **sh, ID3D11ClassInstance **ci, UINT *n) { (void)ci; if (n) *n = 0; if (sh) get_slot(DEV(i)->st.ps.sh, (void **)sh); }
/* the stages we do not have: setting NULL is fine, the getters return nothing */
static void WINAPI null_set(CTX *i) { (void)i; }
static void WINAPI null_get_array(CTX *i, UINT s, UINT n, void **out) { (void)i; (void)s; if (out) for (UINT k = 0; k < n; k++) out[k] = NULL; }
static void WINAPI null_get_shader(CTX *i, void **sh, ID3D11ClassInstance **ci, UINT *n) { (void)i; (void)ci; if (sh) *sh = NULL; if (n) *n = 0; }

/* ==== state: input assembler, output merger, rasterizer ================== */
static void WINAPI ctx_IASetInputLayout(CTX *i, ID3D11InputLayout *l) { LOCK(DEV(i)); set_slot(&DEV(i)->st.layout, K(l, K_LAYOUT)); UNLOCK(DEV(i)); }
static void WINAPI ctx_IASetVertexBuffers(CTX *i, UINT start, UINT n, ID3D11Buffer *const *b, const UINT *strides, const UINT *offsets)
{
    d3d11_device *d = DEV(i);
    LOCK(d);
    for (UINT k = 0; k < n && start + k < D3D11_VB_SLOTS; k++) {
        set_slot(&d->st.vb[start + k].b, b ? K(b[k], K_BUFFER) : NULL);
        d->st.vb[start + k].stride = strides ? strides[k] : 0; d->st.vb[start + k].offset = offsets ? offsets[k] : 0;
    }
    UNLOCK(d);
}
static void WINAPI ctx_IASetIndexBuffer(CTX *i, ID3D11Buffer *b, DXGI_FORMAT f, UINT off) { d3d11_device *d = DEV(i); LOCK(d); set_slot(&d->st.ib, K(b, K_BUFFER)); d->st.ib_fmt = f; d->st.ib_offset = off; UNLOCK(d); }
static void WINAPI ctx_IASetPrimitiveTopology(CTX *i, D3D11_PRIMITIVE_TOPOLOGY t) { DEV(i)->st.topology = t; }
static void WINAPI ctx_IAGetInputLayout(CTX *i, ID3D11InputLayout **l) { if (l) get_slot(DEV(i)->st.layout, (void **)l); }
static void WINAPI ctx_IAGetVertexBuffers(CTX *i, UINT start, UINT n, ID3D11Buffer **b, UINT *strides, UINT *offsets)
{
    d3d11_device *d = DEV(i);
    for (UINT k = 0; k < n; k++) {
        int ok = start + k < D3D11_VB_SLOTS;
        if (b) { if (ok) get_slot(d->st.vb[start + k].b, (void **)&b[k]); else b[k] = NULL; }
        if (strides) strides[k] = ok ? d->st.vb[start + k].stride : 0;
        if (offsets) offsets[k] = ok ? d->st.vb[start + k].offset : 0;
    }
}
static void WINAPI ctx_IAGetIndexBuffer(CTX *i, ID3D11Buffer **b, DXGI_FORMAT *f, UINT *off) { d3d11_device *d = DEV(i); if (b) get_slot(d->st.ib, (void **)b); if (f) *f = d->st.ib_fmt; if (off) *off = d->st.ib_offset; }
static void WINAPI ctx_IAGetPrimitiveTopology(CTX *i, D3D11_PRIMITIVE_TOPOLOGY *t) { if (t) *t = DEV(i)->st.topology; }

static void WINAPI ctx_OMSetRenderTargets(CTX *i, UINT n, ID3D11RenderTargetView *const *rtv, ID3D11DepthStencilView *dsv)
{
    d3d11_device *d = DEV(i);
    LOCK(d);
    for (UINT k = 0; k < 8; k++) set_slot(&d->st.rtv[k], k < n && rtv ? K(rtv[k], K_RTV) : NULL);
    set_slot(&d->st.dsv, K(dsv, K_DSV));
    UNLOCK(d);
}
static void WINAPI ctx_OMSetRenderTargetsAndUnorderedAccessViews(CTX *i, UINT n, ID3D11RenderTargetView *const *rtv, ID3D11DepthStencilView *dsv, UINT uav_start, UINT nuav,
                                                                  ID3D11UnorderedAccessView *const *uav, const UINT *counts)
{ (void)uav_start; (void)nuav; (void)uav; (void)counts; if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) ctx_OMSetRenderTargets(i, n, rtv, dsv); }
static void WINAPI ctx_OMGetRenderTargets(CTX *i, UINT n, ID3D11RenderTargetView **rtv, ID3D11DepthStencilView **dsv)
{
    d3d11_device *d = DEV(i);
    if (rtv) for (UINT k = 0; k < n; k++) { if (k < 8) get_slot(d->st.rtv[k], (void **)&rtv[k]); else rtv[k] = NULL; }
    if (dsv) get_slot(d->st.dsv, (void **)dsv);
}
static void WINAPI ctx_OMGetRenderTargetsAndUnorderedAccessViews(CTX *i, UINT n, ID3D11RenderTargetView **rtv, ID3D11DepthStencilView **dsv, UINT uav_start, UINT nuav, ID3D11UnorderedAccessView **uav)
{ (void)uav_start; ctx_OMGetRenderTargets(i, n, rtv, dsv); if (uav) for (UINT k = 0; k < nuav; k++) uav[k] = NULL; }
static void WINAPI ctx_OMSetBlendState(CTX *i, ID3D11BlendState *b, const FLOAT factor[4], UINT mask)
{
    d3d11_device *d = DEV(i);
    LOCK(d);
    set_slot(&d->st.blend, K(b, K_BLEND));
    for (int k = 0; k < 4; k++) d->st.blend_factor[k] = factor ? factor[k] : 1.0f;
    d->st.sample_mask = mask;
    UNLOCK(d);
}
static void WINAPI ctx_OMGetBlendState(CTX *i, ID3D11BlendState **b, FLOAT factor[4], UINT *mask)
{ d3d11_device *d = DEV(i); if (b) get_slot(d->st.blend, (void **)b); if (factor) memcpy(factor, d->st.blend_factor, sizeof d->st.blend_factor); if (mask) *mask = d->st.sample_mask; }
static void WINAPI ctx_OMSetDepthStencilState(CTX *i, ID3D11DepthStencilState *s, UINT ref) { d3d11_device *d = DEV(i); LOCK(d); set_slot(&d->st.ds, K(s, K_DEPTHSTENCIL)); d->st.stencil_ref = ref; UNLOCK(d); }
static void WINAPI ctx_OMGetDepthStencilState(CTX *i, ID3D11DepthStencilState **s, UINT *ref) { d3d11_device *d = DEV(i); if (s) get_slot(d->st.ds, (void **)s); if (ref) *ref = d->st.stencil_ref; }
static void WINAPI ctx_RSSetState(CTX *i, ID3D11RasterizerState *s) { LOCK(DEV(i)); set_slot(&DEV(i)->st.rs, K(s, K_RASTERIZER)); UNLOCK(DEV(i)); }
static void WINAPI ctx_RSGetState(CTX *i, ID3D11RasterizerState **s) { if (s) get_slot(DEV(i)->st.rs, (void **)s); }
static void WINAPI ctx_RSSetViewports(CTX *i, UINT n, const D3D11_VIEWPORT *vp) { d3d11_device *d = DEV(i); if (n > 16) n = 16; d->st.nvp = vp ? n : 0; if (vp) memcpy(d->st.vp, vp, n * sizeof *vp); }
static void WINAPI ctx_RSGetViewports(CTX *i, UINT *n, D3D11_VIEWPORT *vp)
{ d3d11_device *d = DEV(i); if (!n) return; if (vp) { UINT c = PGL_MIN(*n, d->st.nvp); memcpy(vp, d->st.vp, c * sizeof *vp); if (*n > c) memset(vp + c, 0, (*n - c) * sizeof *vp); } *n = d->st.nvp; }
static void WINAPI ctx_RSSetScissorRects(CTX *i, UINT n, const D3D11_RECT *r) { d3d11_device *d = DEV(i); if (n > 16) n = 16; d->st.nscissor = r ? n : 0; if (r) memcpy(d->st.scissor, r, n * sizeof *r); }
static void WINAPI ctx_RSGetScissorRects(CTX *i, UINT *n, D3D11_RECT *r)
{ d3d11_device *d = DEV(i); if (!n) return; if (r) { UINT c = PGL_MIN(*n, d->st.nscissor); memcpy(r, d->st.scissor, c * sizeof *r); if (*n > c) memset(r + c, 0, (*n - c) * sizeof *r); } *n = d->st.nscissor; }

/* ==== programs =========================================================== */
static d3d11_prog *prog_get(d3d11_device *dev, d3d11_shader *vs, d3d11_shader *ps)
{
    d3d11_prog *slot = NULL, *oldest = NULL;
    for (int i = 0; i < D3D11_PROG_CACHE; i++) {
        d3d11_prog *p = &dev->progs[i];
        if (!p->used) { if (!slot) slot = p; continue; }
        if (p->vs_id == vs->id && p->ps_id == ps->id) { p->stamp = ++dev->prog_stamp; return p; }
        if (!oldest || p->stamp < oldest->stamp) oldest = p;
    }
    if (!slot) {
        dev->drv->flush(dev->drv);
        dev->drv->program_destroy(dev->drv, oldest->dp); glsl_program_free(oldest->gp);
        slot = oldest;
    }
    memset(slot, 0, sizeof *slot);
    const dxbc_shader *v = &vs->tr, *f = &ps->tr;
    glsl_program *gp = pgl_program_new();
    ir_clone(&gp->vs, &v->ir, 0);
    ir_clone(&gp->fs, &f->ir, v->nslots);
    for (int i = 0; i < v->nin && gp->nvs_in < (int)PGL_COUNT(gp->vs_in); i++) { gp->vs_in[gp->nvs_in].reg = v->in[i].reg; gp->vs_in[gp->nvs_in].src = v->in[i].src; gp->nvs_in++; }
    gp->pos_reg = v->pos_reg;
    /* varyings: the pixel shader's input registers, each fed by the vertex shader's output register of the same number */
    int slot_of[DXBC_MAX_REGS], n = 0;
    for (int k = 0; k < DXBC_MAX_REGS; k++) slot_of[k] = -1;
    for (int i = 0; i < f->nps_in; i++) {
        int src = f->ps_in[i].src;
        if (src < DXBC_MAX_REGS && src >= 0) {
            if (slot_of[src] < 0 && n < PGL_MAX_VARYING) {
                slot_of[src] = n;
                gp->vary[n].reg = v->out[src]; gp->vary[n].back = -1; gp->vary[n].ncomp = 4; gp->vary[n].flags = f->ps_in[i].flags;
                n++;
            }
            src = slot_of[src];
            if (src < 0) continue;
        }
        gp->fs_in[gp->nfs_in].reg = f->ps_in[i].reg; gp->fs_in[gp->nfs_in].src = (s16)src; gp->nfs_in++;
    }
    gp->nvary = n;
    for (int i = 0; i < PGL_MAX_DRAWBUFS; i++) gp->color_reg[i] = f->color_reg[i];
    gp->depth_reg = f->depth_reg; gp->frag_broadcast = 0;
    gp->nslots = v->nslots + f->nslots;
    slot->gp = gp; slot->ps_base = v->nslots; slot->vs_id = vs->id; slot->ps_id = ps->id;
    slot->dp = dev->drv->program_create(dev->drv, gp);
    if (!slot->dp) { glsl_program_free(gp); memset(slot, 0, sizeof *slot); return NULL; }
    slot->used = 1; slot->stamp = ++dev->prog_stamp;
    return slot;
}

/* ==== state objects -> pgl_draw_state ==================================== */
static u16 gl_cmp(UINT f) { return (u16)(f >= D3D11_COMPARISON_NEVER && f <= D3D11_COMPARISON_ALWAYS ? GL_NEVER + (f - 1) : GL_ALWAYS); }
static u16 gl_stencil_op(UINT o)
{
    static const u16 t[9] = { GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
    return o <= 8 ? t[o] : GL_KEEP;
}
static u16 gl_blend(UINT b, int dst)
{
    switch (b) {
    case D3D11_BLEND_ZERO: return GL_ZERO;
    case D3D11_BLEND_ONE: return GL_ONE;
    case D3D11_BLEND_SRC_COLOR: return GL_SRC_COLOR;
    case D3D11_BLEND_INV_SRC_COLOR: return GL_ONE_MINUS_SRC_COLOR;
    case D3D11_BLEND_SRC_ALPHA: return GL_SRC_ALPHA;
    case D3D11_BLEND_INV_SRC_ALPHA: return GL_ONE_MINUS_SRC_ALPHA;
    case D3D11_BLEND_DEST_ALPHA: return GL_DST_ALPHA;
    case D3D11_BLEND_INV_DEST_ALPHA: return GL_ONE_MINUS_DST_ALPHA;
    case D3D11_BLEND_DEST_COLOR: return GL_DST_COLOR;
    case D3D11_BLEND_INV_DEST_COLOR: return GL_ONE_MINUS_DST_COLOR;
    case D3D11_BLEND_SRC_ALPHA_SAT: return GL_SRC_ALPHA_SATURATE;
    case D3D11_BLEND_BLEND_FACTOR: return GL_CONSTANT_COLOR;
    case D3D11_BLEND_INV_BLEND_FACTOR: return GL_ONE_MINUS_CONSTANT_COLOR;
    }
    return dst ? GL_ZERO : GL_ONE;                   /* dual-source blending: not available */
}
static u16 gl_blend_op(UINT o)
{
    switch (o) {
    case D3D11_BLEND_OP_SUBTRACT: return GL_FUNC_SUBTRACT;
    case D3D11_BLEND_OP_REV_SUBTRACT: return GL_FUNC_REVERSE_SUBTRACT;
    case D3D11_BLEND_OP_MIN: return GL_MIN;
    case D3D11_BLEND_OP_MAX: return GL_MAX;
    }
    return GL_FUNC_ADD;
}
static u16 gl_wrap(UINT a)
{
    switch (a) {
    case D3D11_TEXTURE_ADDRESS_WRAP: return GL_REPEAT;
    case D3D11_TEXTURE_ADDRESS_MIRROR: return GL_MIRRORED_REPEAT;
    case D3D11_TEXTURE_ADDRESS_BORDER: return GL_CLAMP_TO_BORDER;
    }
    return GL_CLAMP_TO_EDGE;
}
static drv_image *view_image(const d3d11_view *v) { return v ? v->tex->img[v->mip + v->slice * (int)v->tex->desc.MipLevels] : NULL; }

/* the bound render targets and depth buffer; 0: nothing to draw into */
static int fill_targets(d3d11_device *dev, pgl_draw_state *st)
{
    const d3d11_pipeline *p = &dev->st;
    const d3d11_view *first = NULL;
    for (int i = 0; i < 8; i++) if (p->rtv[i]) { st->color[i] = view_image(p->rtv[i]); if (!first) first = p->rtv[i]; }
    if (p->dsv) { st->depth = view_image(p->dsv); if (!first) first = p->dsv; }
    if (!first) return 0;
    UINT w, h;
    d3d11_tex_dims(first->tex, first->mip, &w, &h);
    st->fb_width = (int)w; st->fb_height = (int)h;
    if (st->depth) {                                 /* a depth buffer smaller than the render target cannot be used */
        UINT dw, dh;
        d3d11_tex_dims(p->dsv->tex, p->dsv->mip, &dw, &dh);
        if (dw < w || dh < h) st->depth = NULL;
    }
    return 1;
}
static int fill_state(d3d11_device *dev, pgl_draw_state *st)
{
    const d3d11_pipeline *p = &dev->st;
    memset(st, 0, sizeof *st);
    if (!fill_targets(dev, st)) return 0;
    D3D11_VIEWPORT vp = { 0, 0, (float)st->fb_width, (float)st->fb_height, 0, 1 };
    if (p->nvp) vp = p->vp[0];
    /* images are stored top row first: y is flipped here; pixel centres are at .5 (no half-pixel offset in Direct3D 10+) */
    st->vp_x = vp.TopLeftX; st->vp_w = vp.Width; st->vp_y = vp.TopLeftY + vp.Height; st->vp_h = -vp.Height;
    st->depth_near = vp.MinDepth; st->depth_far = vp.MaxDepth;
    st->clip_z01 = 1; st->flat_first = 1;
    static const D3D11_RASTERIZER_DESC rs_default = { D3D11_FILL_SOLID, D3D11_CULL_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, FALSE };
    const D3D11_RASTERIZER_DESC *rs = p->rs ? &p->rs->desc.rs : &rs_default;
    if (rs->ScissorEnable) {
        D3D11_RECT r = { 0, 0, 0, 0 };
        if (p->nscissor) r = p->scissor[0];
        st->scissor_on = 1; st->scissor[0] = r.left; st->scissor[1] = r.top; st->scissor[2] = r.right > r.left ? r.right - r.left : 0; st->scissor[3] = r.bottom > r.top ? r.bottom - r.top : 0;
    }
    st->front_ccw = !rs->FrontCounterClockwise;      /* clockwise on Direct3D's screen (y down) is counter-clockwise in image rows */
    st->cull = rs->CullMode == D3D11_CULL_FRONT ? 1 : rs->CullMode == D3D11_CULL_BACK ? 2 : 0;
    st->poly_front = st->poly_back = rs->FillMode == D3D11_FILL_WIREFRAME ? GL_LINE : GL_FILL;
    if (rs->DepthBias || rs->SlopeScaledDepthBias != 0.0f) { st->offset_fill = st->offset_line = st->offset_point = 1; st->offset_units = (float)rs->DepthBias; st->offset_factor = rs->SlopeScaledDepthBias; }
    st->depth_clamp = !rs->DepthClipEnable;
    st->point_size = 1.0f; st->line_width = 1.0f;
    if (p->ds) {
        const D3D11_DEPTH_STENCIL_DESC *ds = &p->ds->desc.ds;
        st->depth_test = ds->DepthEnable && st->depth; st->depth_write = ds->DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL; st->depth_func = gl_cmp(ds->DepthFunc);
        st->stencil_test = ds->StencilEnable && st->depth;
        const D3D11_DEPTH_STENCILOP_DESC *side[2] = { &ds->FrontFace, &ds->BackFace };
        for (int k = 0; k < 2; k++) {
            pgl_stencil_side *o = &st->stencil[k];
            o->func = gl_cmp(side[k]->StencilFunc); o->sfail = gl_stencil_op(side[k]->StencilFailOp); o->zfail = gl_stencil_op(side[k]->StencilDepthFailOp); o->zpass = gl_stencil_op(side[k]->StencilPassOp);
            o->ref = (u8)p->stencil_ref; o->mask = ds->StencilReadMask; o->wmask = ds->StencilWriteMask;
        }
    } else { st->depth_test = st->depth != NULL; st->depth_write = 1; st->depth_func = GL_LESS; }
    st->color_mask = 15;
    st->blend_src_rgb = st->blend_src_a = GL_ONE; st->blend_dst_rgb = st->blend_dst_a = GL_ZERO; st->blend_eq_rgb = st->blend_eq_a = GL_FUNC_ADD;
    if (p->blend) {
        const D3D11_RENDER_TARGET_BLEND_DESC *b = &p->blend->desc.blend.RenderTarget[0];
        st->blend = b->BlendEnable != 0;
        st->blend_src_rgb = gl_blend(b->SrcBlend, 0); st->blend_dst_rgb = gl_blend(b->DestBlend, 1); st->blend_eq_rgb = gl_blend_op(b->BlendOp);
        st->blend_src_a = gl_blend(b->SrcBlendAlpha, 0); st->blend_dst_a = gl_blend(b->DestBlendAlpha, 1); st->blend_eq_a = gl_blend_op(b->BlendOpAlpha);
        st->color_mask = b->RenderTargetWriteMask & 15;
    }
    memcpy(st->blend_color, p->blend_factor, sizeof st->blend_color);
    return 1;
}
static void fill_sampler(const d3d11_state *ss, const d3d11_view *v, int compare, pgl_sampler *s)
{
    static const D3D11_SAMPLER_DESC def = { D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, 0.0f, 1,
                                            D3D11_COMPARISON_NEVER, { 1, 1, 1, 1 }, -3.402823466e38f, 3.402823466e38f };
    const D3D11_SAMPLER_DESC *d = ss ? &ss->desc.samp : &def;
    UINT f = d->Filter;
    int aniso = (f & 0x40) != 0, minl = aniso || (f & 0x10), magl = aniso || (f & 0x4), mipl = aniso || (f & 0x1);
    memset(s, 0, sizeof *s);
    s->mag_filter = magl ? GL_LINEAR : GL_NEAREST;
    if (v->levels < 2) s->min_filter = minl ? GL_LINEAR : GL_NEAREST;
    else s->min_filter = minl ? (mipl ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST) : (mipl ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
    s->wrap_s = gl_wrap(d->AddressU); s->wrap_t = gl_wrap(d->AddressV); s->wrap_r = gl_wrap(d->AddressW);
    s->lod_bias = d->MipLODBias; s->min_lod = pgl_max(d->MinLOD, 0.0f); s->max_lod = pgl_min(d->MaxLOD, 1000.0f);
    s->base_level = v->mip; s->max_level = v->mip + v->levels - 1;
    memcpy(s->border, d->BorderColor, sizeof s->border);
    s->compare_mode = compare && (f & 0x80) ? GL_COMPARE_REF_TO_TEXTURE : GL_NONE; s->compare_func = gl_cmp(d->ComparisonFunc);
}

/* ==== vertices =========================================================== */
static inline float half(u16 h)
{
    u32 s = (u32)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023, v;
    if (e == 0) { if (!m) v = s; else { e = 1; while (!(m & 1024)) { m <<= 1; e--; } m &= 1023; v = s | ((e + 112) << 23) | (m << 13); } }
    else if (e == 31) v = s | 0x7F800000u | (m << 13);
    else v = s | ((e + 112) << 23) | (m << 13);
    return u2f(v);
}
/* one element -> float[4]; integer formats keep their bits. Returns the element's size in bytes (0: unknown format) */
static UINT elem_size(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: return 16;
    case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT: return 12;
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT: return 8;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT: return 8;
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT: return 4;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_R10G10B10A2_UNORM: return 4;
    case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SINT: return 4;
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT: return 2;
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SINT: return 2;
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SINT: return 1;
    default: return 0;
    }
}
static void decode(DXGI_FORMAT f, const u8 *p, float *o)
{
    u32 ib[4] = { 0, 0, 0, 1 };
    int n = 0, isint = 0;
    o[0] = o[1] = o[2] = 0; o[3] = 1;
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: memcpy(o, p, 16); return;
    case DXGI_FORMAT_R32G32B32_FLOAT: memcpy(o, p, 12); return;
    case DXGI_FORMAT_R32G32_FLOAT: memcpy(o, p, 8); return;
    case DXGI_FORMAT_R32_FLOAT: memcpy(o, p, 4); return;
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: memcpy(ib, p, 16); isint = 1; break;
    case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT: memcpy(ib, p, 12); isint = 1; break;
    case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT: memcpy(ib, p, 8); isint = 1; break;
    case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT: memcpy(ib, p, 4); isint = 1; break;
    case DXGI_FORMAT_R8G8B8A8_UNORM: for (int i = 0; i < 4; i++) o[i] = (float)p[i] * (1.0f / 255.0f); return;
    case DXGI_FORMAT_B8G8R8A8_UNORM: o[0] = (float)p[2] * (1.0f / 255.0f); o[1] = (float)p[1] * (1.0f / 255.0f); o[2] = (float)p[0] * (1.0f / 255.0f); o[3] = (float)p[3] * (1.0f / 255.0f); return;
    case DXGI_FORMAT_R8G8B8A8_SNORM: for (int i = 0; i < 4; i++) o[i] = pgl_max((float)(s8)p[i] * (1.0f / 127.0f), -1.0f); return;
    case DXGI_FORMAT_R8G8B8A8_UINT: for (int i = 0; i < 4; i++) ib[i] = p[i]; isint = 1; break;
    case DXGI_FORMAT_R8G8B8A8_SINT: for (int i = 0; i < 4; i++) ib[i] = (u32)(s32)(s8)p[i]; isint = 1; break;
    case DXGI_FORMAT_R8G8_UNORM: n = 2; /* fall through */
    case DXGI_FORMAT_R8_UNORM: if (!n) n = 1; for (int i = 0; i < n; i++) o[i] = (float)p[i] * (1.0f / 255.0f); return;
    case DXGI_FORMAT_R8G8_SNORM: n = 2; /* fall through */
    case DXGI_FORMAT_R8_SNORM: if (!n) n = 1; for (int i = 0; i < n; i++) o[i] = pgl_max((float)(s8)p[i] * (1.0f / 127.0f), -1.0f); return;
    case DXGI_FORMAT_R8G8_UINT: n = 2; /* fall through */
    case DXGI_FORMAT_R8_UINT: if (!n) n = 1; for (int i = 0; i < n; i++) ib[i] = p[i]; isint = 1; break;
    case DXGI_FORMAT_R8G8_SINT: n = 2; /* fall through */
    case DXGI_FORMAT_R8_SINT: if (!n) n = 1; for (int i = 0; i < n; i++) ib[i] = (u32)(s32)(s8)p[i]; isint = 1; break;
    case DXGI_FORMAT_R10G10B10A2_UNORM: { u32 v; memcpy(&v, p, 4); o[0] = (float)(v & 1023) * (1.0f / 1023.0f); o[1] = (float)((v >> 10) & 1023) * (1.0f / 1023.0f); o[2] = (float)((v >> 20) & 1023) * (1.0f / 1023.0f); o[3] = (float)(v >> 30) * (1.0f / 3.0f); return; }
    default: {
        /* the 16-bit families */
        u16 v[4] = { 0, 0, 0, 0 };
        int kind;                                    /* the order of the enum: 0 float 1 unorm 2 uint 3 snorm 4 sint */
        if (f >= DXGI_FORMAT_R16G16B16A16_FLOAT && f <= DXGI_FORMAT_R16G16B16A16_SINT) { n = 4; kind = (int)f - DXGI_FORMAT_R16G16B16A16_FLOAT; }
        else if (f >= DXGI_FORMAT_R16G16_FLOAT && f <= DXGI_FORMAT_R16G16_SINT) { n = 2; kind = (int)f - DXGI_FORMAT_R16G16_FLOAT; }
        else if (f >= DXGI_FORMAT_R16_FLOAT && f <= DXGI_FORMAT_R16_SINT && f != DXGI_FORMAT_D16_UNORM) { n = 1; kind = (int)f - DXGI_FORMAT_R16_FLOAT; if (kind >= 2) kind--; /* D16_UNORM sits between */ }
        else return;
        memcpy(v, p, (size_t)n * 2);
        for (int i = 0; i < n; i++) {
            if (kind == 0) o[i] = half(v[i]);
            else if (kind == 1) o[i] = (float)v[i] * (1.0f / 65535.0f);
            else if (kind == 3) o[i] = pgl_max((float)(s16)v[i] * (1.0f / 32767.0f), -1.0f);
            else if (kind == 2) { ib[i] = v[i]; isint = 1; }
            else { ib[i] = (u32)(s32)(s16)v[i]; isint = 1; }
        }
        break;
    }
    }
    if (isint) memcpy(o, ib, 16);
}
static const D3D11_INPUT_ELEMENT_DESC *find_element(const d3d11_layout *l, const char *sem, UINT index)
{
    if (!l) return NULL;
    for (UINT i = 0; i < l->nel; i++) if (l->el[i].SemanticIndex == index && !lstrcmpiA(l->names[i], sem)) return &l->el[i];
    return NULL;
}

static void *scratch(void **buf, size_t *cap, size_t need)
{
    if (*cap < need) { free(*buf); *cap = need + need / 2 + 256; *buf = malloc(*cap); if (!*buf) *cap = 0; }
    return *buf;
}

/* ==== draws ============================================================== */
static void draw(d3d11_device *dev, int indexed, UINT count, UINT start, INT base_vertex, UINT ninst, UINT start_inst)
{
    d3d11_pipeline *p = &dev->st;
    pgl_driver *drv = dev->drv;
    if (!p->vs.sh || !p->ps.sh || !count || !ninst) return;
    u32 mode;
    switch (p->topology) {
    case D3D11_PRIMITIVE_TOPOLOGY_POINTLIST: mode = GL_POINTS; break;
    case D3D11_PRIMITIVE_TOPOLOGY_LINELIST: mode = GL_LINES; break;
    case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP: mode = GL_LINE_STRIP; break;
    case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST: mode = GL_TRIANGLES; break;
    case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: mode = GL_TRIANGLE_STRIP; break;
    default: return;                                 /* adjacency and patch lists need the stages we do not have */
    }
    LOCK(dev);
    pgl_draw_state st;
    d3d11_prog *prog = fill_state(dev, &st) ? prog_get(dev, p->vs.sh, p->ps.sh) : NULL;
    if (!prog) { UNLOCK(dev); return; }
    const glsl_program *gp = prog->gp;
    st.program = prog->dp;

    /* uniforms: constant buffers and texture units */
    size_t ucap = (size_t)dev->uniform_cap * 16;
    float (*U)[4] = scratch((void **)&dev->uniforms, &ucap, (size_t)(gp->nslots + 1) * 16);
    dev->uniform_cap = (int)(ucap / 16);
    if (!U) { UNLOCK(dev); return; }
    memset(U, 0, (size_t)(gp->nslots + 1) * 16);
    int unit = 0;
    for (int s = 0; s < 2; s++) {
        const d3d11_stage *sg = s ? &p->ps : &p->vs;
        const dxbc_shader *tr = &sg->sh->tr;
        int base = s ? prog->ps_base : 0;
        for (int k = 0; k < DXBC_MAX_CB && k < D3D11_CB_SLOTS; k++) {
            const d3d11_buffer *b = sg->cb[k];
            if (!tr->cb[k].size || !b) continue;
            size_t n = (size_t)tr->cb[k].size * 16;
            if (n > b->desc.ByteWidth) n = b->desc.ByteWidth;
            memcpy(U[base + tr->cb[k].base], b->data, n);
        }
        for (int k = 0; k < tr->npairs; k++) {
            const d3d11_view *v = tr->pair[k].tex < D3D11_SRV_SLOTS ? sg->srv[tr->pair[k].tex] : NULL;
            if (unit >= PGL_MAX_TEX_UNITS) break;
            U[base + tr->pair[k].slot][0] = (float)unit;
            if (v && v->tex->drv) {
                st.tex[unit] = v->tex->drv;
                fill_sampler(tr->pair[k].samp < D3D11_SAMP_SLOTS ? sg->samp[tr->pair[k].samp] : NULL, v, tr->pair[k].compare, &st.samp[unit]);
            }
            unit++;
        }
    }
    st.uniforms = (const float (*)[4])U; st.nslots = gp->nslots;

    /* the vertices the draw reads: [first, first + nverts) of the vertex buffers */
    pgl_draw dr;
    memset(&dr, 0, sizeof dr);
    dr.mode = mode; dr.count = (int)count;
    s64 first = start;
    UINT nverts = count;
    if (indexed) {
        const d3d11_buffer *ib = p->ib;
        UINT isz = p->ib_fmt == DXGI_FORMAT_R16_UINT ? 2 : 4;
        if (!ib || (u64)p->ib_offset + ((u64)start + count) * isz > ib->desc.ByteWidth) { UNLOCK(dev); return; }
        size_t icap = dev->idx_cap * 4;
        u32 *ix = scratch((void **)&dev->idx_buf, &icap, (size_t)count * 4);
        dev->idx_cap = icap / 4;
        if (!ix) { UNLOCK(dev); return; }
        const u8 *src = ib->data + p->ib_offset + (size_t)start * isz;
        u32 lo = 0xFFFFFFFFu, hi = 0;
        for (UINT k = 0; k < count; k++) {
            u32 v;
            if (isz == 2) { u16 t; memcpy(&t, src + (size_t)k * 2, 2); v = t; } else memcpy(&v, src + (size_t)k * 4, 4);
            ix[k] = v; lo = v < lo ? v : lo; hi = v > hi ? v : hi;
        }
        if (hi - lo > (64u << 20)) { UNLOCK(dev); return; }
        for (UINT k = 0; k < count; k++) ix[k] -= lo;
        first = (s64)lo + base_vertex; nverts = hi - lo + 1;
        dr.indices = ix; dr.vertex_id_base = (int)lo;
    }
    dr.nverts = (int)nverts;

    /* attribute streams */
    struct { const D3D11_INPUT_ELEMENT_DESC *el; int src; } inst[16];
    int ninst_attr = 0, nstream = 0;
    for (int k = 0; k < gp->nvs_in; k++) if (gp->vs_in[k].src < 16) nstream++;
    size_t acap = dev->attr_cap * 16;
    float (*A)[4] = scratch((void **)&dev->attr_buf, &acap, (size_t)nstream * nverts * 16 + 16);
    dev->attr_cap = acap / 16;
    if (!A) { UNLOCK(dev); return; }
    int si = 0;
    for (int k = 0; k < gp->nvs_in; k++) {
        int src = gp->vs_in[k].src;
        if (src >= 16) continue;
        const dxbc_shader *tr = &p->vs.sh->tr;
        const dxbc_sig *sig = NULL;
        for (int q = 0; q < tr->nisgn; q++) if (tr->isgn[q].reg == src && !tr->isgn[q].sysval) { sig = &tr->isgn[q]; break; }
        const D3D11_INPUT_ELEMENT_DESC *el = sig ? find_element(p->layout, sig->name, sig->index) : NULL;
        dr.attr_const[src][3] = 1.0f;
        UINT esz = el ? elem_size(el->Format) : 0;
        const d3d11_buffer *vb = el && el->InputSlot < D3D11_VB_SLOTS ? p->vb[el->InputSlot].b : NULL;
        if (!esz || !vb) { si++; continue; }
        if (el->InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA) { if (ninst_attr < 16) { inst[ninst_attr].el = el; inst[ninst_attr].src = src; ninst_attr++; } si++; continue; }
        float (*S)[4] = A + (size_t)si * nverts;
        UINT stride = p->vb[el->InputSlot].stride;
        s64 off = (s64)p->vb[el->InputSlot].offset + el->AlignedByteOffset + first * (s64)stride;
        for (UINT v = 0; v < nverts; v++, off += stride) {
            if (off < 0 || (u64)off + esz > vb->desc.ByteWidth) { S[v][0] = S[v][1] = S[v][2] = 0; S[v][3] = 1; }      /* outside the buffer reads zero */
            else decode(el->Format, vb->data + off, S[v]);
        }
        dr.attr[src] = (const float (*)[4])S;
        si++;
    }
    /* one driver draw per instance: per-instance elements are constants of it */
    for (UINT i = 0; i < ninst; i++) {
        for (int k = 0; k < ninst_attr; k++) {
            const D3D11_INPUT_ELEMENT_DESC *el = inst[k].el;
            const d3d11_buffer *vb = p->vb[el->InputSlot].b;
            UINT step = el->InstanceDataStepRate, esz = elem_size(el->Format);
            u64 off = (u64)p->vb[el->InputSlot].offset + el->AlignedByteOffset + (u64)(start_inst + (step ? i / step : 0)) * p->vb[el->InputSlot].stride;
            float *o = dr.attr_const[inst[k].src];
            if (off + esz > vb->desc.ByteWidth) { o[0] = o[1] = o[2] = 0; o[3] = 1; } else decode(el->Format, vb->data + off, o);
        }
        dr.instance_id = (int)i;
        drv->draw(drv, &st, &dr);
    }
    dev->draws++;
    UNLOCK(dev);
}
static void WINAPI ctx_Draw(CTX *i, UINT count, UINT start) { draw(DEV(i), 0, count, start, 0, 1, 0); }
static void WINAPI ctx_DrawIndexed(CTX *i, UINT count, UINT start, INT base) { draw(DEV(i), 1, count, start, base, 1, 0); }
static void WINAPI ctx_DrawInstanced(CTX *i, UINT count, UINT ninst, UINT start, UINT start_inst) { draw(DEV(i), 0, count, start, 0, ninst, start_inst); }
static void WINAPI ctx_DrawIndexedInstanced(CTX *i, UINT count, UINT ninst, UINT start, INT base, UINT start_inst) { draw(DEV(i), 1, count, start, base, ninst, start_inst); }

/* ==== clears ============================================================= */
static void WINAPI ctx_ClearRenderTargetView(CTX *i, ID3D11RenderTargetView *rtv, const FLOAT c[4])
{
    d3d11_device *dev = DEV(i);
    d3d11_view *v = K(rtv, K_RTV);
    if (!v || !c) return;
    pgl_draw_state st;
    memset(&st, 0, sizeof st);
    UINT w, h;
    d3d11_tex_dims(v->tex, v->mip, &w, &h);
    st.color[0] = view_image(v); st.fb_width = (int)w; st.fb_height = (int)h; st.color_mask = 15;
    float col[4] = { c[0], c[1], c[2], v->tex->fi->kind == FK_BGRX ? 1.0f : c[3] };
    LOCK(dev);
    dev->drv->clear(dev->drv, &st, PGL_CLEAR_COLOR, col, 1.0f, 0, 0xFF);
    UNLOCK(dev);
}
static void WINAPI ctx_ClearDepthStencilView(CTX *i, ID3D11DepthStencilView *dsv, UINT flags, FLOAT depth, UINT8 stencil)
{
    d3d11_device *dev = DEV(i);
    d3d11_view *v = K(dsv, K_DSV);
    if (!v) return;
    pgl_draw_state st;
    memset(&st, 0, sizeof st);
    UINT w, h;
    d3d11_tex_dims(v->tex, v->mip, &w, &h);
    st.depth = view_image(v); st.fb_width = (int)w; st.fb_height = (int)h; st.depth_write = 1;
    static const float zero[4];
    LOCK(dev);
    dev->drv->clear(dev->drv, &st, ((flags & D3D11_CLEAR_DEPTH) ? PGL_CLEAR_DEPTH : 0) | ((flags & D3D11_CLEAR_STENCIL) ? PGL_CLEAR_STENCIL : 0), zero, depth, stencil, 0xFF);
    UNLOCK(dev);
}

/* ==== Map / Unmap / UpdateSubresource ==================================== */
static void tex_write(d3d11_device *dev, d3d11_tex2d *t, UINT sub, UINT x, UINT y, UINT w, UINT h, const void *data, UINT pitch)
{
    u32 *tmp = malloc((size_t)w * h * 4 + 4);
    if (!tmp) return;
    d3d11_to_image(t->fi, data, pitch, tmp, w, h);
    dev->drv->image_write(dev->drv, t->img[sub], (int)x, (int)y, (int)w, (int)h, tmp, (int)w);
    free(tmp);
}
static HRESULT WINAPI ctx_Map(CTX *i, ID3D11Resource *res, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE *m)
{
    d3d11_device *dev = DEV(i);
    d3d11_buffer *b = K(res, K_BUFFER);
    d3d11_tex2d *t = K(res, K_TEX2D);
    (void)flags;
    if (!m || (!b && !t)) return E_INVALIDARG;
    if (b) {
        if (sub) return E_INVALIDARG;
        m->pData = b->data; m->RowPitch = m->DepthPitch = b->desc.ByteWidth;
        b->mapped = 1;
        return S_OK;
    }
    if ((int)sub >= t->nsub) return E_INVALIDARG;
    UINT w, h;
    d3d11_tex_dims(t, (int)sub, &w, &h);
    UINT pitch = (d3d11_pitch(t->fi, w) + 3) & ~3u, rows = d3d11_rows(t->fi, h);
    if (!t->map_mem[sub]) t->map_mem[sub] = calloc(1, (size_t)pitch * rows + 16);
    if (!t->map_mem[sub]) return E_OUTOFMEMORY;
    t->map_pitch[sub] = pitch;
    if (type != D3D11_MAP_WRITE_DISCARD) {           /* the current contents, in the texture's own format */
        u32 *tmp = malloc((size_t)w * h * 4);
        if (!tmp) return E_OUTOFMEMORY;
        LOCK(dev);
        dev->drv->image_read(dev->drv, t->img[sub], 0, 0, (int)w, (int)h, tmp, (int)w);
        UNLOCK(dev);
        d3d11_from_image(t->fi, tmp, t->map_mem[sub], pitch, w, h);
        free(tmp);
    }
    t->map_write[sub] = type != D3D11_MAP_READ;
    m->pData = t->map_mem[sub]; m->RowPitch = pitch; m->DepthPitch = pitch * rows;
    return S_OK;
}
static void WINAPI ctx_Unmap(CTX *i, ID3D11Resource *res, UINT sub)
{
    d3d11_device *dev = DEV(i);
    d3d11_buffer *b = K(res, K_BUFFER);
    d3d11_tex2d *t = K(res, K_TEX2D);
    if (b) {
        /* a queued draw copied what it read (vertex streams, uniforms), so writes to the buffer never reach back */
        b->mapped = 0;
        return;
    }
    if (!t || (int)sub >= t->nsub || !t->map_mem[sub]) return;
    if (t->map_write[sub]) {
        UINT w, h;
        d3d11_tex_dims(t, (int)sub, &w, &h);
        LOCK(dev);
        tex_write(dev, t, sub, 0, 0, w, h, t->map_mem[sub], t->map_pitch[sub]);
        UNLOCK(dev);
        t->map_write[sub] = 0;
    }
}
static void WINAPI ctx_UpdateSubresource(CTX *i, ID3D11Resource *res, UINT sub, const D3D11_BOX *box, const void *data, UINT row_pitch, UINT depth_pitch)
{
    d3d11_device *dev = DEV(i);
    d3d11_buffer *b = K(res, K_BUFFER);
    d3d11_tex2d *t = K(res, K_TEX2D);
    (void)depth_pitch;
    if (!data) return;
    if (b) {
        UINT l = box ? box->left : 0, r = box ? box->right : b->desc.ByteWidth;
        if (l < r && r <= b->desc.ByteWidth) memcpy(b->data + l, data, r - l);
        return;
    }
    if (!t || (int)sub >= t->nsub) return;
    UINT w, h;
    d3d11_tex_dims(t, (int)sub, &w, &h);
    UINT x0 = box ? box->left : 0, y0 = box ? box->top : 0, x1 = box ? box->right : w, y1 = box ? box->bottom : h;
    if (x0 >= x1 || y0 >= y1 || x1 > ((w + 3) & ~3u) || y1 > ((h + 3) & ~3u)) return;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    LOCK(dev);
    tex_write(dev, t, sub, x0, y0, x1 - x0, y1 - y0, data, row_pitch ? row_pitch : d3d11_pitch(t->fi, x1 - x0));
    UNLOCK(dev);
}

/* ==== copies, mipmaps ==================================================== */
static void WINAPI ctx_CopySubresourceRegion(CTX *i, ID3D11Resource *dst, UINT dsub, UINT dx, UINT dy, UINT dz, ID3D11Resource *src, UINT ssub, const D3D11_BOX *box)
{
    d3d11_device *dev = DEV(i);
    d3d11_buffer *db = K(dst, K_BUFFER), *sb = K(src, K_BUFFER);
    d3d11_tex2d *dt = K(dst, K_TEX2D), *stx = K(src, K_TEX2D);
    (void)dz;
    if (db && sb) {
        UINT l = box ? box->left : 0, r = box ? box->right : sb->desc.ByteWidth;
        if (l < r && r <= sb->desc.ByteWidth && (u64)dx + (r - l) <= db->desc.ByteWidth) memmove(db->data + dx, sb->data + l, r - l);
        return;
    }
    if (!dt || !stx || (int)dsub >= dt->nsub || (int)ssub >= stx->nsub || dt->fi->depth != stx->fi->depth) return;
    UINT sw, sh, dw, dh;
    d3d11_tex_dims(stx, (int)ssub, &sw, &sh); d3d11_tex_dims(dt, (int)dsub, &dw, &dh);
    UINT x0 = box ? box->left : 0, y0 = box ? box->top : 0, x1 = box ? PGL_MIN(box->right, sw) : sw, y1 = box ? PGL_MIN(box->bottom, sh) : sh;
    if (x0 >= x1 || y0 >= y1 || dx >= dw || dy >= dh) return;
    UINT w = PGL_MIN(x1 - x0, dw - dx), h = PGL_MIN(y1 - y0, dh - dy);
    u32 *tmp = malloc((size_t)w * h * 4);
    if (!tmp) return;
    LOCK(dev);
    dev->drv->image_read(dev->drv, stx->img[ssub], (int)x0, (int)y0, (int)w, (int)h, tmp, (int)w);
    /* the images hold BGRA whatever the formats; X8 targets keep an opaque alpha */
    if (dt->fi->kind == FK_BGRX) for (size_t k = 0; k < (size_t)w * h; k++) tmp[k] |= 0xFF000000u;
    dev->drv->image_write(dev->drv, dt->img[dsub], (int)dx, (int)dy, (int)w, (int)h, tmp, (int)w);
    UNLOCK(dev);
    free(tmp);
}
static void WINAPI ctx_CopyResource(CTX *i, ID3D11Resource *dst, ID3D11Resource *src)
{
    d3d11_tex2d *dt = K(dst, K_TEX2D), *stx = K(src, K_TEX2D);
    if (K(dst, K_BUFFER)) { ctx_CopySubresourceRegion(i, dst, 0, 0, 0, 0, src, 0, NULL); return; }
    if (!dt || !stx) return;
    for (int s = 0; s < dt->nsub && s < stx->nsub; s++) ctx_CopySubresourceRegion(i, dst, (UINT)s, 0, 0, 0, src, (UINT)s, NULL);
}
static void WINAPI ctx_ResolveSubresource(CTX *i, ID3D11Resource *dst, UINT dsub, ID3D11Resource *src, UINT ssub, DXGI_FORMAT f)
{ (void)f; ctx_CopySubresourceRegion(i, dst, dsub, 0, 0, 0, src, ssub, NULL); }      /* no multisampling: a copy */
static void WINAPI ctx_GenerateMips(CTX *i, ID3D11ShaderResourceView *srv)
{
    d3d11_device *dev = DEV(i);
    d3d11_view *v = K(srv, K_SRV);
    if (!v || v->tex->fi->depth) return;
    d3d11_tex2d *t = v->tex;
    int mips = (int)t->desc.MipLevels;
    LOCK(dev);
    for (int slice = 0; slice < (int)t->desc.ArraySize; slice++) {
        UINT w, h;
        d3d11_tex_dims(t, v->mip, &w, &h);
        u32 *cur = malloc((size_t)w * h * 4);
        if (!cur) break;
        dev->drv->image_read(dev->drv, t->img[v->mip + slice * mips], 0, 0, (int)w, (int)h, cur, (int)w);
        for (int lv = v->mip + 1; lv < v->mip + v->levels; lv++) {
            UINT nw = PGL_MAX(1u, w / 2), nh = PGL_MAX(1u, h / 2);
            u32 *nx = malloc((size_t)nw * nh * 4);
            if (!nx) break;
            for (UINT y = 0; y < nh; y++) for (UINT x = 0; x < nw; x++) {       /* 2x2 box filter */
                UINT x0 = PGL_MIN(x * 2, w - 1), x1 = PGL_MIN(x * 2 + 1, w - 1), y0 = PGL_MIN(y * 2, h - 1), y1 = PGL_MIN(y * 2 + 1, h - 1);
                u32 a = cur[(size_t)y0 * w + x0], b = cur[(size_t)y0 * w + x1], c = cur[(size_t)y1 * w + x0], d = cur[(size_t)y1 * w + x1], o = 0;
                for (int sft = 0; sft < 32; sft += 8) o |= ((((a >> sft) & 255) + ((b >> sft) & 255) + ((c >> sft) & 255) + ((d >> sft) & 255) + 2) >> 2) << sft;
                nx[(size_t)y * nw + x] = o;
            }
            dev->drv->image_write(dev->drv, t->img[lv + slice * mips], 0, 0, (int)nw, (int)nh, nx, (int)nw);
            free(cur); cur = nx; w = nw; h = nh;
        }
        free(cur);
    }
    UNLOCK(dev);
}

/* ==== queries, misc ====================================================== */
static void WINAPI ctx_Begin(CTX *i, ID3D11Asynchronous *a) { (void)i; (void)a; }
static void WINAPI ctx_End(CTX *i, ID3D11Asynchronous *a) { (void)i; (void)a; }
static HRESULT WINAPI ctx_GetData(CTX *i, ID3D11Asynchronous *a, void *data, UINT size, UINT flags)
{
    d3d11_device *dev = DEV(i);
    d3d11_query *q = K(a, K_QUERY);
    if (!q) return E_INVALIDARG;
    if (!(flags & D3D11_ASYNC_GETDATA_DONOTFLUSH)) { LOCK(dev); dev->drv->flush(dev->drv); UNLOCK(dev); }
    if (!data || !size) return S_OK;
    memset(data, 0, size);
    switch (q->desc.Query) {
    case D3D11_QUERY_EVENT: case D3D11_QUERY_OCCLUSION_PREDICATE: if (size >= sizeof(BOOL)) *(BOOL *)data = TRUE; break;
    case D3D11_QUERY_OCCLUSION: if (size >= 8) *(UINT64 *)data = 1; break;         /* not counted: "something was drawn" */
    case D3D11_QUERY_TIMESTAMP: if (size >= 8) *(UINT64 *)data = plat_usec(); break;
    case D3D11_QUERY_TIMESTAMP_DISJOINT: if (size >= sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT)) ((D3D11_QUERY_DATA_TIMESTAMP_DISJOINT *)data)->Frequency = 1000000; break;
    default: break;
    }
    return S_OK;
}
static void WINAPI ctx_SetPredication(CTX *i, ID3D11Predicate *p, WINBOOL v) { (void)i; (void)p; (void)v; }
static void WINAPI ctx_GetPredication(CTX *i, ID3D11Predicate **p, WINBOOL *v) { (void)i; if (p) *p = NULL; if (v) *v = FALSE; }
static void WINAPI ctx_SetResourceMinLOD(CTX *i, ID3D11Resource *r, FLOAT lod) { (void)i; (void)r; (void)lod; }
static FLOAT WINAPI ctx_GetResourceMinLOD(CTX *i, ID3D11Resource *r) { (void)i; (void)r; return 0.0f; }
static void WINAPI ctx_ClearState(CTX *i)
{
    d3d11_device *d = DEV(i);
    LOCK(d);
    d3d11_pipeline_release(d);
    memset(&d->st, 0, sizeof d->st);
    d->st.blend_factor[0] = d->st.blend_factor[1] = d->st.blend_factor[2] = d->st.blend_factor[3] = 1.0f; d->st.sample_mask = 0xFFFFFFFFu;
    UNLOCK(d);
}
static void WINAPI ctx_Flush(CTX *i) { d3d11_device *d = DEV(i); LOCK(d); d->drv->flush(d->drv); UNLOCK(d); }
static D3D11_DEVICE_CONTEXT_TYPE WINAPI ctx_GetType(CTX *i) { (void)i; return D3D11_DEVICE_CONTEXT_IMMEDIATE; }
static UINT WINAPI ctx_GetContextFlags(CTX *i) { (void)i; return 0; }
static HRESULT WINAPI ctx_FinishCommandList(CTX *i, WINBOOL restore, ID3D11CommandList **out) { (void)i; (void)restore; if (out) *out = NULL; return DXGI_ERROR_INVALID_CALL; }     /* only deferred contexts record */
static void WINAPI ctx_SOGetTargets(CTX *i, UINT n, ID3D11Buffer **b) { (void)i; if (b) for (UINT k = 0; k < n; k++) b[k] = NULL; }
static HRESULT WINAPI stub_notimpl(void) { return E_NOTIMPL; }

void d3d11_init_context_vtbl(ID3D11DeviceContextVtbl *v)
{
    void **raw = (void **)v;
    for (size_t k = 0; k < sizeof *v / sizeof(void *); k++) raw[k] = (void *)stub_notimpl;       /* draws of stages we do not have, indirect draws, compute: nothing happens */
    #define M(n) v->n = ctx_##n
    M(QueryInterface); M(AddRef); M(Release); M(GetDevice); M(GetPrivateData); M(SetPrivateData); M(SetPrivateDataInterface);
    M(VSSetConstantBuffers); M(PSSetShaderResources); M(PSSetShader); M(PSSetSamplers); M(VSSetShader); M(DrawIndexed); M(Draw); M(Map); M(Unmap); M(PSSetConstantBuffers);
    M(IASetInputLayout); M(IASetVertexBuffers); M(IASetIndexBuffer); M(DrawIndexedInstanced); M(DrawInstanced); M(IASetPrimitiveTopology); M(VSSetShaderResources); M(VSSetSamplers);
    M(Begin); M(End); M(GetData); M(SetPredication); M(OMSetRenderTargets); M(OMSetRenderTargetsAndUnorderedAccessViews); M(OMSetBlendState); M(OMSetDepthStencilState);
    M(RSSetState); M(RSSetViewports); M(RSSetScissorRects); M(CopySubresourceRegion); M(CopyResource); M(UpdateSubresource); M(ClearRenderTargetView); M(ClearDepthStencilView);
    M(GenerateMips); M(SetResourceMinLOD); M(GetResourceMinLOD); M(ResolveSubresource);
    M(VSGetConstantBuffers); M(PSGetShaderResources); M(PSGetShader); M(PSGetSamplers); M(VSGetShader); M(PSGetConstantBuffers); M(IAGetInputLayout); M(IAGetVertexBuffers);
    M(IAGetIndexBuffer); M(IAGetPrimitiveTopology); M(VSGetShaderResources); M(VSGetSamplers); M(GetPredication); M(OMGetRenderTargets); M(OMGetRenderTargetsAndUnorderedAccessViews);
    M(OMGetBlendState); M(OMGetDepthStencilState); M(SOGetTargets); M(RSGetState); M(RSGetViewports); M(RSGetScissorRects); M(ClearState); M(Flush); M(GetType); M(GetContextFlags);
    M(FinishCommandList);
    #undef M
    /* geometry / hull / domain / compute stages: the setters do nothing, the getters return NULL */
    #define NS(n) v->n = (void *)null_set
    #define NA(n) v->n = (void *)null_get_array
    #define NG(n) v->n = (void *)null_get_shader
    NS(GSSetConstantBuffers); NS(GSSetShader); NS(GSSetShaderResources); NS(GSSetSamplers); NS(HSSetShaderResources); NS(HSSetShader); NS(HSSetSamplers); NS(HSSetConstantBuffers);
    NS(DSSetShaderResources); NS(DSSetShader); NS(DSSetSamplers); NS(DSSetConstantBuffers); NS(CSSetShaderResources); NS(CSSetUnorderedAccessViews); NS(CSSetShader); NS(CSSetSamplers);
    NS(CSSetConstantBuffers); NS(SOSetTargets); NS(DrawAuto); NS(DrawIndexedInstancedIndirect); NS(DrawInstancedIndirect); NS(Dispatch); NS(DispatchIndirect);
    NS(ClearUnorderedAccessViewUint); NS(ClearUnorderedAccessViewFloat); NS(CopyStructureCount); NS(ExecuteCommandList);
    NA(GSGetConstantBuffers); NA(GSGetShaderResources); NA(GSGetSamplers); NA(HSGetShaderResources); NA(HSGetSamplers); NA(HSGetConstantBuffers); NA(DSGetShaderResources); NA(DSGetSamplers);
    NA(DSGetConstantBuffers); NA(CSGetShaderResources); NA(CSGetUnorderedAccessViews); NA(CSGetSamplers); NA(CSGetConstantBuffers);
    NG(GSGetShader); NG(HSGetShader); NG(DSGetShader); NG(CSGetShader);
    #undef NS
    #undef NA
    #undef NG
}
