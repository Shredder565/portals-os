/*
 * sim_ws.c - a gen9_winsys (win32/opengl/src/gen9.h) on the interpreter:
 * buffers are ordinary memory in a flat table of GPU addresses, a submitted
 * batch is executed at once. Portable: also linked into the Direct3D DLLs
 * for the scene tests under Wine (run.sh). PGL_GEN9_FAIL_AT=n makes batch n
 * and the later ones fail like a hung GPU.
 */
#include "gen9.h"
#include "sim_ws.h"
#include <stdio.h>

typedef struct { u32 gpu, size; u8 *cpu; int own; } ent;
typedef struct { gen9_winsys w; ent *e; int n, cap; u32 next; u64 fence; gen9_sim sim; int dead, fail_at; } simws;
static simws *current;

static u8 *translate(void *ctx, unsigned long long gpu, int write)
{
    simws *s = ctx; (void)write;
    int lo = 0, hi = s->n - 1;                /* sorted by address: buffers are only ever appended */
    while (lo <= hi) { int m = (lo + hi) / 2; if (gpu < s->e[m].gpu) hi = m - 1; else if (gpu >= (u64)s->e[m].gpu + s->e[m].size) lo = m + 1; else return s->e[m].cpu ? s->e[m].cpu + (gpu - s->e[m].gpu) : NULL; }
    return NULL;
}
static int add(simws *s, void *cpu, u32 size, int own, gen9_bo *bo)
{
    size = (size + 4095) & ~4095u;
    if ((u64)s->next + size > 0xF0000000u) {                  /* start again at the lowest free address */
        fprintf(stderr, "sim: out of GPU addresses\n"); return 0;
    }
    if (s->n == s->cap) {
        int k = 0; for (int i = 0; i < s->n; i++) if (s->e[i].cpu) s->e[k++] = s->e[i];
        s->n = k;
        if (s->n * 2 > s->cap || !s->cap) { s->cap = s->cap ? s->cap * 2 : 256; s->e = realloc(s->e, sizeof(ent) * (size_t)s->cap); }
    }
    s->e[s->n++] = (ent){ s->next, size, cpu, own };
    bo->handle = 0; bo->gpu = s->next; bo->size = size; bo->cpu = cpu;
    s->next += size + 4096;                    /* an unmapped page after every buffer: overruns fault */
    return 1;
}
static int bo_create(gen9_winsys *w, u32 size, gen9_bo *bo) { void *p = pgl_aligned_alloc((size + 4095) & ~4095u); return p && add((simws *)w, p, size, 1, bo); }
static int bo_wrap(gen9_winsys *w, void *mem, u32 size, gen9_bo *bo) { return add((simws *)w, mem, size, 0, bo); }
static void bo_free(gen9_winsys *w, gen9_bo *bo)
{
    simws *s = (simws *)w;
    for (int i = 0; i < s->n; i++) if (s->e[i].cpu && s->e[i].gpu == bo->gpu) { if (s->e[i].own) pgl_aligned_free(s->e[i].cpu); s->e[i].cpu = NULL; }
    memset(bo, 0, sizeof *bo);
}
void (*gen9_batch_hook)(const u32 *batch, u32 bytes, u8 *(*xl)(void *, unsigned long long, int), void *ctx);
void (*gen9_struct_hook)(const char *name, const void *data, int bytes);
void (*gen9_rt_hook)(int x, int y, int rt, const unsigned c[4]);
static int submit(gen9_winsys *w, u32 batch, u32 bytes, u64 *fence)
{
    simws *s = (simws *)w;
    *fence = ++s->fence;
    if (gen9_batch_hook) gen9_batch_hook((const u32 *)translate(s, batch, 0), bytes, translate, s);
    if (s->fail_at && (int)s->fence >= s->fail_at) { s->dead = 1; return 1; }
    if (!s->dead && gen9_sim_run(&s->sim, batch) != 0) { fprintf(stderr, "sim: batch %llu: %s\n", (unsigned long long)s->fence, s->sim.error); s->dead = 1; }
    return 1;
}
static int wait(gen9_winsys *w, u64 fence, int ms) { (void)fence; (void)ms; return ((simws *)w)->dead ? -1 : 1; }
static gen9_sim last;
static void keep(simws *s) { gen9_sim *a = &last, *b = &s->sim;
    a->prims += b->prims; a->pixels += b->pixels; a->vs_threads += b->vs_threads; a->ps8_threads += b->ps8_threads; a->ps16_threads += b->ps16_threads; a->eu_insts += b->eu_insts;
    a->faults += b->faults; a->violations += b->violations; a->scratch_msgs += b->scratch_msgs; a->sampler_msgs += b->sampler_msgs; a->hung |= b->hung;
    for (int i = 0; i < 8; i++) a->used_ops[i] |= b->used_ops[i];
    for (int i = 0; i < 64; i++) a->msg_seen[i] |= b->msg_seen[i];
    if (!a->error[0]) memcpy(a->error, b->error, sizeof a->error); }
static void destroy(gen9_winsys *w)
{
    simws *s = (simws *)w;
    keep(s);
    gen9_sim_free(&s->sim);
    for (int i = 0; i < s->n; i++) if (s->e[i].cpu && s->e[i].own) pgl_aligned_free(s->e[i].cpu);
    if (current == s) current = NULL;
    free(s->e); free(s);
}
const gen9_sim *sim_total(void) { static gen9_sim t; t = last; if (current) { gen9_sim k = last; keep(current); t = last; last = k; } return &t; }

/* ---- counters and dumps ---- */
#define MAXD 64
static pgl_driver *drivers[MAXD]; static void (*inner[MAXD])(pgl_driver *); static int ndrivers;
static gen9_stats total;
static void add_stats(pgl_driver *d)
{
    gen9_stats s; gen9_driver_stats(d, &s);
    total.gpu_draws += s.gpu_draws; total.sw_draws += s.sw_draws; total.clears += s.clears; total.batches += s.batches; total.lost += s.lost;
    if (s.sw_draws || s.lost) memcpy(total.last_reason, s.last_reason, sizeof total.last_reason);
}
static void counted_destroy(pgl_driver *d)
{
    d->flush(d); add_stats(d);
    for (int i = 0; i < ndrivers; i++) if (drivers[i] == d) { void (*f)(pgl_driver *) = inner[i]; ndrivers--; drivers[i] = drivers[ndrivers]; inner[i] = inner[ndrivers]; f(d); return; }
}
static const char *dir;
static void put(const char *ext, const void *p, u32 n)       /* PGL_GEN9_DUMP_EVERY=n: only every n-th */
{
    static int k, every; char f[400];
    if (!every) { const char *e = getenv("PGL_GEN9_DUMP_EVERY"); every = e && atoi(e) > 0 ? atoi(e) : 1; }
    if (k % every) { k++; return; }
    snprintf(f, sizeof f, "%s/%05d.%s", dir, k++, ext); FILE *o = fopen(f, "wb"); if (o) { fwrite(p, 1, n, o); fclose(o); } }
static void code(u32 gpu, const u32 *c, int size, int start) { (void)gpu; (void)start; put("bin", c, (u32)size); }
static void batch(const u32 *b, u32 bytes, u8 *(*xl)(void *, unsigned long long, int), void *ctx) { (void)xl; (void)ctx; put("batch", b, bytes); }
static void structure(const char *name, const void *data, int bytes)      /* DIR/state.txt: each different structure once */
{
    static u64 seen[65536]; static FILE *o;
    u64 h = 1469598103934665603ull;
    for (int i = 0; i < bytes; i++) h = (h ^ ((const u8 *)data)[i]) * 1099511628211ull;
    for (const char *c = name; *c; c++) h = (h ^ (u8)*c) * 1099511628211ull;
    u32 i = (u32)h & 65535;
    if (seen[i] == h) return;
    seen[i] = h;
    if (!o) { char f[400]; snprintf(f, sizeof f, "%s/state.txt", dir); o = fopen(f, "w"); if (!o) return; }
    fprintf(o, "%s", name);
    for (int k = 0; k < bytes; k += 4) { u32 v; memcpy(&v, (const u8 *)data + k, 4); fprintf(o, " %08x", v); }
    fprintf(o, "\n"); fflush(o);
}
static void report(void)
{
    for (int i = 0; i < ndrivers; i++) add_stats(drivers[i]);
    const gen9_sim *s = sim_total();
    const char *f = getenv("PGL_GEN9_REPORT"); FILE *o = f ? fopen(f, "a") : stdout;
    if (!o) o = stdout;
    #define N(x) (unsigned)(x)
    fprintf(o, "GEN9 gpu_draws=%u sw_draws=%u clears=%u batches=%u lost=%d prims=%u pixels=%u vs=%u ps8=%u ps16=%u eu=%u sampler=%u scratch=%u violations=%u faults=%u%s%s%s%s%s%s\n",
           N(total.gpu_draws), N(total.sw_draws), N(total.clears), N(total.batches), total.lost, N(s->prims), N(s->pixels), N(s->vs_threads), N(s->ps8_threads), N(s->ps16_threads),
           N(s->eu_insts), N(s->sampler_msgs), N(s->scratch_msgs), N(s->violations), N(s->faults), s->error[0] ? " first=\"" : "", s->error, s->error[0] ? "\"" : "", total.last_reason[0] ? " software=\"" : "", total.last_reason, total.last_reason[0] ? "\"" : "");
    if (o != stdout) fclose(o);
}
void sim_attach(pgl_driver *d)
{
    static int once;
    if (!once) { once = 1; atexit(report); }
    if (ndrivers < MAXD) { drivers[ndrivers] = d; inner[ndrivers++] = d->destroy; d->destroy = counted_destroy; }
}

gen9_winsys *sim_winsys(void)
{
    simws *s = pgl_zalloc(sizeof *s);
    pgl_snprintf(s->w.name, sizeof s->w.name, "interpreted Gen9");
    s->w.vs_threads = 336; s->w.ps_threads = 64; s->w.urb_kb = 192;
    s->w.bo_create = bo_create; s->w.bo_wrap = bo_wrap; s->w.bo_free = bo_free; s->w.submit = submit; s->w.wait = wait; s->w.destroy = destroy;
    s->next = 0x41000000;               /* high: nothing may rely on small addresses */
    s->sim.translate = translate; s->sim.ctx = s; s->sim.urb_kb = 192;
    const char *f = getenv("PGL_GEN9_FAIL_AT"); if (f) s->fail_at = atoi(f);
    const char *l = getenv("PGL_GEN9_GRFS"); if (l) gen9_grf_limit = atoi(l);
    dir = getenv("PGL_GEN9_DUMP"); if (dir) { gen9_code_hook = code; gen9_batch_hook = batch; gen9_struct_hook = structure; }
    s->sim.on_struct = gen9_struct_hook; s->sim.on_rt = gen9_rt_hook;
    current = s;
    return &s->w;
}
