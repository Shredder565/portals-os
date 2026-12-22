/*
 * glsl_int.h - internals of the GLSL compiler shared by glsl_pp.c (the
 * preprocessor and lexer), glsl_parse.c (parser, type checker, constant
 * folding) and glsl_gen.c (IR generation with inlining, linking).
 */
#ifndef PGL_GLSL_INT_H
#define PGL_GLSL_INT_H

#include "glsl.h"
#include "glenums.h"
#include <setjmp.h>
#include <stdarg.h>

/* ---- tokens ---- */
enum {
    TK_EOF, TK_IDENT, TK_INT, TK_UINT, TK_FLOAT, TK_BOOL,
    TK_PUNCT,       /* op = the character or one of the TP_* below */
};
enum {
    TP_INC = 256, TP_DEC, TP_ADDEQ, TP_SUBEQ, TP_MULEQ, TP_DIVEQ, TP_MODEQ, TP_SHLEQ, TP_SHREQ,
    TP_ANDEQ, TP_OREQ, TP_XOREQ, TP_ANDAND, TP_OROR, TP_XORXOR, TP_EQ, TP_NE, TP_LE, TP_GE,
    TP_SHL, TP_SHR, TP_HASHHASH,
};
typedef struct tok {
    u8   kind;
    int  op;           /* TK_PUNCT */
    int  line;
    char *s;           /* identifier / number text */
    double fval; s64 ival;
} tok;

/* ---- arena ---- */
typedef struct arena_blk { struct arena_blk *next; size_t used, size; char data[]; } arena_blk;
typedef struct { arena_blk *head; } arena;
void *ar_alloc(arena *a, size_t n);          /* zeroed */
char *ar_strdup(arena *a, const char *s);
void  ar_free(arena *a);

/* ---- types ---- */
enum { B_VOID, B_FLOAT, B_INT, B_UINT, B_BOOL, B_SAMPLER, B_STRUCT };
typedef struct sdef sdef;
typedef struct type {
    u8 base;          /* B_* */
    u8 rows;          /* vector size, matrix rows */
    u8 cols;          /* matrix columns (1 = not a matrix) */
    u8 samp;          /* sampler target PGL_TEX_* | PGL_TEX_SHADOW */
    int arr;          /* array length; 0 = not an array; -1 = unsized */
    sdef *st;
} type;
typedef struct sfield { char *name; type ty; } sfield;
struct sdef { char *name; sfield *f; int nf; };

/* ---- symbols ---- */
enum { ST_LOCAL, ST_GLOBAL, ST_CONST, ST_UNIFORM, ST_IN, ST_OUT, ST_PARAM, ST_BUILTIN_IN, ST_BUILTIN_OUT };
#define Q_FLAT 1
#define Q_NOPERSP 2
#define Q_IN 4          /* parameters */
#define Q_OUT 8
#define Q_CONST 16
typedef struct node node;
typedef struct sym {
    char *name;
    type ty;
    u8   storage, qual;
    int  location;     /* layout(location) or -1 */
    int  state;        /* PGL_STATE_* for built-in uniforms */
    int  bi;           /* built-in variable id (BV_*) */
    int  used;
    float *cval;       /* ST_CONST with a known value (ty components) */
    node *init;        /* global initialiser (uniform initialiser) */
    int  line;
    /* code generation */
    int  reg;          /* register base (vars, params, in/out) */
    int  slot;         /* uniform slot */
    int  samp_slot;    /* sampler parameters: the argument's slot */
    int  gen_id;       /* codegen pass that set reg */
} sym;

/* built-in variables */
enum { BV_NONE, BV_POSITION, BV_POINTSIZE, BV_CLIPVERTEX, BV_CLIPDIST, BV_VERTEXID, BV_INSTANCEID,
       BV_FRAGCOORD, BV_FRONTFACING, BV_POINTCOORD, BV_FRAGCOLOR, BV_FRAGDATA, BV_FRAGDEPTH,
       BV_VARYING /* gl_FrontColor ... matched by name */, BV_ATTR /* gl_Vertex ... */ };

/* ---- AST ---- */
enum {
    N_CONST, N_VAR, N_SWZ, N_FIELD, N_INDEX, N_CALL, N_BUILTIN, N_CTOR, N_UNOP, N_BINOP, N_ASSIGN,
    N_TERN, N_COMMA, N_PREINC, N_PREDEC, N_POSTINC, N_POSTDEC,
    S_BLOCK, S_DECL, S_EXPR, S_IF, S_FOR, S_WHILE, S_DO, S_BREAK, S_CONT, S_RETURN, S_DISCARD, S_SWITCH,
    S_CASE, S_DEFAULT, S_NOP
};
typedef struct func func;
struct node {
    u8   kind;
    int  op;           /* operator token / builtin id */
    int  line;
    type ty;
    node *a, *b, *c, *d;
    node *next;        /* argument / statement lists */
    sym  *sym;
    func *fn;
    float *cval;       /* constant value (component count of ty, aggregates flattened) */
    u8   swz[4], nswz;
    int  field;
    int  lvalue;
};

struct func {
    char *name;
    type ret;
    sym **params; int nparams;
    node *body;
    func *next;        /* overloads */
    int  line, defined, inlining;
};

/* ---- the compiler state of one shader ---- */
typedef struct scope { struct scope *up; sym **syms; int n, cap; sdef **structs; int ns, nscap; } scope;
typedef struct glsl_shader {
    int stage, version, core, es;
    arena ar;
    tok *toks; int ntoks, pos;
    char *log; size_t loglen, logcap;
    int errors;
    jmp_buf fail;
    scope *globals, *cur;
    func **funcs; int nfuncs;
    sym **gsyms; int ngsyms, gsymcap;     /* every global (uniforms, ins, outs) in declaration order */
    node *global_inits;                   /* global variables with initialisers, run before main */
    node **ginit_tail;
    func *cur_fn;
    int loop_depth, switch_depth;
    int in_prelude;
} glsl_shader;

void  gl_error(glsl_shader *s, int line, const char *fmt, ...) __attribute__((noreturn));
void  gl_warn(glsl_shader *s, int line, const char *fmt, ...);
void  gl_log(glsl_shader *s, const char *fmt, ...);
int   pp_run(glsl_shader *s, const char *src);          /* -> s->toks; 0 on error */
int   parse_unit(glsl_shader *s);                         /* 0 on error */

/* type helpers */
static inline type ty_make(int base, int rows, int cols) { type t; memset(&t, 0, sizeof t); t.base = (u8)base; t.rows = (u8)rows; t.cols = (u8)cols; return t; }
int  ty_equal(const type *a, const type *b);
int  ty_regs(const type *t);          /* registers / uniform slots */
int  ty_comps(const type *t);         /* scalar components (no arrays/structs): rows * cols */
int  ty_is_scalar(const type *t);
int  ty_is_vector(const type *t);
int  ty_is_matrix(const type *t);
int  ty_is_numeric(const type *t);
type ty_elem(const type *t);          /* array element / matrix column / vector component */
void ty_name(const type *t, char *buf, int n);
u32  ty_gl(const type *t);            /* GL_FLOAT_VEC3 ... */

/* built-in functions (glsl_parse.c checks them, glsl_gen.c emits them) */
enum {
    BF_NONE, BF_RADIANS, BF_DEGREES, BF_SIN, BF_COS, BF_TAN, BF_ASIN, BF_ACOS, BF_ATAN, BF_SINH, BF_COSH, BF_TANH,
    BF_POW, BF_EXP, BF_LOG, BF_EXP2, BF_LOG2, BF_SQRT, BF_INVSQRT, BF_ABS, BF_SIGN, BF_FLOOR, BF_CEIL,
    BF_FRACT, BF_TRUNC, BF_ROUND, BF_ROUNDEVEN, BF_MOD, BF_MIN, BF_MAX, BF_CLAMP, BF_MIX, BF_STEP, BF_SMOOTHSTEP,
    BF_ISNAN, BF_ISINF, BF_LENGTH, BF_DISTANCE, BF_DOT, BF_CROSS, BF_NORMALIZE, BF_FACEFORWARD, BF_REFLECT,
    BF_REFRACT, BF_MATCOMPMULT, BF_TRANSPOSE, BF_DETERMINANT, BF_INVERSE, BF_OUTERPRODUCT,
    BF_LT, BF_LE, BF_GT, BF_GE, BF_EQ, BF_NE, BF_ANY, BF_ALL, BF_NOT,
    BF_DFDX, BF_DFDY, BF_FWIDTH, BF_FTRANSFORM,
    BF_TEX, BF_TEXPROJ, BF_TEXLOD, BF_TEXPROJLOD, BF_TEXGRAD, BF_TEXFETCH, BF_TEXSIZE, BF_SHADOW, BF_SHADOWPROJ,
    BF_SHADOWLOD, BF_FLOATBITSTOINT, BF_INTBITSTOFLOAT, BF_FMA,
    BF_COUNT
};

#endif
