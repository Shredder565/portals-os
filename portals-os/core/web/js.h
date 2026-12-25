/*
 * js.h - the inside of the JavaScript engine: values, objects, the parser's
 * tree, byte code. jsparse.c reads the source, jscomp.c turns it into byte
 * code, jsvm.c runs it (values, objects, garbage collection), jslib.c and
 * jslib2.c are the standard library, jsre.c regular expressions, jsdom.c the
 * document. See README.md for what of ES2015+ is there.
 */
#ifndef PORTALS_JS_H
#define PORTALS_JS_H
#include "wint.h"

/* ---- values: a double, or a tag in the upper 16 bits (0xFFF9..0xFFFF) and a pointer or a small number ---- */
typedef u64 JV;
#define T_UNDEF 0xFFF9ull
#define T_NULL 0xFFFAull
#define T_BOOL 0xFFFBull
#define T_OBJ 0xFFFCull
#define T_STR 0xFFFDull
#define T_SYM 0xFFFEull
#define T_INT 0xFFFFull                         /* never seen by programs: EMPTY, EXC, saved scopes */
#define TAG(v) ((v) >> 48)
#define PTR(v) ((void *)(uintptr_t)((v) & 0xFFFFFFFFFFFFull))
#define MK(t, p) ((t) << 48 | (u64)(uintptr_t)(p))
#define UNDEF (T_UNDEF << 48)
#define JNULL (T_NULL << 48)
#define JTRUE (T_BOOL << 48 | 1)
#define JFALSE (T_BOOL << 48)
#define EMPTY (T_INT << 48)                     /* an array hole, a let before its declaration */
#define EXC (T_INT << 48 | 1)                   /* returned: an exception is in rt->exc */
static inline int is_num(JV v) { return TAG(v) < 0xFFF9; }
static inline int is_obj(JV v) { return TAG(v) == T_OBJ; }
static inline int is_str(JV v) { return TAG(v) == T_STR; }
static inline int is_sym(JV v) { return TAG(v) == T_SYM; }
static inline int is_undef(JV v) { return v == UNDEF; }
static inline int is_nullish(JV v) { return v == UNDEF || v == JNULL; }
static inline int is_exc(JV v) { return v == EXC; }
static inline JV mk_num(double d) { union { double d; u64 u; } x; if (d != d) return 0x7FF8000000000000ull; x.d = d; return x.u; }      /* only one NaN: others could look like pointers */
static inline double num_of(JV v) { union { double d; u64 u; } x; x.u = v; return x.d; }
static inline JV mk_bool(int b) { return b ? JTRUE : JFALSE; }

typedef struct JSRT RT;
enum { C_FREE, C_STR, C_OBJ, C_SYM, C_ENV, C_KINDS };
typedef struct Cell { u8 kind, mark, a, b; u32 x; } Cell;
typedef struct JStr { Cell h; u32 len, hash; u16 *s; union { struct { struct JStr *l, *r; } rope; u16 in[16]; } u; } JStr;      /* h.a: interned, h.b: 1 a rope, 2 s is allocated */
typedef struct JSym { Cell h; JStr *desc; } JSym;
typedef struct Env { Cell h; struct Env *up; JV *v; JV in[4]; } Env;                      /* h.x: number of slots */
typedef struct Prop { JV key, v; u32 fl, pad; } Prop;                                     /* an accessor: v is a pair object (arr[0] get, arr[1] set) */
enum { PF_W = 1, PF_E = 2, PF_C = 4, PF_ACC = 8, PF_ALL = 7 };
typedef struct JObj {
    Cell h;                                    /* h.a: class, h.b: flags */
    struct JObj *proto;
    Prop *props; int *hash; u32 np, live;      /* hash: next to the properties when there are more than 8; np with deleted ones */
    u32 cap, pad;                              /* places for properties; h.x is free for the class (a promise's state, a buffer's size...) */
    JV *arr; u32 alen, acap;
    void *u, *u2;
    JV v;
} JObj;
enum { O_OBJECT, O_ARRAY, O_FUNC, O_NATIVE, O_BOUND, O_ERROR, O_BOOL, O_NUM, O_STRING, O_SYMBOL, O_DATE, O_REGEX, O_MAP, O_SET, O_WMAP, O_WSET, O_PROMISE, O_GEN, O_ITER, O_ARGS, O_ABUF, O_TYPED, O_DVIEW, O_PROXY,
       O_NODE, O_DATASET, O_STORAGE, O_STYLE, O_CLASSLIST, O_WINDOW, O_EVENT, O_XHR, O_HOST };
enum { OF_NOEXT = 1, OF_CTOR = 2, OF_FROZEN = 4, OF_CLASS = 8, OF_LAZY = 32 };          /* LAZY: a function whose name, length and prototype are not there yet */
#define OBJ(v) ((JObj *)PTR(v))
#define STR(v) ((JStr *)PTR(v))
#define CLS(o) ((o)->h.a)
static inline JV mk_obj(const JObj *o) { return MK(T_OBJ, o); }
static inline JV mk_str(const JStr *s) { return MK(T_STR, s); }
static inline int is_cls(JV v, int c) { return is_obj(v) && CLS(OBJ(v)) == c; }
static inline int is_callable(JV v) { return is_obj(v) && ((CLS(OBJ(v)) >= O_FUNC && CLS(OBJ(v)) <= O_BOUND) || (CLS(OBJ(v)) == O_PROXY && OBJ(v)->h.x)); }
typedef JV (*NativeFn)(RT *rt, JV self, int argc, JV *argv, int magic);

/* ---- the tree of a program ---- */
typedef struct JN JN;
typedef struct Var { struct Var *next; JV name; u8 kind, captured, ready, implicit; int slot; struct Scope *sc; } Var;     /* kind: K_VAR.. */
typedef struct Scope { struct Scope *up; Var *vars, *last; int is_fn, nenv, global, nvars; JN *fn; Var **tab; int ntab; } Scope;      /* fn: the function it is in */
enum { VK_VAR, VK_LET, VK_CONST, VK_FUNC, VK_CLASS, VK_PARAM, VK_CATCH };
struct JN { u8 t, op; u16 fl; int line; JN *a, *b, *c, *d, *next; JV s; double n; Scope *sc, *sc2; int p0, p1; };
enum { E_NUM, E_STR, E_TPL, E_TAGGED, E_REGEX, E_ID, E_THIS, E_SUPER, E_NULL, E_TRUE, E_FALSE, E_ARR, E_OBJ, E_FUNC, E_CLASS, E_UN, E_UPD, E_BIN, E_LOG, E_ASSIGN, E_COND, E_CALL, E_NEW, E_MEM, E_IDX, E_SEQ, E_SPREAD, E_YIELD,
       E_AWAIT, E_NEWT, E_CHAIN, E_HOLE, E_PROP, E_DEF, E_ARGS,
       S_VAR, S_DECL, S_EXPR, S_BLOCK, S_IF, S_FOR, S_FORIN, S_FOROF, S_WHILE, S_DO, S_RETURN, S_BREAK, S_CONTINUE, S_THROW, S_TRY, S_SWITCH, S_CASE, S_LABEL, S_EMPTY, S_FUNC, S_CLASS };
enum { FN_ARROW = 1, FN_ASYNC = 2, FN_GEN = 4, FN_EXPR = 8, FN_METHOD = 16, FN_GET = 32, FN_SET = 64, FN_STRICT = 128, FN_CTOR = 256, FN_DERIVED = 512, FN_ARGS = 1024, FN_SIMPLE = 2048, FN_STATIC = 4096, FN_COMPUTED = 8192, FN_OPT = 16384, FN_CLASS = 32768 };
JN *js_parse(RT *rt, Arena *a, const u16 *s, int n, int base_line, int as_function);         /* NULL: a syntax error in rt->exc */

/* ---- compiled functions (kept until the runtime ends) ---- */
typedef struct Handler { int from, to, at, sp; } Handler;
typedef struct Fn { struct Fn *all; int *code; int n; JV *k; int nk; int nloc, maxsp, nparam, nargs, flags, line; JV name; struct Fn **fns; int nfns; Handler *h; int nh; int *lines; int nlines; int p0, p1; struct Src *src; int env0; int arg_slot, self_slot, fields; } Fn;
typedef struct Src { struct Src *next; u16 *s; int n; char *url; int line0; } Src;
#define OPS(X) X(CONST) X(UNDEF) X(NUL) X(TRU) X(FAL) X(EMPTY) X(POP) X(DUP) X(DUP2) X(SWAP) X(ROT3) X(ROT4) X(GETLOC) X(SETLOC) X(INITLOC) X(GETLOCC) X(SETLOCC) X(GETENV) X(SETENV) X(INITENV) X(GETENVC) X(SETENVC) \
    X(GETGLOBAL) X(SETGLOBAL) X(TYPEOFGLOBAL) X(DEFVAR) X(DEFLEX) X(INITLEX) X(PUSHENV) X(POPENV) X(COPYENV) X(GETPROP) X(SETPROP) X(GETELEM) X(SETELEM) X(GETPROP2) X(GETELEM2) X(DELPROP) X(DELELEM) \
    X(CALL) X(CALLV) X(NEW) X(NEWV) X(SUPERCALL) X(ADD) X(SUB) X(MUL) X(DIV) X(MOD) X(EXP) X(BAND) X(BOR) X(BXOR) X(SHL) X(SHR) X(USHR) X(NEG) X(PLUS) X(NOT) X(BNOT) X(INC) X(DEC) X(TYPEOF) X(TONUM) \
    X(EQ) X(NE) X(SEQ) X(SNE) X(LT) X(LE) X(GT) X(GE) X(IN) X(INSTANCEOF) X(JMP) X(JF) X(JT) X(JFK) X(JTK) X(JNNK) X(JNULLISH) X(JNUNDEF) X(NEWOBJ) X(NEWARR) X(APPEND) X(HOLE) X(SPREAD) X(DEFPROP) X(DEFELEM) X(DEFGET) X(DEFSET) X(DEFMETHOD) X(COPYPROPS) \
    X(OBJREST) X(SETPROTO) X(CLOSURE) X(CLASS) X(FIELDS) X(SETNAME) X(FORIN) X(FORINNEXT) X(ITER) X(ITERNEXT) X(ITERCLOSE) X(ITERREST) X(ITERVAL) X(THROW) X(RET) X(GOSUB) X(RETSUB) X(YIELD) X(AWAIT) X(YIELDSTAR) X(THIS) X(NEWT) \
    X(GETSUPER) X(GETSUPERELEM) X(SETSUPER) X(REGEX) X(TPLOBJ) X(TOSTR) X(SETRES) X(SAVEENV) X(LOADENV) X(THROWCONST) X(REQOBJ) X(ARGREST) X(ITERCALL) X(ITERUNWRAP)
enum {
#define X(n) OP_##n,
OPS(X)
#undef X
OP_COUNT };
Fn *js_compile(RT *rt, JN *prog, Src *src, int is_eval);

/* ---- running ---- */
typedef struct Frame { struct Frame *prev; Fn *fn; JObj *callee; JV self, newt, res; Env *env; JV *r; int pc, sp; int argc; JV *argv; int line; u8 gen, done, running; } Frame;
typedef struct Gen { Frame f; JV *regs; int nregs; JV *args; int state; JV send, ret; int mode, busy; JObj *promise; } Gen;         /* state 0 not started, 1 suspended, 2 running, 3 finished */
#define ATOMS(X) X(length) X(prototype) X(constructor) X(name) X(message) X(stack) X(toString) X(valueOf) X(toJSON) X(next) X(done) X(value) X(then) X(get) X(set) X(enumerable) X(configurable) X(writable) \
    X(index) X(input) X(groups) X(lastIndex) X(source) X(flags) X(callee) X(caller) X(arguments) X(eval) X(undefined) X(object) X(function) X(number) X(string) X(boolean) X(symbol) X(raw) X(cause) X(errors) X(status) X(reason) X(fulfilled) X(rejected) \
    X(__proto__) X(of) X(async) X(target) X(meta) X(join) X(exec) X(size) X(has) X(add) X(join_) X(global) X(proxy) X(revoke) X(apply) X(construct) X(deleteProperty) X(ownKeys) X(getPrototypeOf) X(getOwnPropertyDescriptor) X(defineProperty)
enum { A_empty, A_star_, A_default_, A_return_, A_throw_, A_anon_, A_static_, A_catch_, A_new_,
#define X(n) A_##n,
ATOMS(X)
#undef X
A_COUNT };
enum { Y_iterator, Y_asyncIterator, Y_hasInstance, Y_toPrimitive, Y_toStringTag, Y_species, Y_isConcat, Y_unscopables, Y_match, Y_replace, Y_split, Y_search, Y_matchAll, Y_COUNT };
enum { PR_OBJECT, PR_FUNCTION, PR_ARRAY, PR_STRING, PR_NUMBER, PR_BOOLEAN, PR_SYMBOL, PR_ERROR, PR_TYPEERROR, PR_RANGEERROR, PR_SYNTAXERROR, PR_REFERENCEERROR, PR_EVALERROR, PR_URIERROR, PR_AGGREGATEERROR, PR_DATE, PR_REGEX, PR_MAP, PR_SET, PR_WMAP, PR_WSET, PR_PROMISE,
       PR_ITER, PR_ARRITER, PR_GEN, PR_ASYNCGEN, PR_ABUF, PR_DVIEW, PR_TYPED, PR_TYPED0, PR_TYPED_END = PR_TYPED0 + 9, PR_COUNT };
typedef struct Block { struct Block *next, *hnext; void *raw; int kind, csize, ncell; } Block;
typedef struct Job { struct Job *next; int kind; JV a, b, c, d; } Job;
struct JSRT {
    Page *pg; Mem *m;
    Block *blocks, *btab[256]; Cell *freec[C_KINDS]; size_t gc_at, live, gc_step; int gc_off, ncells, gcs;
    JV exc; int killed; const char *kill_why;
    JStr **intern; int nintern, capintern; JV atom[A_COUNT]; JV sym[Y_COUNT]; JV small[256];           /* small: strings of one character */
    JObj *proto[PR_COUNT]; JObj *global, *lex; JV throw_type;
    Frame *top; JV *stk; int stkcap, stkat;
    Fn *fns; Src *srcs;
    Job *jobs, *jobs_end; int in_jobs;
    JV *mark; int nmark, capmark;
    JV *roots; int nroots, caproots;
    double deadline; int ticks, depth; u64 rnd[2];
    JObj *symreg; char *stack_lo; JV newt; Arena fa; int cbdepth;
    void (*mark_node)(RT *rt, Node *n);
    void *dom;
};
/* objects and strings (jsvm.c) */
JObj *new_obj(RT *rt, int cls, JObj *proto);
JObj *new_plain(RT *rt);
JObj *new_array(RT *rt, int n);
JV arr_push(RT *rt, JObj *a, JV v);
JStr *str_new(RT *rt, const u16 *s, int n);
JV str_c(RT *rt, const char *s);
JV str_u8(RT *rt, const char *s, int n);
JV str_u16(RT *rt, const u16 *s, int n);
JStr *flat(RT *rt, JStr *s);
JV str_cat(RT *rt, JV a, JV b);
JStr *intern(RT *rt, JStr *s);
JV intern_c(RT *rt, const char *s);
JV intern_u16(RT *rt, const u16 *s, int n);
char *to_u8(RT *rt, JV str, int *n);                    /* wa'd UTF-8 of a string value */
int  str_cmp(RT *rt, JStr *a, JStr *b);
int  str_eq(RT *rt, JStr *a, JStr *b);
JV sym_new(RT *rt, const char *desc);
JV throw_err(RT *rt, int proto, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#define TYPE_ERR(...) throw_err(rt, PR_TYPEERROR, __VA_ARGS__)
#define RANGE_ERR(...) throw_err(rt, PR_RANGEERROR, __VA_ARGS__)
JV js_throw(RT *rt, JV v);
JV js_kill(RT *rt, const char *why);                    /* ends all scripts that run now; no catch sees it */
/* properties: keys are interned strings or symbols */
Prop *find_own(RT *rt, JObj *o, JV key);
Prop *add_prop(RT *rt, JObj *o, JV key, JV v, int fl);
void del_own(RT *rt, JObj *o, JV key);
JV get_key(RT *rt, JV base, JV key);
JV get_from(RT *rt, JObj *o, JV key, JV self);
JV get_c(RT *rt, JV base, const char *name);
JV set_key(RT *rt, JV base, JV key, JV v, int strict);
JV get_elem(RT *rt, JV base, JV k);
JV set_elem(RT *rt, JV base, JV k, JV v, int strict);
JV get_idx(RT *rt, JV base, u32 i);
JV set_idx(RT *rt, JObj *o, u32 i, JV v);
int  has_key(RT *rt, JObj *o, JV key);
int  has_own(RT *rt, JObj *o, JV key, JV *v, int *fl);  /* also array elements and other exotic ones; fl may have PF_ACC (v: the pair) */
int  define_own(RT *rt, JObj *o, JV key, JV v, int fl); /* 0: an exception */
int  delete_key(RT *rt, JObj *o, JV key);
JV to_key(RT *rt, JV v);
int  key_index(JV key, u32 *i);                         /* a canonical array index */
JV idx_key(RT *rt, u32 i);
JObj *own_keys(RT *rt, JObj *o, int fl);                /* 1 strings, 2 symbols, 4 only enumerable ones -> an array */
void def(RT *rt, JObj *o, const char *name, JV v, int fl);
void def_fn(RT *rt, JObj *o, const char *name, NativeFn f, int argc, int magic);
void def_sym(RT *rt, JObj *o, int sym, JV v, int fl);
void def_acc(RT *rt, JObj *o, const char *name, NativeFn get, NativeFn set, int magic);
JObj *new_fn(RT *rt, const char *name, NativeFn f, int argc, int magic);
JObj *new_pair(RT *rt, JV get, JV set);
/* conversions */
JV to_prim(RT *rt, JV v, int hint);                     /* hint 0 default, 1 number, 2 string */
JV to_str(RT *rt, JV v);
double to_num(RT *rt, JV v, int *ok);
double to_int(RT *rt, JV v, int *ok);
int  to_bool(RT *rt, JV v);
JObj *to_obj(RT *rt, JV v);                             /* NULL: an exception */
s32  to_i32(double d);
JV num_to_str(RT *rt, double d, int radix);
double str_to_num(RT *rt, JStr *s);
int  strict_eq(RT *rt, JV a, JV b);
int  same_value0(RT *rt, JV a, JV b);
JV loose_eq(RT *rt, JV a, JV b);
JV js_typeof(RT *rt, JV v);
JV js_add(RT *rt, JV a, JV b);
JV instance_of(RT *rt, JV v, JV c);
/* calling */
JV js_call(RT *rt, JV fn, JV self, int argc, JV *argv);
JV js_new(RT *rt, JV fn, int argc, JV *argv, JV newt);
JV js_get_iter(RT *rt, JV v, JV *next);
JV js_iter_next(RT *rt, JV it, JV next, int *done);
void js_iter_close(RT *rt, JV it);
JV gen_resume(RT *rt, JObj *g, JV v, int mode);         /* mode 0 next, 1 throw, 2 return -> {value, done} */
JObj *proto_for(RT *rt, JV newt, int dflt);
JV iter_result(RT *rt, JV v, int done);
int  js_poll(RT *rt);                                   /* 1: out of time (the exception is set) */
void js_gc(RT *rt);
void js_root(RT *rt, JV v);
JV js_run(RT *rt, const u16 *s, int n, const char *url, int line, int is_eval);
JV js_make_function(RT *rt, const u16 *params, int np, const u16 *body, int nb, const char *url, int flags);
RT *js_new_rt(Page *p);
JV err_text(RT *rt, JV e);                              /* "TypeError: ... at url:line" for the log */
/* promises (jslib2.c) */
JObj *promise_new(RT *rt);
void promise_resolve(RT *rt, JObj *p, JV v);
void promise_reject(RT *rt, JObj *p, JV e);
void promise_then(RT *rt, JObj *p, JV ok, JV bad, JObj *next);
void js_await(RT *rt, JObj *gen, JV v);
int  gen_awaits(JObj *g);                               /* it stopped at an await, not at a yield */
void job_add(RT *rt, int kind, JV a, JV b, JV c, JV d);
void js_jobs(RT *rt);
void lib_init(RT *rt);
void lib2_init(RT *rt);
void lib_finalize(RT *rt, JObj *o);
void lib_mark(RT *rt, JObj *o);
void gc_push(RT *rt, JV v);
/* keyed collections (jslib2.c) */
typedef struct Map { JV *kv; int n, cap, live, *hash, hcap; } Map;
/* regular expressions (jsre.c) */
typedef struct Regex Regex;
Regex *re_compile(RT *rt, const u16 *src, int n, const char *flags, const char **err);
int  re_exec(RT *rt, Regex *re, const u16 *s, int n, int at, int *caps);       /* 1 match, 0 none, -1 stopped; caps: pairs, -1 unset */
int  re_ncap(Regex *re);
const char *re_group_name(Regex *re, int i);
void re_free(RT *rt, Regex *re);
int  re_flag(Regex *re, int c);
JV regex_new(RT *rt, JStr *src, JStr *flags);
/* typed arrays */
int  typed_get(JObj *o, u32 i, JV *v);
JV typed_set(RT *rt, JObj *o, u32 i, JV v);
u32 typed_len(JObj *o);
/* exotic objects of the document (jsdom.c); 1: handled */
int  host_get(RT *rt, JObj *o, JV key, JV *v);
int  host_set(RT *rt, JObj *o, JV key, JV v);
int  host_has(RT *rt, JObj *o, JV key);
int  host_del(RT *rt, JObj *o, JV key);
void host_keys(RT *rt, JObj *o, JObj *arr);
/* a cell whose insides (arr) are still used: keeps the pointer where the collector looks */
#define KEEP(p) __asm__ volatile("" : : "rm"(p))
#define ARG(i) (argc > (i) ? argv[i] : UNDEF)
#define CHECK(v) do { if (is_exc(v)) return EXC; } while (0)
#endif
