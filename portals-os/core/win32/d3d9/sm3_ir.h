/*
 * sm3_ir.h - Direct3D 9 shader byte code (vs_1_1 ... vs_3_0, ps_1_1 ...
 * ps_3_0) to the shader IR of win32/opengl/src/ir.h. Portable C: the same
 * file is built into d3d9.dll and into the host unit tests (tests/d3d).
 */
#ifndef PORTALS_SM3_IR_H
#define PORTALS_SM3_IR_H

#include "ir_build.h"

/* D3DDECLUSAGE */
enum { SM3_U_POSITION, SM3_U_BLENDWEIGHT, SM3_U_BLENDINDICES, SM3_U_NORMAL, SM3_U_PSIZE, SM3_U_TEXCOORD, SM3_U_TANGENT, SM3_U_BINORMAL,
       SM3_U_TESSFACTOR, SM3_U_POSITIONT, SM3_U_COLOR, SM3_U_FOG, SM3_U_DEPTH, SM3_U_SAMPLE };

/* The canonical varying slots every Direct3D 9 vertex stage writes and every pixel stage reads, so any
 * vertex shader (or the fixed-function vertex pipeline) pairs with any pixel shader (or the fixed-function
 * pixel pipeline): colours 0-1, texture coordinates 0-9, fog, then the other usages of SM3. */
enum { SM3_V_COLOR0 = 0, SM3_V_TEX0 = 2, SM3_V_FOG = 12, SM3_V_NORMAL0 = 13, SM3_V_TANGENT = 15, SM3_V_BINORMAL = 16, SM3_V_POSITION1 = 17,
       SM3_V_BLENDWEIGHT = 18, SM3_V_BLENDINDICES = 19, SM3_V_DEPTH = 20, SM3_V_COUNT = 21 };
int sm3_vary_slot(int usage, int index);         /* -1: no slot for that semantic */

/* where the constants live in the uniform storage (vec4 slots); ints and bools are stored as floats */
typedef struct sm3_layout {
    int vs_c, vs_i, vs_b;                        /* first slot of c0, i0, b0 of vertex shaders */
    int ps_c, ps_i, ps_b;
    int vs_samp, ps_samp;                        /* slot of sampler 0: its .x is the texture unit */
    int fog_color, fog_params;                   /* (r, g, b, _), (start, end, density, 1 / (end - start)) for the pixel fog below */
} sm3_layout;

enum { SM3_FOG_NONE, SM3_FOG_VERTEX, SM3_FOG_LINEAR, SM3_FOG_EXP, SM3_FOG_EXP2 };
typedef struct sm3_options {
    int fog;                                     /* pixel shaders below 3.0: blend with the fog colour after the shader (SM3_FOG_*) */
    u32 cube_mask;                               /* ps_1_x has no sampler declarations: bit n = stage n holds a cube map */
} sm3_options;

typedef struct sm3_shader {
    int is_ps, major, minor;
    ir_prog ir;
    /* vertex shader */
    struct { u8 usage, index; u16 reg; } in[16]; int nin;        /* attribute registers v#: semantic and IR register */
    int pos_reg, psize_reg;
    s16 out[SM3_V_COUNT];                        /* IR register of each varying slot, -1 */
    /* pixel shader */
    struct { u16 reg; s16 src; } ps_in[SM3_V_COUNT + 2]; int nps_in;   /* IR register <- varying slot or PGL_FIN_* */
    int color_reg[4], depth_reg;
    /* both */
    u8  samp_target[16];                         /* PGL_TEX_* per sampler */
    u32 samp_used;
    int max_const;                               /* highest float constant read + 1 (256 / 224 with relative addressing) */
} sm3_shader;

/* tokens: the byte code from the version token on (DWORDs); ntokens: an upper bound, or 0 to trust the END token */
int  sm3_translate(const u32 *tokens, int ntokens, const sm3_layout *lay, const sm3_options *opt, sm3_shader *out, char *err, int errlen);
void sm3_free(sm3_shader *s);
int  sm3_length(const u32 *tokens, int max);     /* tokens up to and including END; 0 if malformed */

#endif
