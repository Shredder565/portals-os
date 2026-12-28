/* msi.h - shared by the files of msi.dll (db.c, engine.c, api.c). README.md says what is here and what is not. */
#pragma once
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdio.h>
#include "msidb.h"

typedef unsigned long MSIHANDLE;
enum { K_DB = 1, K_VIEW, K_REC, K_SESSION, K_SUM };
typedef struct obj { int kind; LONG refs; void (*kill)(struct obj *); } obj;
MSIHANDLE h_new(obj *o);                                    /* takes over the reference */
void *h_get(MSIHANDLE h, int kind);                         /* borrowed; NULL if it is not one */
void o_ref(void *o);
void o_drop(void *o);

/* ---- strings ---- */
WCHAR *wd(const WCHAR *s);
WCHAR *wdn(const WCHAR *s, size_t n);
WCHAR *wfmt(const WCHAR *f, ...);                           /* %s wide, %S narrow, %d, %u, %x; malloc'd */
WCHAR *a2wd(const char *s);
char *w2ad(const WCHAR *s, UINT cp);
void wset(WCHAR **p, WCHAR *v);                             /* frees the old one */
typedef struct { WCHAR *s; size_t n, cap; } sbuf;
void sb_add(sbuf *b, const WCHAR *s, size_t n);
void sb_puts(sbuf *b, const WCHAR *s);

/* ---- a database (db.c) ---- */
typedef struct { obj o; msidb d; uint8_t *file; WCHAR *path; WCHAR **w; uint32_t wn; } wdb;
wdb *wdb_open(const WCHAR *path, UINT *err);
const WCHAR *w_str(wdb *w, uint32_t id);                    /* L"" for 0; lives as long as the database */
const WCHAR *w_cell(wdb *w, db_table *t, const uint32_t *row, const char *col);
int w_int(wdb *w, db_table *t, const uint32_t *row, const char *col, int def);
uint32_t *w_find(wdb *w, db_table *t, const WCHAR *key);    /* by the first column */
uint8_t *w_binary(wdb *w, const char *table, const WCHAR *key, uint64_t *n);
#define ROWS(t, r) for (uint32_t *r = (t) ? (t)->v : NULL, *r##_e = (t) && (t)->v ? (t)->v + (size_t)(t)->nr * (size_t)(t)->nc : r; r && r < r##_e; r += (t)->nc)
WCHAR *sum_str(wdb *w, int id);                             /* summary information; malloc'd, NULL if absent */
int sum_int(wdb *w, int id, int def);

enum { F_NONE, F_INT, F_STR, F_BIN };
typedef struct { int t, i; WCHAR *s; uint8_t *b; uint64_t n, at; } field;
typedef struct { obj o; int n; field f[1]; } rec;            /* f[0..n] */
rec *rec_new(int n);
void rec_str(rec *r, int i, const WCHAR *s);
void rec_int(rec *r, int i, int v);
WCHAR *rec_get(const rec *r, int i);                        /* malloc'd */

/* ---- an installation (engine.c) ---- */
typedef struct prop { struct prop *next; WCHAR *n, *v; } prop;
typedef struct { const WCHAR *key, *parent; WCHAR *path, *src; int state; } dir_t;
typedef struct { const WCHAR *key, *parent; int level, inst, act; } feat_t;           /* INSTALLSTATE_* */
typedef struct { const WCHAR *key, *guid, *dir, *keypath, *cond; int attr, inst, act, on; } comp_t;
typedef struct { const WCHAR *key; comp_t *c; const WCHAR *name, *ver; int attr, seq; uint32_t size; WCHAR *dest; int need; } file_t;
typedef struct txn txn;
typedef struct session {
    obj o;
    wdb *db; prop *p; int ui; WCHAR code[40]; int machine, installed, uninstalling, nested, x64;
    dir_t *dir; int ndir; feat_t *feat; int nfeat; comp_t *comp; int ncomp; file_t *file; int nfile;
    txn *tx; int own_tx; int inscript;                      /* between InstallInitialize and InstallFinalize */
    WCHAR *stream_src; int err, reboot, costed, depth; WCHAR *errtext; WCHAR *onlydata;
    rec *last;
} session;
enum { ST_UNKNOWN = -1, ST_ABSENT = 2, ST_LOCAL = 3, ST_SOURCE = 4, ST_DEFAULT = 5 };
const WCHAR *p_get(session *s, const WCHAR *n);              /* L"" if not set */
void p_set(session *s, const WCHAR *n, const WCHAR *v);
WCHAR *s_format(session *s, const WCHAR *t, const rec *r);
int s_cond(session *s, const WCHAR *c);                      /* 1, 0, -1 = not a condition */
UINT s_action(session *s, const WCHAR *name);
UINT s_sequence(session *s, const char *table);
session *s_new(wdb *db, const WCHAR *cmdline, UINT *err);
UINT s_set_dir(session *s, const WCHAR *key, const WCHAR *path);
UINT s_feature(session *s, const WCHAR *f, int state);
dir_t *s_dir(session *s, const WCHAR *key);
UINT run_package(const WCHAR *path, const WCHAR *cmdline, int ui, txn *tx, int nested);
int s_message(session *s, int type, rec *r);
void mlog(const WCHAR *f, ...);
extern FILE *g_log; extern HWND g_owner;
extern int g_ui;                                             /* INSTALLUILEVEL */
extern int (WINAPI *g_extw)(void *, UINT, const WCHAR *); extern int (WINAPI *g_exta)(void *, UINT, const char *); extern DWORD g_extmask; extern void *g_extctx;
int is_admin(void);

/* ---- what is installed (api.c) ---- */
void squash(const WCHAR *guid, WCHAR out[33]);               /* {01234567-...} -> the registry's 32 characters */
int unsquash(const WCHAR *in, WCHAR out[39]);
int product_key(const WCHAR *code, int machine, WCHAR *out, int n);                     /* ...\UserData\<user>\Products\<code>\InstallProperties */
int product_state(const WCHAR *code, int *machine);          /* 1 installed */
WCHAR *comp_path(const WCHAR *guid, const WCHAR *product);     /* malloc'd key path; NULL */
WCHAR *product_info(const WCHAR *code, const WCHAR *name);    /* malloc'd; NULL */
