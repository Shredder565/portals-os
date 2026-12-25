/*
 * gen9_eu.h - Intel Gen9 (Skylake, Kaby Lake, Coffee Lake, Comet Lake)
 * execution units: the machine code our shader compiler (gen9_comp.c) emits
 * and what it reports about a shader to the state emitter (gen9_drv.c).
 *
 * Layouts are Intel's: "Skylake Graphics Programmer's Reference Manual",
 * vol. 7 "3D-Media-GPGPU" (EU instruction formats, thread payloads,
 * message descriptors) and vol. 2d (structures).
 */
#ifndef PGL_GEN9_EU_H
#define PGL_GEN9_EU_H

#include "glsl.h"

/* native instruction opcodes */
enum { EU_MOV = 1, EU_SEL = 2, EU_NOT = 4, EU_AND = 5, EU_OR = 6, EU_XOR = 7, EU_SHR = 8, EU_SHL = 9, EU_ASR = 12, EU_CMP = 16,
       EU_IF = 34, EU_ELSE = 36, EU_ENDIF = 37, EU_WHILE = 39, EU_BREAK = 40, EU_SEND = 49, EU_SENDC = 50, EU_MATH = 56,
       EU_ADD = 64, EU_MUL = 65, EU_FRC = 67, EU_RNDD = 69, EU_RNDE = 70, EU_RNDZ = 71, EU_PLN = 90, EU_MAD = 91,
       EU_DO = 200 /* not an instruction: where a loop starts */ };
enum { EU_CMOD_Z = 1, EU_CMOD_NZ, EU_CMOD_G, EU_CMOD_GE, EU_CMOD_L, EU_CMOD_LE };
enum { EU_MATH_INV = 1, EU_MATH_LOG, EU_MATH_EXP, EU_MATH_SQRT, EU_MATH_RSQ, EU_MATH_SIN, EU_MATH_COS, EU_MATH_FDIV = 9, EU_MATH_POW, EU_MATH_IQOT = 12, EU_MATH_IREM };
enum { EU_UD, EU_D, EU_UW, EU_W, EU_UB, EU_B, EU_DF, EU_F, EU_UQ, EU_Q, EU_IMM_V = 6 /* immediates: 8 signed nibbles as words */ };
enum { EU_ARF, EU_GRF, EU_FILE_IMM = 3 };
/* shared functions (message targets) */
enum { SFID_NULL = 0, SFID_SAMPLER = 2, SFID_GATEWAY = 3, SFID_DP_SAMPLER = 4, SFID_RENDER = 5, SFID_URB = 6, SFID_SPAWNER = 7, SFID_DATA = 10 };

/* binding table slots. Fragment: render targets, the uniform buffer (indexed uniforms), textures; vertex: uniform buffer, textures */
#define GEN9_MAX_TEX 16

/* what the state block bakes into a fragment program */
typedef struct gen9_fs_key {
    u8 rt_mask;                  /* colour attachments that exist */
    u8 two_side, flatshade;      /* only set where the program has such varyings */
    u8 alpha_func;               /* 0: no alpha test, else GL_xxx & 7 | 8 */
} gen9_fs_key;

enum { GEN9_PUSH_UNIFORM, GEN9_PUSH_CONST, GEN9_PUSH_ALPHAREF };
typedef struct { u16 kind, comp; u32 v; } gen9_push;     /* one 32-bit push constant: uniform slot v component comp, or the value v */
#define GEN9_MAX_PUSH 256

typedef struct gen9_kernel { u32 *code; int size; int grf_start; int ninst, nspill; } gen9_kernel;   /* size in bytes */

typedef struct gen9_shader {
    gen9_kernel k8, k16;         /* k16.code NULL: only SIMD8 */
    gen9_push push[GEN9_MAX_PUSH];
    int npush;
    struct { int slot; u8 target; } tex[GEN9_MAX_TEX];
    int ntex;                    /* binding table entries tex_base + i, sampler i */
    int uses_ubo, ubo_bti, tex_base;
    int scratch;                 /* bytes per thread, 0 = none */
    /* fragment */
    int nrt, uses_kill, uses_depth, uses_w, writes_depth, linear_bary;
    int nattr;                   /* varyings after position / clip distances (vec4 slots) */
    u32 flat_mask, point_mask;
    /* vertex */
    int nelem, vue_slots, clip_slots;
    char why[96];                /* the reason, when the compiler refused */
} gen9_shader;

/* varying slots both stages agree on: gp->vary[0..nvary), the back colours, gl_PointCoord. Returns their number */
int gen9_varying_layout(const glsl_program *gp, int back_slot[PGL_MAX_VARYING], int *point_slot);
/* 1 on success; 0: the program cannot run on the GPU (s->why says what is in the way). limit: GRFs the register allocator
 * may use (tests force spilling with a small one); 0 = all */
int  gen9_compile_vs(const glsl_program *gp, gen9_shader *s, int limit);
int  gen9_compile_fs(const glsl_program *gp, const gen9_fs_key *key, gen9_shader *s, int limit);
void gen9_shader_free(gen9_shader *s);

#endif
