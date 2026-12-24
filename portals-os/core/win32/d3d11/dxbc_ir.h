/*
 * dxbc_ir.h - Direct3D 10 / 11 shader byte code (a DXBC container with a
 * SHDR / SHEX chunk: shader models 4.0 - 5.0) to the shader IR of
 * win32/opengl/src/ir.h. Portable C: built into d3d11.dll and into the host
 * unit tests (tests/d3d).
 */
#ifndef PORTALS_DXBC_IR_H
#define PORTALS_DXBC_IR_H

#include "ir_build.h"

enum { DXBC_PIXEL, DXBC_VERTEX, DXBC_GEOMETRY, DXBC_HULL, DXBC_DOMAIN, DXBC_COMPUTE };
#define DXBC_MAX_CB 14
#define DXBC_MAX_PAIRS 16
#define DXBC_MAX_REGS 32

typedef struct dxbc_sig { char name[32]; u8 index, reg, mask, sysval; } dxbc_sig;    /* sysval: D3D_NAME_* (1 = SV_Position) */

typedef struct dxbc_shader {
    int type, major, minor;
    ir_prog ir;
    /* uniform slots, counted from the slot_base given to dxbc_translate: the constant buffers the shader
     * declares, one vec4 slot per element, then one slot per (texture, sampler) pair whose .x is the unit */
    int nslots;
    struct { int size, base; } cb[DXBC_MAX_CB];                    /* size 0: not declared */
    struct { u8 tex, samp, target, compare; int slot; } pair[DXBC_MAX_PAIRS]; int npairs;   /* target: PGL_TEX_2D / PGL_TEX_CUBE */
    dxbc_sig isgn[DXBC_MAX_REGS], osgn[DXBC_MAX_REGS]; int nisgn, nosgn;
    /* vertex shader: IR register <- attribute source: input register v# (0-15), PGL_ATTR_VERTEXID, PGL_ATTR_INSTANCEID */
    struct { u16 reg; u8 src; } in[DXBC_MAX_REGS + 2]; int nin;
    int pos_reg;
    s16 out[DXBC_MAX_REGS];                                         /* IR register of output register o#, -1 */
    /* pixel shader: IR register <- the vertex shader's output register o# (src < 32), or PGL_FIN_* */
    struct { u16 reg; s16 src; u8 flags; } ps_in[DXBC_MAX_REGS + 2]; int nps_in;
    int color_reg[8], depth_reg;
} dxbc_shader;

/* Translate a shader. err gets the reason on failure: geometry / hull / domain / compute shaders and the
 * instructions listed in dxbc_ir.c are not supported. */
int  dxbc_translate(const void *blob, size_t size, int slot_base, dxbc_shader *out, char *err, int errlen);
void dxbc_free(dxbc_shader *s);
/* the shader type of a blob (DXBC_*), -1 if it is not a DXBC container with code */
int  dxbc_type(const void *blob, size_t size);

#endif
