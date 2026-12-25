/*
 * sim.h - an interpreter for what the Intel Gen9 backend hands the GPU: the
 * 3D command stream, the fixed functions (vertex fetch, clipper, setup,
 * rasteriser, sampler, depth / stencil, blending) and the EU instructions.
 *
 * Written from the SKL PRM's descriptions and kept apart from the backend:
 * it shares no header, no constant and no helper with win32/opengl/src. It
 * follows addresses through a translate() callback, so it can run on a flat
 * map of buffers (sim_ws.c) or on the page tables the kernel driver built
 * (kernel/), and it reports what the documentation forbids ("violations")
 * besides drawing.
 */
#ifndef GEN9_SIM_H
#define GEN9_SIM_H

typedef struct gen9_sim {
    /* the memory behind a GPU address; valid to the end of the 4 KB page. NULL: not mapped (a fault) */
    unsigned char *(*translate)(void *ctx, unsigned long long gpu, int write);
    void *ctx;
    int urb_kb;
    /* results */
    unsigned long long prims, pixels, vs_threads, ps8_threads, ps16_threads, eu_insts, faults, violations, scratch_msgs, sampler_msgs;
    char error[400];                 /* the first violation or fault */
    unsigned long long fault_addr;
    long long inst_limit;            /* a thread running longer: "hung" */
    int hung;
    unsigned used_ops[8];            /* bitmap of EU opcodes executed */
    unsigned char msg_seen[64];      /* sampler message types */
    void (*on_struct)(const char *name, const void *data, int bytes);     /* optional: sees every state structure the simulated GPU reads */
    void (*on_rt)(int x, int y, int rt, const unsigned c[4]);     /* optional: raw colours a fragment shader wrote (before blending) */
    void *priv;
} gen9_sim;

/* run a batch buffer; 0: reached MI_BATCH_BUFFER_END, -1: a fault, an unknown command, or a hang */
int  gen9_sim_run(gen9_sim *s, unsigned long long batch);
void gen9_sim_free(gen9_sim *s);

#endif
