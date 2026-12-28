/* engine.h - between engine.c, actions.c and ui.c */
#pragma once
#ifndef _WIN64                                                /* the 32-bit msi.dll keeps the same books as the 64-bit one */
#define RegOpenKeyExW(r, k, o, s, h) RegOpenKeyExW(r, k, o, (s) | KEY_WOW64_64KEY, h)
#define RegCreateKeyExW(r, k, x, c, o, s, a, h, d) RegCreateKeyExW(r, k, x, c, o, (s) | KEY_WOW64_64KEY, a, h, d)
#define RegDeleteKeyW(r, k) RegDeleteKeyExW(r, k, KEY_WOW64_64KEY, 0)
#endif
WCHAR *key32(HKEY root, WCHAR *k, int is64);                  /* a key as a 32-bit component means it (HKLM\SOFTWARE\WOW6432Node): k, or a new one for it */
file_t *s_file(session *s, const WCHAR *k);
comp_t *s_comp(session *s, const WCHAR *k);
feat_t *s_feat(session *s, const WCHAR *k);
void s_dests(session *s);
void s_select(session *s);
void s_folders(session *s);
void s_folders_unless_set(session *s);
void s_error(session *s, const WCHAR *t);
UINT s_fail(session *s, WCHAR *t);
int safe_name(const WCHAR *n);
void comp_key(const WCHAR *guid, int machine, WCHAR *out, int n);
/* actions.c */
UINT a_nothing(session *s);
int std_action(session *s, const WCHAR *name, UINT *err);     /* 0: no such action */
UINT custom_action(session *s, const WCHAR *name, int type, const WCHAR *source, const WCHAR *target);
txn *tx_new(void);
UINT tx_run(session *s);                                      /* the script so far */
void tx_commit(session *s);
void tx_rollback(session *s);
void tx_free(txn *t);
void tx_join(txn *t, txn *q);
void lock_dir(const WCHAR *dir, int all_read);
void own_temp_done(void);
/* ui.c */
void ui_open(session *s);
void ui_close(void);
void ui_action(session *s, const WCHAR *name);
void ui_text(const WCHAR *t);
void ui_progress(int done, int total);
int ui_cancelled(session *s);
int ui_error(session *s, const WCHAR *t, UINT type);          /* 0: nobody was asked */
int ui_welcome(session *s);                                    /* the first page: 0 cancelled */
void ui_finish(session *s, UINT err);
