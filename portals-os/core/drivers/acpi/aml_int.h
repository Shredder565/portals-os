/*
 * aml_int.h - internals of the AML interpreter (aml.c, aml_field.c,
 * aml_ops.c, aml_res.c). Not for other drivers: they use aml.h.
 */
#ifndef PORTALS_AML_INT_H
#define PORTALS_AML_INT_H
#define AML_IMPL
#include "aml.h"

#ifndef va_start
typedef __builtin_va_list va_list;
#define va_start(v, l) __builtin_va_start(v, l)
#define va_end(v)      __builtin_va_end(v)
#define va_arg(v, t)   __builtin_va_arg(v, t)
#endif
int fmt_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);

/* references (AML_REF) */
enum { REF_NODE = 1,                 /* RefOf(Name), a name passed around */
       REF_INDEX,                    /* Index(pkg/buf/str, i) */
       REF_NAME,                     /* a NameString inside a Package: resolved when used */
       REF_OBJ };                    /* RefOf(Local0): the object itself */

typedef struct aml_ctx aml_ctx;
typedef aml_obj *(*aml_native_fn)(aml_ctx *c, aml_obj **args, int nargs);

struct aml_obj {
    int refs;
    u8  type;
    u8  flags;                       /* OBJF_* */
    union {
        u64 ival;                                            /* INT, DDB */
        struct { u32 len; char *ptr; } str;                  /* NUL-terminated */
        struct { u32 len; u8 *ptr; } buf;
        struct { u32 n; aml_obj **e; } pkg;
        struct { const u8 *start, *end; u8 flags; aml_node *scope; aml_native_fn native; } m;   /* METHOD */
        struct { u8 space; u64 base, len; aml_node *node; } rgn;        /* REGION */
        struct {                                             /* FIELD */
            u8 kind;                 /* 0 normal, 1 index, 2 bank */
            u8 flags;                /* FieldFlags: access type (bits 0-3), lock (4), update rule (5-6) */
            u8 attrib, attrib_len;   /* AccessAs attribute (buffer accesses of serial buses) */
            aml_node *region;        /* normal, bank */
            aml_node *index, *data;  /* index field */
            aml_node *bank; u64 bankval;
            u32 bitoff, bitlen;
            aml_obj *conn;           /* Connection() resource (GPIO / serial bus), may be NULL */
        } fld;
        struct { aml_obj *buf; u32 bitoff, bitlen; } bf;     /* BUFFIELD over a BUF object */
        struct { u8 sync; u32 depth; } mtx;                  /* MUTEX */
        struct { u32 count; } ev;                            /* EVENT */
        struct { u8 id; u32 pblk; u8 pblklen; } cpu;         /* PROCESSOR */
        struct { u8 level; u16 order; } pr;                  /* POWERRES */
        struct { u8 kind; u32 index; aml_node *node; aml_obj *target; aml_node *scope; char *path; } ref;
        struct { aml_node *target; } alias;
    };
};
#define OBJF_STATIC 1                /* buffer data inside a table: copy before writing */

struct aml_node {
    char name[4];
    aml_node *parent, *child, *next, *last_child;
    aml_obj *obj;                    /* the object (Device, Method, Integer ...), NULL for plain scopes */
    u8  type;                        /* AML_* (AML_SCOPE for \_SB etc.) */
    u8  temp;                        /* created by a running method: deleted when it returns */
    u8  reg_done;                    /* _REG(space) ran for this device (bit per space 0..7) */
};

/* one method activation (or a table load) */
struct aml_ctx {
    aml_obj *arg[7], *loc[8];
    int nargs;
    aml_node *scope;                 /* current scope for relative names */
    aml_node **temps; int ntemps, captemps;   /* named objects the method created */
    aml_obj *ret;                    /* Return value */
    int flow;                        /* FLOW_* */
    int depth;                       /* nesting of method calls */
    int load;                        /* executing a table's top-level code */
    const u8 *tbl, *tbl_end;         /* the table being loaded / the method's table */
};
#define FLOW_NONE 0
#define FLOW_BREAK 1
#define FLOW_CONTINUE 2
#define FLOW_RETURN 3

/* global interpreter state (one interpreter, serialised by aml_os_lock) */
typedef struct aml_state {
    aml_node *root;
    int int64;                       /* 64-bit integers (DSDT revision >= 2) */
    u64 ones;                        /* all bits of an integer */
    int err;                         /* an error is unwinding the current evaluation */
    char errmsg[160];
    aml_stats_t st;
    void (*notify)(aml_node *n, u32 v, void *ctx);
    void *notify_ctx;
    struct { aml_region_fn fn; void *ctx; } handler[16];
    aml_node *gl;                    /* \_GL */
    const u8 *cur_op;                /* for error messages */
} aml_state;
extern aml_state A;

/* aml.c */
void aml_fail(const char *fmt, ...);
aml_obj *obj_new(int type);
void obj_ref(aml_obj *o);
aml_obj *obj_copy(aml_obj *o);                         /* new object with the same value (deep for buffers/strings) */
aml_node *ns_create(aml_ctx *c, aml_node *parent, const char *seg, int type, aml_obj *obj);
aml_node *ns_lookup_seg(aml_node *parent, const char *seg);
aml_node *ns_resolve(aml_node *scope, const u8 *name, int search);   /* name: parsed NameString (see aml.c) */
void ns_delete(aml_node *n);
aml_obj *node_value(aml_ctx *c, aml_node *n);           /* read a named object's value (fields are read) */
aml_obj *call_method(aml_ctx *caller, aml_node *n, aml_obj **args, int nargs);
aml_node *deref_alias(aml_node *n);
/* conversions (aml_ops.c) */
int  to_int(aml_obj *o, u64 *v);
aml_obj *to_buf(aml_obj *o);                            /* new reference */
aml_obj *to_str(aml_obj *o, int hex_prefix);            /* implicit (0) / ToHexString (1) / ToDecimalString (2) */
aml_obj *conv_like(aml_obj *src, int type);             /* implicit conversion to a target type */
/* fields (aml_field.c) */
aml_obj *field_read(aml_ctx *c, aml_node *fnode);
int  field_write(aml_ctx *c, aml_node *fnode, aml_obj *v);
aml_obj *buffield_read(aml_obj *bf);
int  buffield_write(aml_obj *bf, aml_obj *v);
int  region_access(aml_node *rnode, int write, u64 off, int width, u64 *v);
/* the interpreter (aml.c) */
void exec_list(aml_ctx *c, const u8 *p, const u8 *end);
aml_obj *native_osi(aml_ctx *c, aml_obj **args, int nargs);
int  load_aml(const u8 *aml, u32 len, aml_node *scope);

static inline u16 rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static inline u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static inline u64 rd64(const u8 *p) { return rd32(p) | (u64)rd32(p + 4) << 32; }
#endif
