/*
 * advapi32.c - the registry for programs (part of portals.dll):
 *
 *   ntdll   NtCreateKey, NtOpenKey(Ex), NtQueryValueKey, NtSetValueKey,
 *           NtDeleteKey, NtDeleteValueKey, NtEnumerateKey,
 *           NtEnumerateValueKey, NtQueryKey, NtFlushKey, NtNotifyChangeKey
 *           (and Zw*): thin wrappers of the kernel's system calls (src/cm.c,
 *           numbers in src/cm_abi.h), plus RtlOpenCurrentUser and
 *           RtlFormatCurrentUserKeyPath.
 *   advapi32  the Reg* functions in A and W versions, with the predefined
 *           keys HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER, HKEY_CLASSES_ROOT
 *           (the kernel's merged view), HKEY_USERS, HKEY_CURRENT_CONFIG;
 *           and the other advapi32 basics programs import: GetUserName,
 *           process tokens (OpenProcessToken, GetTokenInformation: one user,
 *           an administrator, elevated), SIDs (LookupAccountSid,
 *           ConvertSidToStringSid...), privileges, CryptGenRandom /
 *           RtlGenRandom (SystemFunction036) from a ChaCha20 generator
 *           seeded with RDSEED/RDRAND and time stamp counter jitter,
 *           IsTextUnicode, event log and service manager stubs.
 *
 * The ANSI ("A") functions take and return UTF-8, the ANSI code page of
 * Portals (user.h PORTALS_ACP).
 */
#include "user.h"
#include "../cm_abi.h"

typedef int LONG;
typedef int BOOL;
typedef u32 DWORD;
typedef void *HANDLE;
typedef void *HKEY;
#define TRUE 1
#define FALSE 0

#define ERROR_SUCCESS 0
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_OUTOFMEMORY 14
#define ERROR_HANDLE_EOF 38
#define ERROR_BAD_NETPATH 53
#define ERROR_INVALID_PARAMETER 87
#define ERROR_CALL_NOT_IMPLEMENTED 120
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_INVALID_NAME 123
#define ERROR_MORE_DATA 234
#define ERROR_NO_MORE_ITEMS 259
#define ERROR_NO_TOKEN 1008
#define ERROR_KEY_DELETED 1018
#define ERROR_CHILD_MUST_BE_VOLATILE 1021
#define ERROR_SERVICE_DOES_NOT_EXIST 1060
#define ERROR_FAILED_SERVICE_CONTROLLER_CONNECT 1063
#define ERROR_PRIVILEGE_NOT_HELD 1314
#define ERROR_NONE_MAPPED 1332
#define ERROR_INVALID_SID 1337
#define ERROR_UNSUPPORTED_TYPE 1630

#define REG_NONE 0
#define REG_SZ 1
#define REG_EXPAND_SZ 2
#define REG_BINARY 3
#define REG_DWORD 4
#define REG_MULTI_SZ 7
#define REG_QWORD 11

static void set_err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
static void *k32(const char *n) { return find_export(find_dll("kernel32.dll"), n); }
void *WINAPI LoadLibraryExW(const wchar *name, void *file, u32 flags);
BOOL WINAPI FreeLibrary(void *h);

/* ==== ntdll: the Nt*Key system calls ========================================= */
USER_SYSCALL(cm_open, 0x1A00);
USER_SYSCALL(cm_query_value, 0x1A01);
USER_SYSCALL(cm_set_value, 0x1A02);
USER_SYSCALL(cm_delete_value, 0x1A03);
USER_SYSCALL(cm_delete_key, 0x1A04);
USER_SYSCALL(cm_enum_key, 0x1A05);
USER_SYSCALL(cm_enum_value, 0x1A06);
USER_SYSCALL(cm_query_key, 0x1A07);
USER_SYSCALL(cm_flush, 0x1A08);
USER_SYSCALL(cm_notify, 0x1A09);
USER_SYSCALL(cm_info, 0x1A0A);
_Static_assert(CM_SYS_INFO == 0x1A0A, "registry system call numbers");
#define U(x) ((u64)(x))

typedef struct { u16 Length, MaximumLength; u32 pad; wchar *Buffer; } USTR;
typedef struct { u32 Length, pad; HANDLE RootDirectory; USTR *ObjectName; u32 Attributes, pad2; void *sd, *qos; } OA;
typedef u32 NTSTATUS;

static NTSTATUS WINAPI NtCreateKey(HANDLE *h, DWORD access, const OA *oa, u32 title, const USTR *cls, u32 options, u32 *disp)
{
    (void)title; (void)cls;
    return (NTSTATUS)cm_open(U(h), U(access), U(oa), U(options), U(disp), U(1));
}
static NTSTATUS WINAPI NtOpenKeyEx(HANDLE *h, DWORD access, const OA *oa, u32 options)
{
    return (NTSTATUS)cm_open(U(h), U(access), U(oa), U(options), U(0), U(0));
}
static NTSTATUS WINAPI NtOpenKey(HANDLE *h, DWORD access, const OA *oa) { return NtOpenKeyEx(h, access, oa, 0); }
static NTSTATUS WINAPI NtQueryValueKey(HANDLE h, const USTR *name, u32 cls, void *buf, u32 len, u32 *ret)
{
    USTR empty = { 0, 0, 0, NULL };
    return (NTSTATUS)cm_query_value(U(h), U(name ? name : &empty), U(cls), U(buf), U(len), U(ret));
}
static NTSTATUS WINAPI NtSetValueKey(HANDLE h, const USTR *name, u32 title, u32 type, const void *data, u32 size)
{
    (void)title;
    USTR empty = { 0, 0, 0, NULL };
    return (NTSTATUS)cm_set_value(U(h), U(name ? name : &empty), U(type), U(data), U(size));
}
static NTSTATUS WINAPI NtDeleteValueKey(HANDLE h, const USTR *name)
{
    USTR empty = { 0, 0, 0, NULL };
    return (NTSTATUS)cm_delete_value(U(h), U(name ? name : &empty));
}
static NTSTATUS WINAPI NtDeleteKey(HANDLE h) { return (NTSTATUS)cm_delete_key(U(h)); }
static NTSTATUS WINAPI NtEnumerateKey(HANDLE h, u32 i, u32 cls, void *buf, u32 len, u32 *ret)
{
    return (NTSTATUS)cm_enum_key(U(h), U(i), U(cls), U(buf), U(len), U(ret));
}
static NTSTATUS WINAPI NtEnumerateValueKey(HANDLE h, u32 i, u32 cls, void *buf, u32 len, u32 *ret)
{
    return (NTSTATUS)cm_enum_value(U(h), U(i), U(cls), U(buf), U(len), U(ret));
}
static NTSTATUS WINAPI NtQueryKey(HANDLE h, u32 cls, void *buf, u32 len, u32 *ret)
{
    return (NTSTATUS)cm_query_key(U(h), U(cls), U(buf), U(len), U(ret));
}
static NTSTATUS WINAPI NtFlushKey(HANDLE h) { return (NTSTATUS)cm_flush(U(h)); }
typedef struct { u64 Status, Information; } IOSB;
static NTSTATUS WINAPI NtNotifyChangeKey(HANDLE h, HANDLE ev, void *apc, void *apc_ctx, IOSB *iosb, u32 filter,
                                         BOOL subtree, void *buf, u32 buflen, BOOL async)
{
    (void)apc; (void)apc_ctx; (void)buf; (void)buflen;
    NTSTATUS st = (NTSTATUS)cm_notify(U(h), U(ev), U(filter), U(subtree != 0), U(async != 0));
    if (iosb) { iosb->Status = st; iosb->Information = 0; }
    return st;
}
static NTSTATUS WINAPI NtNotifyChangeMultipleKeys(HANDLE h, u32 n, OA *sub, HANDLE ev, void *apc, void *ctx, IOSB *iosb,
                                                  u32 filter, BOOL subtree, void *buf, u32 len, BOOL async)
{
    (void)n; (void)sub;
    return NtNotifyChangeKey(h, ev, apc, ctx, iosb, filter, subtree, buf, len, async);
}
static NTSTATUS WINAPI NtRenameKey(HANDLE h, const USTR *n) { (void)h; (void)n; return CMST_NOT_IMPLEMENTED; }
static NTSTATUS WINAPI NtSaveKey(HANDLE h, HANDLE f) { (void)h; (void)f; return 0xC0000061; }      /* STATUS_PRIVILEGE_NOT_HELD */
static NTSTATUS WINAPI NtLoadKey(const OA *a, const OA *b) { (void)a; (void)b; return 0xC0000061; }
static NTSTATUS WINAPI NtUnloadKey(const OA *a) { (void)a; return 0xC0000061; }

static const wchar *user_key_path(void)
{
    static wchar path[96];
    if (!path[0]) {
        const char *s = "\\Registry\\User\\" CM_USER_SID;
        size_t n = utf8_to_utf16(s, strlen(s), path, 95);
        path[n] = 0;
    }
    return path;
}
static void ustr_set(USTR *u, const wchar *s)
{
    size_t n = s ? wcslen(s) : 0;
    u->Length = (u16)(n * 2); u->MaximumLength = (u16)(n * 2 + 2); u->pad = 0; u->Buffer = (wchar *)s;
}
static NTSTATUS open_abs(const wchar *path, HANDLE *out)
{
    USTR u; ustr_set(&u, path);
    OA oa = { sizeof(OA), 0, NULL, &u, 0x40, 0, NULL, NULL };
    return NtOpenKeyEx(out, 0x2000000, &oa, 0);
}
static NTSTATUS WINAPI RtlOpenCurrentUser(DWORD access, HANDLE *out) { (void)access; return open_abs(user_key_path(), out); }
static NTSTATUS WINAPI RtlFormatCurrentUserKeyPath(USTR *out)
{
    const wchar *p = user_key_path();
    size_t n = wcslen(p);
    wchar *b = proc_alloc(n * 2 + 2);
    if (!b) return CMST_NO_MEMORY;
    memcpy(b, p, n * 2 + 2);
    ustr_set(out, b);
    return 0;
}

#define Z(n) { "Nt" #n, (void *)Nt##n }, { "Zw" #n, (void *)Nt##n }
static const export_t ntreg_exports[] = {
    Z(CreateKey), Z(OpenKey), Z(OpenKeyEx), Z(QueryValueKey), Z(SetValueKey), Z(DeleteKey), Z(DeleteValueKey),
    Z(EnumerateKey), Z(EnumerateValueKey), Z(QueryKey), Z(FlushKey), Z(NotifyChangeKey), Z(NotifyChangeMultipleKeys),
    Z(RenameKey), Z(SaveKey), Z(LoadKey), Z(UnloadKey),
    { "RtlOpenCurrentUser", (void *)RtlOpenCurrentUser }, { "RtlFormatCurrentUserKeyPath", (void *)RtlFormatCurrentUserKeyPath },
    { NULL, NULL }
};
USER_DLL(ntreg, "ntdll.dll", ntreg_exports);

/* ==== advapi32: the Reg* functions ================================================= */
static LONG st2err(NTSTATUS st)
{
    switch (st) {
    case 0: case 0x103: return ERROR_SUCCESS;
    case CMST_NAME_NOT_FOUND: return ERROR_FILE_NOT_FOUND;
    case CMST_BUFFER_OVERFLOW: case CMST_BUFFER_TOO_SMALL: return ERROR_MORE_DATA;
    case CMST_NO_MORE_ENTRIES: return ERROR_NO_MORE_ITEMS;
    case CMST_INVALID_HANDLE: case CMST_OBJECT_TYPE_MISMATCH: return ERROR_INVALID_HANDLE;
    case CMST_ACCESS_DENIED: case CMST_CANNOT_DELETE: return ERROR_ACCESS_DENIED;
    case CMST_KEY_DELETED: return ERROR_KEY_DELETED;
    case CMST_CHILD_MUST_BE_VOLATILE: return ERROR_CHILD_MUST_BE_VOLATILE;
    case CMST_NAME_INVALID: return ERROR_INVALID_NAME;
    case CMST_NO_MEMORY: return ERROR_OUTOFMEMORY;
    case CMST_ACCESS_VIOLATION: return 998;
    case CMST_INVALID_PARAMETER: return ERROR_INVALID_PARAMETER;
    }
    return ERROR_INVALID_PARAMETER;
}

/* predefined keys: HKEY_CLASSES_ROOT .. HKEY_CURRENT_CONFIG = 0x80000000.. (sign-extended) */
static HANDLE predef[6], override_[6];
static ulock_t predef_lock;
static int predef_index(HKEY h)
{
    u64 v = (u64)h;
    if ((v >> 32) != 0xFFFFFFFFull && (v >> 32) != 0) return -1;
    v &= 0xFFFFFFFF;
    return (v >= 0x80000000u && v <= 0x80000005u) ? (int)(v - 0x80000000u) : -1;
}
/* the kernel handle behind h (opening a predefined key the first time) */
static LONG real_key(HKEY h, HANDLE *out)
{
    int i = predef_index(h);
    if (i < 0) { *out = h; return h ? ERROR_SUCCESS : ERROR_INVALID_HANDLE; }
    if (override_[i]) { *out = override_[i]; return ERROR_SUCCESS; }
    if (predef[i]) { *out = predef[i]; return ERROR_SUCCESS; }
    if (i == 4) return ERROR_FILE_NOT_FOUND;                       /* HKEY_PERFORMANCE_DATA */
    static const char *const paths[6] = { "\\Registry\\ClassesRoot", NULL, "\\Registry\\Machine", "\\Registry\\User", NULL,
                                          "\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\Hardware Profiles\\Current" };
    wchar w[128];
    const wchar *p = w;
    if (i == 1) p = user_key_path();
    else { size_t n = utf8_to_utf16(paths[i], strlen(paths[i]), w, 127); w[n] = 0; }
    HANDLE k;
    NTSTATUS st = open_abs(p, &k);
    if (st) return st2err(st);
    ulock(&predef_lock);
    if (predef[i]) { sys_close((u64)k); k = predef[i]; } else predef[i] = k;
    uunlock(&predef_lock);
    *out = k;
    return ERROR_SUCCESS;
}

static wchar *a2w_dup(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s);
    wchar *w = proc_alloc(n * 2 + 2);
    if (w) { size_t k = utf8_to_utf16(s, n, w, n); w[k] = 0; }
    return w;
}
static void wfree(void *p) { if (p) proc_free(p); }

static LONG open_sub(HKEY h, const wchar *sub, u32 options, DWORD sam, HANDLE *out, int create, u32 *disp)
{
    HANDLE root;
    LONG e = real_key(h, &root);
    if (e) return e;
    while (sub && *sub == '\\') sub++;
    USTR u; ustr_set(&u, sub && *sub ? sub : NULL);
    OA oa = { sizeof(OA), 0, root, &u, 0x40, 0, NULL, NULL };
    NTSTATUS st = create ? NtCreateKey(out, sam, &oa, 0, NULL, options & 1, disp) : NtOpenKeyEx(out, sam, &oa, 0);
    return st2err(st);
}

static LONG WINAPI RegOpenKeyExW(HKEY h, const wchar *sub, DWORD opts, DWORD sam, HKEY *out)
{
    (void)opts;
    if (!out) return ERROR_INVALID_PARAMETER;
    *out = NULL;
    return open_sub(h, sub, 0, sam, (HANDLE *)out, 0, NULL);
}
static LONG WINAPI RegOpenKeyExA(HKEY h, const char *sub, DWORD opts, DWORD sam, HKEY *out)
{
    wchar *w = a2w_dup(sub);
    LONG r = RegOpenKeyExW(h, w, opts, sam, out);
    wfree(w);
    return r;
}
static LONG WINAPI RegOpenKeyW(HKEY h, const wchar *sub, HKEY *out)
{
    if (!out) return ERROR_INVALID_PARAMETER;
    if (!sub || !*sub) { *out = h; return ERROR_SUCCESS; }
    return RegOpenKeyExW(h, sub, 0, 0x2000000, out);
}
static LONG WINAPI RegOpenKeyA(HKEY h, const char *sub, HKEY *out)
{
    if (!out) return ERROR_INVALID_PARAMETER;
    if (!sub || !*sub) { *out = h; return ERROR_SUCCESS; }
    return RegOpenKeyExA(h, sub, 0, 0x2000000, out);
}
static LONG WINAPI RegCreateKeyExW(HKEY h, const wchar *sub, DWORD res, wchar *cls, DWORD opts, DWORD sam, void *sa,
                                   HKEY *out, DWORD *disp)
{
    (void)res; (void)cls; (void)sa;
    if (!out) return ERROR_INVALID_PARAMETER;
    *out = NULL;
    u32 d = 2;
    LONG e = open_sub(h, sub, opts, sam, (HANDLE *)out, 1, &d);
    if (!e && disp) *disp = d;
    return e;
}
static LONG WINAPI RegCreateKeyExA(HKEY h, const char *sub, DWORD res, char *cls, DWORD opts, DWORD sam, void *sa,
                                   HKEY *out, DWORD *disp)
{
    (void)cls;
    wchar *w = a2w_dup(sub);
    LONG r = RegCreateKeyExW(h, w, res, NULL, opts, sam, sa, out, disp);
    wfree(w);
    return r;
}
static LONG WINAPI RegCreateKeyW(HKEY h, const wchar *sub, HKEY *out) { return RegCreateKeyExW(h, sub, 0, NULL, 0, 0x2000000, NULL, out, NULL); }
static LONG WINAPI RegCreateKeyA(HKEY h, const char *sub, HKEY *out) { return RegCreateKeyExA(h, sub, 0, NULL, 0, 0x2000000, NULL, out, NULL); }

static LONG WINAPI RegCloseKey(HKEY h)
{
    if (predef_index(h) >= 0) return ERROR_SUCCESS;
    if (!h) return ERROR_INVALID_HANDLE;
    return sys_close((u64)h) == ~0ull ? ERROR_INVALID_HANDLE : ERROR_SUCCESS;
}

/* a value's type and data (W), into *buf (proc_alloc'd) */
static LONG query_raw(HANDLE k, const wchar *name, u32 *type, u8 **data, u32 *size)
{
    USTR u; ustr_set(&u, name);
    u32 len = 512, ret = 0;
    for (int tries = 0; tries < 4; tries++) {
        u8 *b = proc_alloc(len);
        if (!b) return ERROR_OUTOFMEMORY;
        NTSTATUS st = NtQueryValueKey(k, &u, 2, b, len, &ret);       /* KeyValuePartialInformation */
        if (!st) {
            *type = ((u32 *)b)[1];
            *size = ((u32 *)b)[2];
            memmove(b, b + 12, *size);
            *data = b;
            return ERROR_SUCCESS;
        }
        proc_free(b);
        if (st != CMST_BUFFER_OVERFLOW && st != CMST_BUFFER_TOO_SMALL) return st2err(st);
        len = ret + 16;
    }
    return ERROR_MORE_DATA;
}

static LONG WINAPI RegQueryValueExW(HKEY h, const wchar *name, DWORD *res, DWORD *type, u8 *data, DWORD *cb)
{
    (void)res;
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    if (data && !cb) return ERROR_INVALID_PARAMETER;
    u32 t, size;
    u8 *d;
    if ((e = query_raw(k, name, &t, &d, &size))) return e;
    if (type) *type = t;
    if (data && *cb < size) e = ERROR_MORE_DATA;
    else if (data) memcpy(data, d, size);
    if (cb) *cb = size;
    proc_free(d);
    return e;
}

static int is_str(u32 t) { return t == REG_SZ || t == REG_EXPAND_SZ || t == REG_MULTI_SZ; }
/* UTF-16 string data -> UTF-8 (sizes in bytes; NULs carried over) */
static u8 *w2a_data(const u8 *d, u32 size, u32 *out)
{
    u32 n = size / 2;
    u8 *a = proc_alloc(3ull * n + 2);
    if (!a) return NULL;
    *out = (u32)utf16_to_utf8((const wchar *)d, n, (char *)a, 3ull * n + 1);
    return a;
}
static LONG WINAPI RegQueryValueExA(HKEY h, const char *name, DWORD *res, DWORD *type, u8 *data, DWORD *cb)
{
    (void)res;
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    if (data && !cb) return ERROR_INVALID_PARAMETER;
    wchar *wn = a2w_dup(name);
    u32 t, size;
    u8 *d;
    e = query_raw(k, wn, &t, &d, &size);
    wfree(wn);
    if (e) return e;
    if (is_str(t)) {
        u32 n;
        u8 *a = w2a_data(d, size, &n);
        proc_free(d);
        if (!a) return ERROR_OUTOFMEMORY;
        d = a; size = n;
    }
    if (type) *type = t;
    if (data && *cb < size) e = ERROR_MORE_DATA;
    else if (data) memcpy(data, d, size);
    if (cb) *cb = size;
    proc_free(d);
    return e;
}

static LONG WINAPI RegSetValueExW(HKEY h, const wchar *name, DWORD res, DWORD type, const u8 *data, DWORD cb)
{
    (void)res;
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    if (cb && !data) return 998;                               /* ERROR_NOACCESS */
    USTR u; ustr_set(&u, name);
    return st2err(NtSetValueKey(k, &u, 0, type, data, cb));
}
static LONG WINAPI RegSetValueExA(HKEY h, const char *name, DWORD res, DWORD type, const u8 *data, DWORD cb)
{
    wchar *wn = a2w_dup(name);
    LONG e;
    if (is_str(type) && data) {
        wchar *w = proc_alloc(2ull * cb + 4);
        if (!w) { wfree(wn); return ERROR_OUTOFMEMORY; }
        u32 n = (u32)utf8_to_utf16((const char *)data, cb, w, cb + 1);
        e = RegSetValueExW(h, wn, res, type, (const u8 *)w, n * 2);
        proc_free(w);
    } else e = RegSetValueExW(h, wn, res, type, data, cb);
    wfree(wn);
    return e;
}

static LONG WINAPI RegDeleteValueW(HKEY h, const wchar *name)
{
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    USTR u; ustr_set(&u, name);
    return st2err(NtDeleteValueKey(k, &u));
}
static LONG WINAPI RegDeleteValueA(HKEY h, const char *name) { wchar *w = a2w_dup(name); LONG e = RegDeleteValueW(h, w); wfree(w); return e; }

static LONG WINAPI RegDeleteKeyExW(HKEY h, const wchar *sub, DWORD sam, DWORD res)
{
    (void)sam; (void)res;
    if (!sub) return ERROR_INVALID_PARAMETER;
    HANDLE k;
    LONG e = open_sub(h, sub, 0, 0x10000, &k, 0, NULL);
    if (e) return e;
    e = st2err(NtDeleteKey(k));
    sys_close((u64)k);
    return e;
}
static LONG WINAPI RegDeleteKeyW(HKEY h, const wchar *sub) { return RegDeleteKeyExW(h, sub, 0, 0); }
static LONG WINAPI RegDeleteKeyExA(HKEY h, const char *sub, DWORD sam, DWORD res)
{
    if (!sub) return ERROR_INVALID_PARAMETER;
    wchar *w = a2w_dup(sub); LONG e = RegDeleteKeyExW(h, w, sam, res); wfree(w); return e;
}
static LONG WINAPI RegDeleteKeyA(HKEY h, const char *sub) { return RegDeleteKeyExA(h, sub, 0, 0); }

/* subkey i's name (W, proc_alloc'd) */
static LONG enum_name(HANDLE k, u32 i, wchar **name, u32 *nlen, u64 *ft)
{
    u32 len = 600, ret = 0;
    for (int tries = 0; tries < 3; tries++) {
        u8 *b = proc_alloc(len);
        if (!b) return ERROR_OUTOFMEMORY;
        NTSTATUS st = NtEnumerateKey(k, i, 0, b, len, &ret);         /* KeyBasicInformation */
        if (!st) {
            u32 nb = ((u32 *)b)[3];
            if (ft) memcpy(ft, b, 8);
            wchar *n = proc_alloc(nb + 2);
            if (!n) { proc_free(b); return ERROR_OUTOFMEMORY; }
            memcpy(n, b + 16, nb); n[nb / 2] = 0;
            proc_free(b);
            *name = n; *nlen = nb / 2;
            return ERROR_SUCCESS;
        }
        proc_free(b);
        if (st != CMST_BUFFER_OVERFLOW && st != CMST_BUFFER_TOO_SMALL) return st2err(st);
        len = ret + 16;
    }
    return ERROR_MORE_DATA;
}

static LONG WINAPI RegEnumKeyExW(HKEY h, DWORD i, wchar *name, DWORD *cch, DWORD *res, wchar *cls, DWORD *ccls, u64 *ft)
{
    (void)res;
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    if (!name || !cch) return ERROR_INVALID_PARAMETER;
    wchar *n; u32 nl;
    if ((e = enum_name(k, i, &n, &nl, ft))) return e;
    if (*cch <= nl) e = ERROR_MORE_DATA;
    else { memcpy(name, n, 2ull * nl + 2); *cch = nl; }
    if (cls && ccls && *ccls) { cls[0] = 0; *ccls = 0; }
    proc_free(n);
    return e;
}
static LONG WINAPI RegEnumKeyExA(HKEY h, DWORD i, char *name, DWORD *cch, DWORD *res, char *cls, DWORD *ccls, u64 *ft)
{
    (void)res;
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    if (!name || !cch) return ERROR_INVALID_PARAMETER;
    wchar *n; u32 nl;
    if ((e = enum_name(k, i, &n, &nl, ft))) return e;
    char a[800];
    u32 al = (u32)utf16_to_utf8(n, nl, a, sizeof a - 1);
    a[al] = 0;
    proc_free(n);
    if (*cch <= al) return ERROR_MORE_DATA;
    memcpy(name, a, al + 1);
    *cch = al;
    if (cls && ccls && *ccls) { cls[0] = 0; *ccls = 0; }
    return ERROR_SUCCESS;
}
static LONG WINAPI RegEnumKeyW(HKEY h, DWORD i, wchar *name, DWORD cch) { return RegEnumKeyExW(h, i, name, &cch, NULL, NULL, NULL, NULL); }
static LONG WINAPI RegEnumKeyA(HKEY h, DWORD i, char *name, DWORD cch) { return RegEnumKeyExA(h, i, name, &cch, NULL, NULL, NULL, NULL); }

/* value i: name, type and data (KeyValueFullInformation, proc_alloc'd) */
static LONG enum_value_raw(HANDLE k, u32 i, u8 **out)
{
    u32 len = 1024, ret = 0;
    for (int tries = 0; tries < 3; tries++) {
        u8 *b = proc_alloc(len);
        if (!b) return ERROR_OUTOFMEMORY;
        NTSTATUS st = NtEnumerateValueKey(k, i, 1, b, len, &ret);
        if (!st) { *out = b; return ERROR_SUCCESS; }
        proc_free(b);
        if (st != CMST_BUFFER_OVERFLOW && st != CMST_BUFFER_TOO_SMALL) return st2err(st);
        len = ret + 16;
    }
    return ERROR_MORE_DATA;
}
static LONG WINAPI RegEnumValueW(HKEY h, DWORD i, wchar *name, DWORD *cch, DWORD *res, DWORD *type, u8 *data, DWORD *cb)
{
    (void)res;
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    if (!name || !cch || (data && !cb)) return ERROR_INVALID_PARAMETER;
    u8 *b;
    if ((e = enum_value_raw(k, i, &b))) return e;
    u32 *w = (u32 *)b, t = w[1], doff = w[2], size = w[3], nl = w[4] / 2;
    if (*cch <= nl) e = ERROR_MORE_DATA;
    else { memcpy(name, b + 20, 2ull * nl); name[nl] = 0; *cch = nl; }
    if (!e && data && *cb < size) e = ERROR_MORE_DATA;
    else if (!e && data) memcpy(data, b + doff, size);
    if (type) *type = t;
    if (cb) *cb = size;
    proc_free(b);
    return e;
}
static LONG WINAPI RegEnumValueA(HKEY h, DWORD i, char *name, DWORD *cch, DWORD *res, DWORD *type, u8 *data, DWORD *cb)
{
    (void)res;
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    if (!name || !cch || (data && !cb)) return ERROR_INVALID_PARAMETER;
    u8 *b;
    if ((e = enum_value_raw(k, i, &b))) return e;
    u32 *w = (u32 *)b, t = w[1], doff = w[2], size = w[3], nl = w[4] / 2;
    char *a = proc_alloc(3ull * nl + 1);
    u32 al = a ? (u32)utf16_to_utf8((const wchar *)(b + 20), nl, a, 3ull * nl) : 0;
    if (!a) { proc_free(b); return ERROR_OUTOFMEMORY; }
    a[al] = 0;
    if (*cch <= al) e = ERROR_MORE_DATA;
    else { memcpy(name, a, al + 1); *cch = al; }
    proc_free(a);
    u8 *d = b + doff;
    u8 *conv = NULL;
    if (is_str(t)) { conv = w2a_data(d, size, &size); d = conv; }
    if (!e && data && *cb < size) e = ERROR_MORE_DATA;
    else if (!e && data && d) memcpy(data, d, size);
    if (type) *type = t;
    if (cb) *cb = size;
    wfree(conv);
    proc_free(b);
    return e;
}

static LONG WINAPI RegQueryInfoKeyW(HKEY h, wchar *cls, DWORD *ccls, DWORD *res, DWORD *subkeys, DWORD *maxsub, DWORD *maxcls,
                                    DWORD *values, DWORD *maxvname, DWORD *maxvlen, DWORD *sd, u64 *ft)
{
    (void)res;
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    u32 b[11], ret;
    NTSTATUS st = NtQueryKey(k, 2, b, sizeof b, &ret);                /* KeyFullInformation */
    if (st) return st2err(st);
    if (cls && ccls && *ccls) cls[0] = 0;
    if (ccls) *ccls = 0;
    if (subkeys) *subkeys = b[5];
    if (maxsub) *maxsub = b[6] / 2;
    if (maxcls) *maxcls = 0;
    if (values) *values = b[8];
    if (maxvname) *maxvname = b[9] / 2;
    if (maxvlen) *maxvlen = b[10];
    if (sd) *sd = 20;
    if (ft) memcpy(ft, b, 8);
    return ERROR_SUCCESS;
}
static LONG WINAPI RegQueryInfoKeyA(HKEY h, char *cls, DWORD *ccls, DWORD *res, DWORD *subkeys, DWORD *maxsub, DWORD *maxcls,
                                    DWORD *values, DWORD *maxvname, DWORD *maxvlen, DWORD *sd, u64 *ft)
{
    if (cls && ccls && *ccls) cls[0] = 0;
    return RegQueryInfoKeyW(h, NULL, ccls, res, subkeys, maxsub, maxcls, values, maxvname, maxvlen, sd, ft);
}

/* RegGetValue: type filtering (RRF_RT_*), REG_EXPAND_SZ expansion, NUL-terminated strings */
#define RRF_NOEXPAND 0x10000000
#define RRF_ZEROONFAILURE 0x20000000
static LONG get_value(HKEY h, const wchar *sub, const wchar *value, DWORD flags, DWORD *type, void *data, DWORD *cb, int ansi)
{
    if ((flags & 0xFFFF) == 0 || (data && !cb)) return ERROR_INVALID_PARAMETER;
    if ((flags & 4) && !(flags & RRF_NOEXPAND)) return ERROR_INVALID_PARAMETER;   /* RRF_RT_REG_EXPAND_SZ needs RRF_NOEXPAND */
    HANDLE k, opened = NULL;
    LONG e = real_key(h, &k);
    if (e) return e;
    if (sub && *sub) { if ((e = open_sub(h, sub, 0, 0x20019, &opened, 0, NULL))) return e; k = opened; }
    u32 t, size;
    u8 *d = NULL;
    e = query_raw(k, value, &t, &d, &size);
    if (opened) sys_close((u64)opened);
    if (e) goto fail;
    if (t == REG_EXPAND_SZ && !(flags & RRF_NOEXPAND)) {
        typedef DWORD (WINAPI *exp_fn)(const wchar *, wchar *, DWORD);
        static exp_fn ex;
        if (!ex) ex = (exp_fn)k32("ExpandEnvironmentStringsW");
        wchar *src = proc_alloc(size + 2);
        if (!src) { e = ERROR_OUTOFMEMORY; goto fail; }
        memcpy(src, d, size); src[size / 2] = 0;
        DWORD n = ex ? ex(src, NULL, 0) : 0;
        wchar *dst = n ? proc_alloc(2ull * n + 2) : NULL;
        if (dst) { ex(src, dst, n + 1); proc_free(d); d = (u8 *)dst; size = (u32)(wcslen(dst) * 2 + 2); t = REG_SZ; }
        proc_free(src);
        if (t != REG_SZ) { e = ERROR_OUTOFMEMORY; goto fail; }
        if (!(flags & 2)) { e = ERROR_UNSUPPORTED_TYPE; goto fail; }
    } else {
        u32 bit = t == REG_NONE ? 1 : t == REG_SZ ? 2 : t == REG_EXPAND_SZ ? 4 : t == REG_BINARY ? 8 : t == REG_DWORD ? 0x10 :
                  t == REG_MULTI_SZ ? 0x20 : t == REG_QWORD ? 0x40 : 0;
        int ok = (flags & bit) != 0;
        if (t == REG_BINARY && !ok) ok = ((flags & 0x18) == 0x18 && size == 4) || ((flags & 0x48) == 0x48 && size == 8);
        if (t == REG_BINARY && (flags & 0xFFFF) != 0xFFFF && ((flags & 0x58) == 0x18 || (flags & 0x58) == 0x48))
            ok = ((flags & 0x10) && size == 4) || ((flags & 0x40) && size == 8);
        if (!ok) { e = ERROR_UNSUPPORTED_TYPE; goto fail; }
    }
    if (is_str(t)) {                                           /* make sure strings end with NUL(s) */
        u32 n = size / 2, need = t == REG_MULTI_SZ ? 2 : 1;
        wchar *w = (wchar *)d;
        u32 z = 0;
        while (z < need && z < n && !w[n - 1 - z]) z++;
        if (z < need) {
            u8 *nd = proc_alloc(size + 2ull * need + 2);
            if (!nd) { e = ERROR_OUTOFMEMORY; goto fail; }
            memcpy(nd, d, size);
            for (u32 i = 0; i < need - z; i++) ((wchar *)nd)[n + i] = 0;
            proc_free(d); d = nd; size = (n + need - z) * 2;
        }
        if (ansi) {
            u32 an;
            u8 *a = w2a_data(d, size, &an);
            if (!a) { e = ERROR_OUTOFMEMORY; goto fail; }
            proc_free(d); d = a; size = an;
        }
    }
    if (type) *type = t;
    if (data && *cb < size) { *cb = size; e = ERROR_MORE_DATA; goto fail_keep_size; }
    if (data) memcpy(data, d, size);
    if (cb) *cb = size;
    proc_free(d);
    return ERROR_SUCCESS;
fail:
    if (cb && e != ERROR_MORE_DATA) { if ((flags & RRF_ZEROONFAILURE) && data) memset(data, 0, *cb); if (e != ERROR_UNSUPPORTED_TYPE) *cb = 0; }
    wfree(d);
    return e;
fail_keep_size:
    if ((flags & RRF_ZEROONFAILURE) && data) memset(data, 0, 0);
    wfree(d);
    return e;
}
static LONG WINAPI RegGetValueW(HKEY h, const wchar *sub, const wchar *value, DWORD flags, DWORD *type, void *data, DWORD *cb)
{
    return get_value(h, sub, value, flags, type, data, cb, 0);
}
static LONG WINAPI RegGetValueA(HKEY h, const char *sub, const char *value, DWORD flags, DWORD *type, void *data, DWORD *cb)
{
    wchar *s = a2w_dup(sub), *v = a2w_dup(value);
    LONG e = get_value(h, s, v, flags, type, data, cb, 1);
    wfree(s); wfree(v);
    return e;
}

static LONG WINAPI RegSetKeyValueW(HKEY h, const wchar *sub, const wchar *value, DWORD type, const void *data, DWORD cb)
{
    if (!sub || !*sub) return RegSetValueExW(h, value, 0, type, data, cb);
    HKEY k;
    LONG e = RegCreateKeyExW(h, sub, 0, NULL, 0, 0x20006, NULL, &k, NULL);
    if (e) return e;
    e = RegSetValueExW(k, value, 0, type, data, cb);
    RegCloseKey(k);
    return e;
}
static LONG WINAPI RegSetKeyValueA(HKEY h, const char *sub, const char *value, DWORD type, const void *data, DWORD cb)
{
    HKEY k = h;
    LONG e = ERROR_SUCCESS;
    if (sub && *sub && (e = RegCreateKeyExA(h, sub, 0, NULL, 0, 0x20006, NULL, &k, NULL))) return e;
    e = RegSetValueExA(k, value, 0, type, data, cb);
    if (k != h) RegCloseKey(k);
    return e;
}
static LONG WINAPI RegDeleteKeyValueW(HKEY h, const wchar *sub, const wchar *value)
{
    if (!sub || !*sub) return RegDeleteValueW(h, value);
    HKEY k;
    LONG e = RegOpenKeyExW(h, sub, 0, 0x20006, &k);
    if (e) return e;
    e = RegDeleteValueW(k, value);
    RegCloseKey(k);
    return e;
}
static LONG WINAPI RegDeleteKeyValueA(HKEY h, const char *sub, const char *value)
{
    wchar *s = a2w_dup(sub), *v = a2w_dup(value);
    LONG e = RegDeleteKeyValueW(h, s, v);
    wfree(s); wfree(v);
    return e;
}

/* RegDeleteTree: every subkey and value below (sub), then sub itself */
static LONG delete_tree(HANDLE k)
{
    for (;;) {
        wchar *n; u32 nl;
        LONG e = enum_name(k, 0, &n, &nl, NULL);
        if (e == ERROR_NO_MORE_ITEMS) break;
        if (e) return e;
        HANDLE c;
        e = open_sub(k, n, 0, 0xF003F, &c, 0, NULL);
        if (!e) { e = delete_tree(c); if (!e) e = st2err(NtDeleteKey(c)); sys_close((u64)c); }
        proc_free(n);
        if (e) return e;
    }
    for (;;) {
        u8 *b;
        LONG e = enum_value_raw(k, 0, &b);
        if (e == ERROR_NO_MORE_ITEMS) return ERROR_SUCCESS;
        if (e) return e;
        u32 nl = ((u32 *)b)[4] / 2;
        wchar *n = proc_alloc(2ull * nl + 2);
        if (n) { memcpy(n, b + 20, 2ull * nl); n[nl] = 0; }
        USTR u; ustr_set(&u, n);
        NTSTATUS st = NtDeleteValueKey(k, &u);
        wfree(n);
        proc_free(b);
        if (st) return st2err(st);
    }
}
static LONG WINAPI RegDeleteTreeW(HKEY h, const wchar *sub)
{
    HANDLE k;
    LONG e = (sub && *sub) ? open_sub(h, sub, 0, 0xF003F, &k, 0, NULL) : real_key(h, &k);
    if (e) return e;
    e = delete_tree(k);
    if (!e && sub && *sub) e = st2err(NtDeleteKey(k));
    if (sub && *sub) sys_close((u64)k);
    return e;
}
static LONG WINAPI RegDeleteTreeA(HKEY h, const char *sub) { wchar *w = a2w_dup(sub); LONG e = RegDeleteTreeW(h, w); wfree(w); return e; }
static LONG WINAPI SHDeleteKeyW(HKEY h, const wchar *sub) { return RegDeleteTreeW(h, sub); }

/* the old 16-bit style functions: the default value of a subkey */
static LONG WINAPI RegQueryValueW(HKEY h, const wchar *sub, wchar *data, LONG *cb)
{
    HKEY k = h;
    LONG e = ERROR_SUCCESS;
    if (sub && *sub && (e = RegOpenKeyExW(h, sub, 0, 0x20019, &k))) return e;
    DWORD t, n = cb ? (DWORD)*cb : 0;
    e = RegQueryValueExW(k, NULL, NULL, &t, (u8 *)data, data ? &n : NULL);
    if (e == ERROR_FILE_NOT_FOUND) { e = ERROR_SUCCESS; n = 2; if (data && cb && *cb >= 2) data[0] = 0; }
    if (!e && t != REG_SZ && n != 2) e = ERROR_INVALID_PARAMETER;
    if (cb) *cb = (LONG)n;
    if (k != h) RegCloseKey(k);
    return e;
}
static LONG WINAPI RegQueryValueA(HKEY h, const char *sub, char *data, LONG *cb)
{
    HKEY k = h;
    LONG e = ERROR_SUCCESS;
    if (sub && *sub && (e = RegOpenKeyExA(h, sub, 0, 0x20019, &k))) return e;
    DWORD t, n = cb ? (DWORD)*cb : 0;
    e = RegQueryValueExA(k, NULL, NULL, &t, (u8 *)data, data ? &n : NULL);
    if (e == ERROR_FILE_NOT_FOUND) { e = ERROR_SUCCESS; n = 1; if (data && cb && *cb >= 1) data[0] = 0; }
    if (cb) *cb = (LONG)n;
    if (k != h) RegCloseKey(k);
    return e;
}
static LONG WINAPI RegSetValueW(HKEY h, const wchar *sub, DWORD type, const wchar *data, DWORD cb)
{
    (void)cb;
    if (type != REG_SZ || !data) return ERROR_INVALID_PARAMETER;
    return RegSetKeyValueW(h, sub, NULL, REG_SZ, data, (DWORD)(wcslen(data) * 2 + 2));
}
static LONG WINAPI RegSetValueA(HKEY h, const char *sub, DWORD type, const char *data, DWORD cb)
{
    (void)cb;
    if (type != REG_SZ || !data) return ERROR_INVALID_PARAMETER;
    return RegSetKeyValueA(h, sub, NULL, REG_SZ, data, (DWORD)strlen(data) + 1);
}

static LONG WINAPI RegFlushKey(HKEY h)
{
    HANDLE k;
    LONG e = real_key(h, &k);
    return e ? e : st2err(NtFlushKey(k));
}
static LONG WINAPI RegNotifyChangeKeyValue(HKEY h, BOOL subtree, DWORD filter, HANDLE ev, BOOL async)
{
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    if (async && !ev) return ERROR_INVALID_PARAMETER;
    IOSB io;
    return st2err(NtNotifyChangeKey(k, async ? ev : NULL, NULL, NULL, &io, filter, subtree, NULL, 0, async));
}
static LONG WINAPI RegOpenCurrentUser(DWORD sam, HKEY *out) { return RegOpenKeyExW((HKEY)(s64)(s32)0x80000001, NULL, 0, sam, out); }
static LONG WINAPI RegOpenUserClassesRoot(HANDLE tok, DWORD opts, DWORD sam, HKEY *out)
{
    (void)tok; (void)opts;
    return RegOpenKeyExW((HKEY)(s64)(s32)0x80000001, (const wchar *)L"Software\\Classes", 0, sam, out);
}
/* RegOverridePredefKey: map a predefined key to another key of this process (NULL = back to normal) */
static LONG WINAPI RegOverridePredefKey(HKEY pre, HKEY nk)
{
    int i = predef_index(pre);
    if (i < 0) return ERROR_INVALID_HANDLE;
    HANDLE real = NULL, dup = NULL;
    if (nk) {
        LONG e = real_key(nk, &real);
        if (e) return e;
        u64 out = 0;
        if (sys_duplicate(~0ull, (u64)real, ~0ull, &out, 0) == ~0ull) return ERROR_INVALID_HANDLE;
        dup = (HANDLE)out;
    }
    ulock(&predef_lock);
    HANDLE old = override_[i];
    override_[i] = dup;
    uunlock(&predef_lock);
    if (old) sys_close((u64)old);
    return ERROR_SUCCESS;
}
static LONG WINAPI RegDisablePredefinedCache(void) { return ERROR_SUCCESS; }
static LONG WINAPI RegDisablePredefinedCacheEx(void) { return ERROR_SUCCESS; }
static LONG WINAPI RegLoadKeyW(HKEY h, const wchar *sub, const wchar *file) { (void)h; (void)sub; (void)file; return ERROR_PRIVILEGE_NOT_HELD; }
static LONG WINAPI RegLoadKeyA(HKEY h, const char *sub, const char *file) { (void)h; (void)sub; (void)file; return ERROR_PRIVILEGE_NOT_HELD; }
static LONG WINAPI RegUnLoadKeyW(HKEY h, const wchar *sub) { (void)h; (void)sub; return ERROR_PRIVILEGE_NOT_HELD; }
static LONG WINAPI RegSaveKeyW(HKEY h, const wchar *f, void *sa) { (void)h; (void)f; (void)sa; return ERROR_PRIVILEGE_NOT_HELD; }
static LONG WINAPI RegRestoreKeyW(HKEY h, const wchar *f, DWORD fl) { (void)h; (void)f; (void)fl; return ERROR_PRIVILEGE_NOT_HELD; }
static LONG WINAPI RegConnectRegistryW(const wchar *machine, HKEY h, HKEY *out)
{
    if (machine && *machine) return ERROR_BAD_NETPATH;
    if (!out) return ERROR_INVALID_PARAMETER;
    *out = h;
    return ERROR_SUCCESS;
}
static LONG WINAPI RegConnectRegistryA(const char *machine, HKEY h, HKEY *out) { return RegConnectRegistryW(machine && *machine ? (const wchar *)L"x" : NULL, h, out); }
static LONG WINAPI RegGetKeySecurity(HKEY h, DWORD info, void *sd, DWORD *cb)
{
    (void)h; (void)info;
    if (!cb) return ERROR_INVALID_PARAMETER;
    if (*cb < 20 || !sd) { *cb = 20; return ERROR_INSUFFICIENT_BUFFER; }
    memset(sd, 0, 20); ((u8 *)sd)[0] = 1; ((u16 *)sd)[1] = 0x8000;   /* an empty self-relative descriptor */
    *cb = 20;
    return ERROR_SUCCESS;
}
static LONG WINAPI RegSetKeySecurity(HKEY h, DWORD info, void *sd) { (void)h; (void)info; (void)sd; return ERROR_SUCCESS; }
/* RegLoadMUIString: the value itself, or "@file,-id" through the file's string table */

static LONG WINAPI RegLoadMUIStringW(HKEY h, const wchar *value, wchar *out, DWORD cb, DWORD *need, DWORD flags, const wchar *dir)
{
    (void)flags; (void)dir;
    u8 *d; u32 t, size;
    HANDLE k;
    LONG e = real_key(h, &k);
    if (e) return e;
    if ((e = query_raw(k, value, &t, &d, &size))) return e;
    if (t != REG_SZ && t != REG_EXPAND_SZ) { proc_free(d); return ERROR_FILE_NOT_FOUND; }
    wchar *s = (wchar *)d, res[512];
    u32 n = size / 2;
    while (n && !s[n - 1]) n--;
    s[n] = 0;                                                  /* query_raw's buffer has room */
    if (s[0] == '@') {
        wchar file[260];
        u32 i = 1, j = 0;
        while (s[i] && s[i] != ',' && j < 259) file[j++] = s[i++];
        file[j] = 0;
        long id = 0;
        if (s[i] == ',' && s[i + 1] == '-') for (i += 2; s[i] >= '0' && s[i] <= '9'; i++) id = id * 10 + (s[i] - '0');
        void *m = LoadLibraryExW(file, NULL, 2);              /* LOAD_LIBRARY_AS_DATAFILE */
        int got = m ? rsrc_load_string(m, (u32)id, res, 512) : 0;
        if (m) FreeLibrary(m);
        if (got <= 0) { proc_free(d); return ERROR_FILE_NOT_FOUND; }
        s = res; n = (u32)got;
    }
    if (need) *need = (n + 1) * 2;
    if (!out || cb < (n + 1) * 2) { proc_free(d); return ERROR_MORE_DATA; }
    memcpy(out, s, 2ull * n); out[n] = 0;
    proc_free(d);
    return ERROR_SUCCESS;
}

/* ==== the user, tokens, SIDs ====================================================== */
static BOOL WINAPI GetUserNameW(wchar *buf, DWORD *n)
{
    wchar name[64];
    u32 len = (u32)cm_info(U(CMI_USER_NAME), U(name), U(64));
    if (len >= 64) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!n) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!buf || *n < len + 1) { *n = len + 1; set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(buf, name, 2ull * len + 2);
    *n = len + 1;
    return TRUE;
}
static BOOL WINAPI GetUserNameA(char *buf, DWORD *n)
{
    wchar w[64]; DWORD wn = 64;
    if (!GetUserNameW(w, &wn)) return FALSE;
    char a[192];
    u32 al = (u32)utf16_to_utf8(w, wn - 1, a, sizeof a - 1);
    a[al] = 0;
    if (!n) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!buf || *n < al + 1) { *n = al + 1; set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(buf, a, al + 1);
    *n = al + 1;
    return TRUE;
}

/* SIDs: revision 1, count, 6-byte authority (big endian), sub-authorities */
typedef struct { u8 rev, count, auth[6]; u32 sub[15]; } SID_;
static u32 sid_len(const SID_ *s) { return 8 + 4u * s->count; }
static int parse_sid(const char *str, SID_ *s)
{
    if (strncmp(str, "S-1-", 4)) return 0;
    memset(s, 0, sizeof *s);
    s->rev = 1;
    char *e;
    u64 auth = strtoull(str + 4, &e, 10);
    for (int i = 0; i < 6; i++) s->auth[5 - i] = (u8)(auth >> (8 * i));
    while (*e == '-' && s->count < 15) { s->sub[s->count++] = (u32)strtoull(e + 1, &e, 10); }
    return *e == 0;
}
static void sid_str(const SID_ *s, char *out, size_t max)
{
    u64 auth = 0;
    for (int i = 0; i < 6; i++) auth = auth << 8 | s->auth[i];
    size_t n = (size_t)fmt_snprintf(out, max, "S-%u-%llu", s->rev, auth);
    for (int i = 0; i < s->count && n < max; i++) n += (size_t)fmt_snprintf(out + n, max - n, "-%u", s->sub[i]);
}
static const struct { const char *sid, *name, *domain; u32 use; } known[] = {
    { CM_USER_SID, CM_USER_NAME, "PORTALS", 1 },                    /* SidTypeUser */
    { "S-1-5-32-544", "Administrators", "BUILTIN", 4 },             /* SidTypeAlias */
    { "S-1-5-32-545", "Users", "BUILTIN", 4 },
    { "S-1-1-0", "Everyone", "", 5 },                               /* SidTypeWellKnownGroup */
    { "S-1-5-11", "Authenticated Users", "NT AUTHORITY", 5 },
    { "S-1-5-4", "INTERACTIVE", "NT AUTHORITY", 5 },
    { "S-1-5-18", "SYSTEM", "NT AUTHORITY", 5 },
    { "S-1-5-19", "LOCAL SERVICE", "NT AUTHORITY", 5 },
    { "S-1-5-20", "NETWORK SERVICE", "NT AUTHORITY", 5 },
    { "S-1-16-12288", "High Mandatory Level", "Mandatory Label", 10 },
};
static BOOL WINAPI IsValidSid(const SID_ *s) { return s && s->rev == 1 && s->count <= 15; }
static DWORD WINAPI GetLengthSid(const SID_ *s) { return IsValidSid(s) ? sid_len(s) : 0; }
static BOOL WINAPI EqualSid(const SID_ *a, const SID_ *b) { return IsValidSid(a) && IsValidSid(b) && sid_len(a) == sid_len(b) && !memcmp(a, b, sid_len(a)); }
static BOOL WINAPI CopySid(DWORD len, SID_ *d, const SID_ *s)
{
    if (!IsValidSid(s) || len < sid_len(s)) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(d, s, sid_len(s));
    return TRUE;
}
static DWORD WINAPI GetSidLengthRequired(u8 n) { return 8 + 4u * n; }
static BOOL WINAPI InitializeSid(SID_ *s, const u8 *auth, u8 n)
{
    if (!s || n > 15) return FALSE;
    s->rev = 1; s->count = n; memcpy(s->auth, auth, 6);
    for (int i = 0; i < n; i++) s->sub[i] = 0;
    return TRUE;
}
static u32 *WINAPI GetSidSubAuthority(SID_ *s, DWORD i) { return &s->sub[i]; }
static u8 *WINAPI GetSidSubAuthorityCount(SID_ *s) { return &s->count; }
static u8 *WINAPI GetSidIdentifierAuthority(SID_ *s) { return s->auth; }
static BOOL WINAPI AllocateAndInitializeSid(const u8 *auth, u8 n, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, SID_ **out)
{
    if (!out || n > 8) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    SID_ *s = proc_alloc(8 + 4u * n);
    if (!s) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    u32 v[8] = { a0, a1, a2, a3, a4, a5, a6, a7 };
    s->rev = 1; s->count = n; memcpy(s->auth, auth, 6);
    for (int i = 0; i < n; i++) s->sub[i] = v[i];
    *out = s;
    return TRUE;
}
static void *WINAPI FreeSid(SID_ *s) { wfree(s); return NULL; }
typedef void *(WINAPI *localalloc_fn)(u32, size_t);
static void *local_alloc(size_t n)
{
    static localalloc_fn la;
    if (!la) la = (localalloc_fn)k32("LocalAlloc");
    return la ? la(0x40, n) : NULL;
}
static BOOL WINAPI ConvertSidToStringSidA(const SID_ *s, char **out)
{
    if (!IsValidSid(s) || !out) { set_err(ERROR_INVALID_SID); return FALSE; }
    char b[192];
    sid_str(s, b, sizeof b);
    *out = local_alloc(strlen(b) + 1);
    if (!*out) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    strcpy(*out, b);
    return TRUE;
}
static BOOL WINAPI ConvertSidToStringSidW(const SID_ *s, wchar **out)
{
    if (!IsValidSid(s) || !out) { set_err(ERROR_INVALID_SID); return FALSE; }
    char b[192];
    sid_str(s, b, sizeof b);
    size_t n = strlen(b);
    *out = local_alloc(2 * n + 2);
    if (!*out) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    utf8_to_utf16(b, n, *out, n); (*out)[n] = 0;
    return TRUE;
}
static BOOL WINAPI ConvertStringSidToSidA(const char *str, SID_ **out)
{
    SID_ s;
    if (!str || !out || !parse_sid(str, &s)) { set_err(ERROR_INVALID_SID); return FALSE; }
    *out = local_alloc(sid_len(&s));
    if (!*out) { set_err(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    memcpy(*out, &s, sid_len(&s));
    return TRUE;
}
static BOOL WINAPI ConvertStringSidToSidW(const wchar *str, SID_ **out)
{
    char a[192];
    if (!str) { set_err(ERROR_INVALID_SID); return FALSE; }
    size_t n = utf16_to_utf8(str, wcslen(str), a, sizeof a - 1); a[n] = 0;
    return ConvertStringSidToSidA(a, out);
}
static int known_index(const SID_ *s)
{
    char b[192];
    if (!IsValidSid(s)) return -1;
    sid_str(s, b, sizeof b);
    for (unsigned i = 0; i < sizeof known / sizeof known[0]; i++) if (!strcmp(b, known[i].sid)) return (int)i;
    return -1;
}
static BOOL put_name_w(const char *s, wchar *out, DWORD *cch)
{
    size_t n = strlen(s);
    if (!out || *cch <= n) { *cch = (DWORD)n + 1; return FALSE; }
    size_t k = utf8_to_utf16(s, n, out, n); out[k] = 0;
    *cch = (DWORD)k;
    return TRUE;
}
static BOOL put_name_a(const char *s, char *out, DWORD *cch)
{
    size_t n = strlen(s);
    if (!out || *cch <= n) { *cch = (DWORD)n + 1; return FALSE; }
    memcpy(out, s, n + 1);
    *cch = (DWORD)n;
    return TRUE;
}
static BOOL WINAPI LookupAccountSidW(const wchar *sys, const SID_ *s, wchar *name, DWORD *cn, wchar *dom, DWORD *cd, u32 *use)
{
    (void)sys;
    int i = known_index(s);
    if (i < 0) { set_err(ERROR_NONE_MAPPED); return FALSE; }
    if (!cn || !cd) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    BOOL a = put_name_w(known[i].name, name, cn), b = put_name_w(known[i].domain, dom, cd);
    if (!a || !b) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (use) *use = known[i].use;
    return TRUE;
}
static BOOL WINAPI LookupAccountSidA(const char *sys, const SID_ *s, char *name, DWORD *cn, char *dom, DWORD *cd, u32 *use)
{
    (void)sys;
    int i = known_index(s);
    if (i < 0) { set_err(ERROR_NONE_MAPPED); return FALSE; }
    if (!cn || !cd) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    BOOL a = put_name_a(known[i].name, name, cn), b = put_name_a(known[i].domain, dom, cd);
    if (!a || !b) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (use) *use = known[i].use;
    return TRUE;
}
static BOOL lookup_name(const char *n, SID_ *s, u32 *idx)
{
    const char *bs = strrchr(n, '\\');
    if (bs) n = bs + 1;
    for (unsigned i = 0; i < sizeof known / sizeof known[0]; i++)
        if (!stricmp_(n, known[i].name)) { parse_sid(known[i].sid, s); *idx = i; return TRUE; }
    return FALSE;
}
static BOOL WINAPI LookupAccountNameA(const char *sys, const char *n, SID_ *sid, DWORD *cb, char *dom, DWORD *cd, u32 *use)
{
    (void)sys;
    SID_ s; u32 i;
    if (!n || !cb || !cd || !lookup_name(n, &s, &i)) { set_err(ERROR_NONE_MAPPED); return FALSE; }
    BOOL ok = *cb >= sid_len(&s) && sid;
    if (ok) memcpy(sid, &s, sid_len(&s));
    *cb = sid_len(&s);
    if (!put_name_a(known[i].domain, dom, cd) || !ok) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (use) *use = known[i].use;
    return TRUE;
}
static BOOL WINAPI LookupAccountNameW(const wchar *sys, const wchar *n, SID_ *sid, DWORD *cb, wchar *dom, DWORD *cd, u32 *use)
{
    (void)sys;
    char a[256];
    SID_ s; u32 i;
    if (!n || !cb || !cd) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    size_t k = utf16_to_utf8(n, wcslen(n), a, sizeof a - 1); a[k] = 0;
    if (!lookup_name(a, &s, &i)) { set_err(ERROR_NONE_MAPPED); return FALSE; }
    BOOL ok = *cb >= sid_len(&s) && sid;
    if (ok) memcpy(sid, &s, sid_len(&s));
    *cb = sid_len(&s);
    if (!put_name_w(known[i].domain, dom, cd) || !ok) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (use) *use = known[i].use;
    return TRUE;
}
static BOOL WINAPI CreateWellKnownSid(u32 type, const SID_ *dom, SID_ *out, DWORD *cb)
{
    (void)dom;
    const char *s = type == 1 ? "S-1-1-0" : type == 22 ? "S-1-5-18" : type == 26 ? "S-1-5-32-544" : type == 27 ? "S-1-5-32-545" :
                    type == 17 ? "S-1-5-11" : type == 13 ? "S-1-5-4" : type == 23 ? "S-1-5-19" : type == 24 ? "S-1-5-20" :
                    type == 68 ? "S-1-16-12288" : type == 66 ? "S-1-16-4096" : type == 67 ? "S-1-16-8192" : NULL;
    SID_ sid;
    if (!s || !cb || !parse_sid(s, &sid)) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!out || *cb < sid_len(&sid)) { *cb = sid_len(&sid); set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(out, &sid, sid_len(&sid));
    *cb = sid_len(&sid);
    return TRUE;
}
static BOOL WINAPI IsWellKnownSid(const SID_ *s, u32 type)
{
    u8 buf[68]; DWORD cb = sizeof buf;
    return CreateWellKnownSid(type, NULL, (SID_ *)buf, &cb) && EqualSid(s, (SID_ *)buf);
}
static BOOL WINAPI CheckTokenMembership(HANDLE tok, const SID_ *s, BOOL *is)
{
    (void)tok;
    if (!is) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    int i = known_index(s);
    *is = i >= 0 && i <= 5;                                   /* the user, Administrators, Users, Everyone, ... */
    return TRUE;
}

/* tokens: a real kernel handle (an event) so CloseHandle works; there is one user */
static BOOL WINAPI OpenProcessToken(HANDLE proc, DWORD access, HANDLE *out)
{
    (void)proc; (void)access;
    if (!out) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    *out = (HANDLE)sys_create_event(1, 0);
    return *out != NULL;
}
static BOOL WINAPI OpenThreadToken(HANDLE th, DWORD access, BOOL self, HANDLE *out)
{
    (void)th; (void)access; (void)self;
    if (out) *out = NULL;
    set_err(ERROR_NO_TOKEN);
    return FALSE;
}
static BOOL WINAPI DuplicateTokenEx(HANDLE t, DWORD a, void *sa, int lvl, int type, HANDLE *out) { (void)t; (void)a; (void)sa; (void)lvl; (void)type; return OpenProcessToken(NULL, 0, out); }
static BOOL WINAPI DuplicateToken(HANDLE t, int lvl, HANDLE *out) { (void)t; (void)lvl; return OpenProcessToken(NULL, 0, out); }
static BOOL WINAPI ImpersonateSelf(int lvl) { (void)lvl; return TRUE; }
static BOOL WINAPI RevertToSelf(void) { return TRUE; }
static BOOL WINAPI SetThreadToken(HANDLE *th, HANDLE tok) { (void)th; (void)tok; return TRUE; }

static const char *const privs[] = { NULL, NULL, "SeCreateTokenPrivilege", "SeAssignPrimaryTokenPrivilege", "SeLockMemoryPrivilege",
    "SeIncreaseQuotaPrivilege", "SeMachineAccountPrivilege", "SeTcbPrivilege", "SeSecurityPrivilege", "SeTakeOwnershipPrivilege",
    "SeLoadDriverPrivilege", "SeSystemProfilePrivilege", "SeSystemtimePrivilege", "SeProfileSingleProcessPrivilege",
    "SeIncreaseBasePriorityPrivilege", "SeCreatePagefilePrivilege", "SeCreatePermanentPrivilege", "SeBackupPrivilege",
    "SeRestorePrivilege", "SeShutdownPrivilege", "SeDebugPrivilege", "SeAuditPrivilege", "SeSystemEnvironmentPrivilege",
    "SeChangeNotifyPrivilege", "SeRemoteShutdownPrivilege", "SeUndockPrivilege", "SeSyncAgentPrivilege",
    "SeEnableDelegationPrivilege", "SeManageVolumePrivilege", "SeImpersonatePrivilege", "SeCreateGlobalPrivilege",
    "SeTrustedCredManAccessPrivilege", "SeRelabelPrivilege", "SeIncreaseWorkingSetPrivilege", "SeTimeZonePrivilege",
    "SeCreateSymbolicLinkPrivilege", "SeDelegateSessionUserImpersonatePrivilege" };
#define N_PRIVS (sizeof privs / sizeof privs[0])
static BOOL WINAPI LookupPrivilegeValueA(const char *sys, const char *name, u32 *luid)
{
    (void)sys;
    for (u32 i = 2; name && i < N_PRIVS; i++) if (!stricmp_(name, privs[i])) { luid[0] = i; luid[1] = 0; return TRUE; }
    set_err(1313);                                             /* ERROR_NO_SUCH_PRIVILEGE */
    return FALSE;
}
static BOOL WINAPI LookupPrivilegeValueW(const wchar *sys, const wchar *name, u32 *luid)
{
    (void)sys;
    char a[64];
    if (!name) { set_err(1313); return FALSE; }
    size_t n = utf16_to_utf8(name, wcslen(name), a, sizeof a - 1); a[n] = 0;
    return LookupPrivilegeValueA(NULL, a, luid);
}
static BOOL WINAPI LookupPrivilegeNameW(const wchar *sys, const u32 *luid, wchar *out, DWORD *cch)
{
    (void)sys;
    if (!luid || luid[0] < 2 || luid[0] >= N_PRIVS || !cch) { set_err(1313); return FALSE; }
    if (!put_name_w(privs[luid[0]], out, cch)) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    return TRUE;
}
static BOOL WINAPI LookupPrivilegeNameA(const char *sys, const u32 *luid, char *out, DWORD *cch)
{
    (void)sys;
    if (!luid || luid[0] < 2 || luid[0] >= N_PRIVS || !cch) { set_err(1313); return FALSE; }
    if (!put_name_a(privs[luid[0]], out, cch)) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    return TRUE;
}
static BOOL WINAPI AdjustTokenPrivileges(HANDLE t, BOOL all, const void *np, DWORD len, void *prev, DWORD *ret)
{
    (void)t; (void)all; (void)np;
    if (prev && len >= 4) memset(prev, 0, 4);
    if (ret) *ret = 4;
    set_err(ERROR_SUCCESS);                                    /* everything granted: we are the administrator */
    return TRUE;
}
static BOOL WINAPI PrivilegeCheck(HANDLE t, void *set, BOOL *res) { (void)t; (void)set; if (res) *res = TRUE; return TRUE; }

/* GetTokenInformation: the classes programs ask for */
static BOOL WINAPI GetTokenInformation(HANDLE tok, u32 cls, void *buf, DWORD len, DWORD *ret)
{
    (void)tok;
    u8 tmp[512];
    memset(tmp, 0, sizeof tmp);
    u32 need = 0;
    SID_ s;
    u64 base = (u64)buf;                                       /* pointers inside are absolute: built for buf */
    switch (cls) {
    case 1: case 4: case 5: {                                  /* TokenUser / TokenOwner / TokenPrimaryGroup */
        parse_sid(CM_USER_SID, &s);
        u32 off = cls == 1 ? 16 : 8;
        *(u64 *)tmp = base + off;
        memcpy(tmp + off, &s, sid_len(&s));
        need = off + sid_len(&s);
        break;
    }
    case 2: {                                                  /* TokenGroups */
        static const char *const g[] = { "S-1-1-0", "S-1-5-32-544", "S-1-5-32-545", "S-1-5-4", "S-1-5-11", "S-1-16-12288" };
        static const u32 attr[] = { 7, 0xF, 7, 7, 7, 0x60 };
        u32 n = 6, off = 8 + 16 * n;
        *(u32 *)tmp = n;
        for (u32 i = 0; i < n; i++) {
            parse_sid(g[i], &s);
            *(u64 *)(tmp + 8 + 16 * i) = base + off;
            *(u32 *)(tmp + 16 + 16 * i) = attr[i];
            memcpy(tmp + off, &s, sid_len(&s));
            off += sid_len(&s);
        }
        need = off;
        break;
    }
    case 3: {                                                  /* TokenPrivileges: shutdown, change notify (enabled) */
        *(u32 *)tmp = 2;
        *(u32 *)(tmp + 4) = 19; *(u32 *)(tmp + 12) = 0;
        *(u32 *)(tmp + 16) = 23; *(u32 *)(tmp + 24) = 3;
        need = 28;
        break;
    }
    case 6: need = 8; break;                                   /* TokenDefaultDacl: none */
    case 7: memcpy(tmp, "User32  ", 8); need = 16; break;      /* TokenSource */
    case 8: *(u32 *)tmp = 1; need = 4; break;                  /* TokenType: primary */
    case 10: *(u32 *)tmp = 0x1000; *(u32 *)(tmp + 8) = 0x3E7; *(s64 *)(tmp + 16) = 0x7FFFFFFFFFFFFFFFll;
             *(u32 *)(tmp + 24) = 1; *(u32 *)(tmp + 40) = 6; *(u32 *)(tmp + 44) = 2; need = 56; break;   /* TokenStatistics */
    case 12: *(u32 *)tmp = 1; need = 4; break;                 /* TokenSessionId */
    case 17: *(u32 *)tmp = 0x3E7; need = 8; break;             /* TokenOrigin */
    case 18: *(u32 *)tmp = 1; need = 4; break;                 /* TokenElevationType: default (no split token) */
    case 20: *(u32 *)tmp = 1; need = 4; break;                 /* TokenElevation: elevated */
    case 23: case 24: case 26: case 29: need = 4; break;       /* virtualization allowed/enabled, UIAccess, AppContainer: 0 */
    case 25: {                                                 /* TokenIntegrityLevel: high */
        parse_sid("S-1-16-12288", &s);
        *(u64 *)tmp = base + 16; *(u32 *)(tmp + 8) = 0x60;
        memcpy(tmp + 16, &s, sid_len(&s));
        need = 16 + sid_len(&s);
        break;
    }
    case 27: *(u32 *)tmp = 1; need = 4; break;                 /* TokenMandatoryPolicy: NO_WRITE_UP */
    default: set_err(ERROR_INVALID_PARAMETER); return FALSE;
    }
    if (ret) *ret = need;
    if (!buf || len < need) { set_err(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(buf, tmp, need);
    return TRUE;
}
static BOOL WINAPI SetTokenInformation(HANDLE t, u32 c, void *b, DWORD l) { (void)t; (void)c; (void)b; (void)l; return TRUE; }

/* security descriptors: enough for programs that build one for CreateFile / pipes */
static BOOL WINAPI InitializeSecurityDescriptor(void *sd, DWORD rev)
{
    if (!sd) return FALSE;
    memset(sd, 0, 40); ((u8 *)sd)[0] = (u8)rev;
    return TRUE;
}
static BOOL WINAPI SetSecurityDescriptorDacl(void *sd, BOOL present, void *acl, BOOL def)
{
    if (!sd) return FALSE;
    u16 *ctl = (u16 *)((u8 *)sd + 2);
    *ctl = (u16)((*ctl & ~0xC) | (present ? 4 : 0) | (def ? 8 : 0));
    *(void **)((u8 *)sd + 32) = acl;
    return TRUE;
}
static BOOL WINAPI SetSecurityDescriptorOwner(void *sd, void *o, BOOL def) { (void)def; if (!sd) return FALSE; *(void **)((u8 *)sd + 8) = o; return TRUE; }
static BOOL WINAPI SetSecurityDescriptorGroup(void *sd, void *g, BOOL def) { (void)def; if (!sd) return FALSE; *(void **)((u8 *)sd + 16) = g; return TRUE; }
static BOOL WINAPI IsValidSecurityDescriptor(void *sd) { return sd && ((u8 *)sd)[0] == 1; }
static BOOL WINAPI InitializeAcl(void *acl, DWORD size, DWORD rev)
{
    if (!acl || size < 8) return FALSE;
    u8 *a = acl;
    memset(a, 0, 8); a[0] = (u8)rev; *(u16 *)(a + 2) = (u16)size;
    return TRUE;
}
static BOOL WINAPI AddAccessAllowedAce(void *acl, DWORD rev, DWORD mask, void *sid) { (void)acl; (void)rev; (void)mask; (void)sid; return TRUE; }
static BOOL WINAPI AddAccessAllowedAceEx(void *acl, DWORD rev, DWORD fl, DWORD mask, void *sid) { (void)fl; return AddAccessAllowedAce(acl, rev, mask, sid); }
static BOOL WINAPI ConvertStringSecurityDescriptorToSecurityDescriptorW(const wchar *s, DWORD rev, void **sd, DWORD *len)
{
    (void)s; (void)rev;
    if (!sd) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    *sd = local_alloc(20);
    if (!*sd) return FALSE;
    ((u8 *)*sd)[0] = 1; ((u16 *)*sd)[1] = 0x8000;
    if (len) *len = 20;
    return TRUE;
}
static BOOL WINAPI ConvertStringSecurityDescriptorToSecurityDescriptorA(const char *s, DWORD rev, void **sd, DWORD *len)
{
    (void)s;
    return ConvertStringSecurityDescriptorToSecurityDescriptorW(NULL, rev, sd, len);
}

/* ==== random numbers: ChaCha20, seeded from the CPU ================================ */
static u32 rol(u32 v, int n) { return (v << n) | (v >> (32 - n)); }
#define QR(a, b, c, d) a += b; d ^= a; d = rol(d, 16); c += d; b ^= c; b = rol(b, 12); a += b; d ^= a; d = rol(d, 8); c += d; b ^= c; b = rol(b, 7)
static void chacha_block(const u32 key[8], u64 ctr, const u32 nonce[2], u32 out[16])
{
    u32 x[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574, key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
                  (u32)ctr, (u32)(ctr >> 32), nonce[0], nonce[1] }, in[16];
    memcpy(in, x, sizeof in);
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]); QR(x[1], x[5], x[9], x[13]); QR(x[2], x[6], x[10], x[14]); QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]); QR(x[1], x[6], x[11], x[12]); QR(x[2], x[7], x[8], x[13]); QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++) out[i] = x[i] + in[i];
}
static u32 rng_key[8], rng_nonce[2];
static u64 rng_ctr, rng_out;
static int rng_seeded;
static ulock_t rng_lock;
static int cpu_rand(int seed, u64 *v)                          /* RDSEED (seed = 1) or RDRAND, with retries */
{
    static int have = -1;
    if (have < 0) {
        u32 a, b, c, d;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
        have = (c >> 30) & 1;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
        if ((b >> 18) & 1) have |= 2;
    }
    if (!(have & (seed ? 2 : 1))) return 0;
    for (int i = 0; i < 16; i++) {
        u8 ok;
        if (seed) __asm__ volatile("rdseed %0; setc %1" : "=r"(*v), "=qm"(ok));
        else __asm__ volatile("rdrand %0; setc %1" : "=r"(*v), "=qm"(ok));
        if (ok) return 1;
    }
    return 0;
}
static void rng_seed(void)
{
    u32 pool[16];
    memset(pool, 0, sizeof pool);
    for (int i = 0; i < 8; i++) {
        u64 v = 0;
        if (cpu_rand(1, &v) || cpu_rand(0, &v)) { pool[2 * i] ^= (u32)v; pool[2 * i + 1] ^= (u32)(v >> 32); }
    }
    /* timer jitter: the low bits of short TSC intervals, plus clocks and addresses */
    for (int i = 0; i < 64; i++) {
        u64 t0 = rdtsc_();
        for (volatile int k = 0; k < 16 + (i & 7); k++) ;
        u64 t1 = rdtsc_();
        pool[i & 15] = rol(pool[i & 15], 5) ^ (u32)(t1 - t0) ^ (u32)(t1 >> (i & 7));
    }
    u64 extra[6] = { rdtsc_(), *(volatile u64 *)0x7FFE0014, (u64)current_tid_u(), (u64)&pool, (u64)cur, filetime_now() };
    for (int i = 0; i < 6; i++) { pool[(i * 2 + 3) & 15] ^= (u32)extra[i]; pool[(i * 2 + 4) & 15] ^= (u32)(extra[i] >> 32); }
    u32 key[8], out[16];
    for (int i = 0; i < 8; i++) key[i] = rng_key[i] ^ pool[i];
    u32 nonce[2] = { pool[8] ^ pool[10] ^ pool[12] ^ pool[14], pool[9] ^ pool[11] ^ pool[13] ^ pool[15] };
    chacha_block(key, rng_ctr++, nonce, out);
    memcpy(rng_key, out, 32);
    rng_nonce[0] = out[8]; rng_nonce[1] = out[9];
    rng_out = 0;
    rng_seeded = 1;
}
static void rng_bytes(u8 *buf, size_t n)
{
    ulock(&rng_lock);
    if (!rng_seeded || rng_out > (1u << 20)) rng_seed();
    u32 blk[16];
    while (n) {
        chacha_block(rng_key, rng_ctr++, rng_nonce, blk);
        size_t k = n < 64 ? n : 64;
        memcpy(buf, blk, k);
        buf += k; n -= k; rng_out += k;
    }
    chacha_block(rng_key, rng_ctr++, rng_nonce, blk);           /* fast key erasure */
    memcpy(rng_key, blk, 32);
    memset(blk, 0, sizeof blk);
    uunlock(&rng_lock);
}
static BOOL WINAPI SystemFunction036(void *buf, DWORD len) { if (len && !buf) return FALSE; rng_bytes(buf, len); return TRUE; }
static BOOL WINAPI SystemFunction040(void *m, DWORD n, DWORD f) { (void)m; (void)n; (void)f; return TRUE; }   /* RtlEncryptMemory */
static BOOL WINAPI SystemFunction041(void *m, DWORD n, DWORD f) { (void)m; (void)n; (void)f; return TRUE; }   /* RtlDecryptMemory */
static BOOL WINAPI CryptAcquireContextW(u64 *prov, const wchar *c, const wchar *p, DWORD type, DWORD fl)
{
    (void)c; (void)p; (void)type; (void)fl;
    if (!prov) { set_err(ERROR_INVALID_PARAMETER); return FALSE; }
    *prov = 0x50524E47;                                        /* "PRNG": one provider for everything */
    return TRUE;
}
static BOOL WINAPI CryptAcquireContextA(u64 *prov, const char *c, const char *p, DWORD type, DWORD fl) { (void)c; (void)p; return CryptAcquireContextW(prov, NULL, NULL, type, fl); }
static BOOL WINAPI CryptReleaseContext(u64 prov, DWORD fl) { (void)prov; (void)fl; return TRUE; }
static BOOL WINAPI CryptGenRandom(u64 prov, DWORD len, u8 *buf)
{
    if (!prov) { set_err(ERROR_INVALID_HANDLE); return FALSE; }
    return SystemFunction036(buf, len);
}

/* ==== IsTextUnicode ===================================================================== */
static BOOL WINAPI IsTextUnicode(const void *buf, int len, int *flags)
{
    const u8 *b = buf;
    const wchar *w = buf;
    int want = flags ? *flags : 0xFFFF, out = 0, n = len / 2;
    if (len & 1) out |= 0x200;                                 /* ODD_LENGTH */
    if (len >= 2 && w[0] == 0xFEFF) out |= 0x8;                /* SIGNATURE */
    if (len >= 2 && w[0] == 0xFFFE) out |= 0x80;               /* REVERSE_SIGNATURE */
    int ascii16 = n > 0, hi_zero = 0, lo_zero = 0, nul = 0;
    for (int i = 0; i < n; i++) {
        if (w[i] >= 0x100) ascii16 = 0;
        if (!(w[i] >> 8)) hi_zero++;
        if (!(w[i] & 0xFF)) lo_zero++;
        if (w[i] == 0x0D || w[i] == 0x0A || w[i] == 0x20 || w[i] == 0x09) out |= 0x4;    /* CONTROLS */
        if (w[i] == 0x0D00 || w[i] == 0x0A00 || w[i] == 0x2000 || w[i] == 0x0900) out |= 0x40;   /* REVERSE_CONTROLS */
        if (!w[i] && i < n - 1) nul = 1;
    }
    if (ascii16) out |= 0x1;
    if (n && hi_zero * 3 > n * 2) out |= 0x2;                  /* STATISTICS: mostly Latin text in UTF-16 */
    if (n && lo_zero * 3 > n * 2) out |= 0x20;                 /* REVERSE_STATISTICS */
    for (int i = 0; i < len; i++) if (!b[i]) { out |= 0x1000; break; }   /* NULL_BYTES (bad for ANSI text) */
    if (nul) out |= 0x1000;
    if (flags) *flags = out & want;
    if (out & (0x80 | 0x200)) return FALSE;
    if (out & 0x8) return TRUE;
    return (out & (0x1 | 0x2)) && !(out & 0x20) && n > 0;
}

/* ==== event log and service manager: stubs ============================================= */
static HANDLE WINAPI RegisterEventSourceW(const wchar *srv, const wchar *src) { (void)srv; (void)src; return (HANDLE)0xE7E0; }
static HANDLE WINAPI RegisterEventSourceA(const char *srv, const char *src) { (void)srv; (void)src; return (HANDLE)0xE7E0; }
static BOOL WINAPI DeregisterEventSource(HANDLE h) { (void)h; return TRUE; }
static BOOL WINAPI ReportEventW(HANDLE h, u16 type, u16 cat, DWORD id, void *sid, u16 n, DWORD datalen, const wchar **strs, void *data)
{
    (void)h; (void)cat; (void)sid; (void)datalen; (void)data;
    char line[256];
    int k = fmt_snprintf(line, sizeof line, "eventlog: type %u id %u:", type, id & 0xFFFF);
    for (u16 i = 0; strs && i < n && k < 240; i++) {
        line[k++] = ' ';
        k += (int)utf16_to_utf8(strs[i], wcslen(strs[i]), line + k, (size_t)(250 - k));
    }
    line[k++] = '\n'; line[k] = 0;
    sys_debug(line);
    return TRUE;
}
static BOOL WINAPI ReportEventA(HANDLE h, u16 type, u16 cat, DWORD id, void *sid, u16 n, DWORD datalen, const char **strs, void *data)
{
    wchar *w[8] = { 0 };
    u16 m = n > 8 ? 8 : n;
    for (u16 i = 0; i < m; i++) w[i] = a2w_dup(strs[i]);
    BOOL r = ReportEventW(h, type, cat, id, sid, m, datalen, (const wchar **)w, data);
    for (u16 i = 0; i < m; i++) wfree(w[i]);
    return r;
}
static HANDLE WINAPI OpenEventLogW(const wchar *s, const wchar *n) { (void)s; (void)n; return (HANDLE)0xE7E1; }
static HANDLE WINAPI OpenEventLogA(const char *s, const char *n) { (void)s; (void)n; return (HANDLE)0xE7E1; }
static BOOL WINAPI CloseEventLog(HANDLE h) { (void)h; return TRUE; }
static BOOL WINAPI ReadEventLogW(HANDLE h, DWORD f, DWORD o, void *b, DWORD n, DWORD *r, DWORD *m)
{
    (void)h; (void)f; (void)o; (void)b; (void)n;
    if (r) *r = 0;
    if (m) *m = 0;
    set_err(ERROR_HANDLE_EOF);
    return FALSE;
}
static BOOL WINAPI GetNumberOfEventLogRecords(HANDLE h, DWORD *n) { (void)h; if (n) *n = 0; return TRUE; }
static BOOL WINAPI ClearEventLogW(HANDLE h, const wchar *b) { (void)h; (void)b; return TRUE; }
static HANDLE WINAPI OpenSCManagerW(const wchar *m, const wchar *d, DWORD a) { (void)m; (void)d; (void)a; return (HANDLE)0x5C30; }
static HANDLE WINAPI OpenSCManagerA(const char *m, const char *d, DWORD a) { (void)m; (void)d; (void)a; return (HANDLE)0x5C30; }
static HANDLE WINAPI OpenServiceW(HANDLE scm, const wchar *n, DWORD a) { (void)scm; (void)n; (void)a; set_err(ERROR_SERVICE_DOES_NOT_EXIST); return NULL; }
static HANDLE WINAPI OpenServiceA(HANDLE scm, const char *n, DWORD a) { (void)scm; (void)n; (void)a; set_err(ERROR_SERVICE_DOES_NOT_EXIST); return NULL; }
static BOOL WINAPI CloseServiceHandle(HANDLE h) { (void)h; return TRUE; }
static BOOL WINAPI StartServiceCtrlDispatcherW(const void *t) { (void)t; set_err(ERROR_FAILED_SERVICE_CONTROLLER_CONNECT); return FALSE; }
static BOOL WINAPI StartServiceCtrlDispatcherA(const void *t) { (void)t; set_err(ERROR_FAILED_SERVICE_CONTROLLER_CONNECT); return FALSE; }
static HANDLE WINAPI RegisterServiceCtrlHandlerExW(const wchar *n, void *f, void *c) { (void)n; (void)f; (void)c; set_err(1083); return NULL; }
static HANDLE WINAPI RegisterServiceCtrlHandlerW(const wchar *n, void *f) { (void)n; (void)f; set_err(1083); return NULL; }

#define E(n) { #n, (void *)n }
static const export_t advapi32_exports[] = {
    E(RegCloseKey), E(RegConnectRegistryA), E(RegConnectRegistryW), E(RegCreateKeyA), E(RegCreateKeyExA), E(RegCreateKeyExW),
    E(RegCreateKeyW), E(RegDeleteKeyA), E(RegDeleteKeyExA), E(RegDeleteKeyExW), E(RegDeleteKeyValueA), E(RegDeleteKeyValueW),
    E(RegDeleteKeyW), E(RegDeleteTreeA), E(RegDeleteTreeW), E(RegDeleteValueA), E(RegDeleteValueW),
    E(RegDisablePredefinedCache), E(RegDisablePredefinedCacheEx), E(RegEnumKeyA), E(RegEnumKeyExA), E(RegEnumKeyExW),
    E(RegEnumKeyW), E(RegEnumValueA), E(RegEnumValueW), E(RegFlushKey), E(RegGetKeySecurity), E(RegGetValueA),
    E(RegGetValueW), E(RegLoadKeyA), E(RegLoadKeyW), E(RegLoadMUIStringW), E(RegNotifyChangeKeyValue), E(RegOpenCurrentUser),
    E(RegOpenKeyA), E(RegOpenKeyExA), E(RegOpenKeyExW), E(RegOpenKeyW), E(RegOpenUserClassesRoot), E(RegOverridePredefKey),
    E(RegQueryInfoKeyA), E(RegQueryInfoKeyW), E(RegQueryValueA), E(RegQueryValueExA), E(RegQueryValueExW), E(RegQueryValueW),
    E(RegRestoreKeyW), E(RegSaveKeyW), E(RegSetKeySecurity), E(RegSetKeyValueA), E(RegSetKeyValueW), E(RegSetValueA),
    E(RegSetValueExA), E(RegSetValueExW), E(RegSetValueW), E(RegUnLoadKeyW),
    { "SHDeleteKeyW", (void *)SHDeleteKeyW },
    E(GetUserNameA), E(GetUserNameW), E(OpenProcessToken), E(OpenThreadToken), E(GetTokenInformation), E(SetTokenInformation),
    E(DuplicateToken), E(DuplicateTokenEx), E(ImpersonateSelf), E(RevertToSelf), E(SetThreadToken), E(AdjustTokenPrivileges),
    E(LookupPrivilegeValueA), E(LookupPrivilegeValueW), E(LookupPrivilegeNameA), E(LookupPrivilegeNameW), E(PrivilegeCheck),
    E(LookupAccountSidA), E(LookupAccountSidW), E(LookupAccountNameA), E(LookupAccountNameW), E(ConvertSidToStringSidA),
    E(ConvertSidToStringSidW), E(ConvertStringSidToSidA), E(ConvertStringSidToSidW), E(IsValidSid), E(GetLengthSid),
    E(EqualSid), E(CopySid), E(GetSidLengthRequired), E(InitializeSid), E(GetSidSubAuthority), E(GetSidSubAuthorityCount),
    E(GetSidIdentifierAuthority), E(AllocateAndInitializeSid), E(FreeSid), E(CreateWellKnownSid), E(IsWellKnownSid),
    E(CheckTokenMembership), E(InitializeSecurityDescriptor), E(SetSecurityDescriptorDacl), E(SetSecurityDescriptorOwner),
    E(SetSecurityDescriptorGroup), E(IsValidSecurityDescriptor), E(InitializeAcl), E(AddAccessAllowedAce), E(AddAccessAllowedAceEx),
    E(ConvertStringSecurityDescriptorToSecurityDescriptorA), E(ConvertStringSecurityDescriptorToSecurityDescriptorW),
    E(SystemFunction036), E(SystemFunction040), E(SystemFunction041), E(CryptAcquireContextA), E(CryptAcquireContextW),
    E(CryptReleaseContext), E(CryptGenRandom), E(IsTextUnicode),
    E(RegisterEventSourceA), E(RegisterEventSourceW), E(DeregisterEventSource), E(ReportEventA), E(ReportEventW),
    E(OpenEventLogA), E(OpenEventLogW), E(CloseEventLog), E(ReadEventLogW), E(GetNumberOfEventLogRecords),
    { "ClearEventLogW", (void *)ClearEventLogW },
    E(OpenSCManagerA), E(OpenSCManagerW), E(OpenServiceA), E(OpenServiceW), E(CloseServiceHandle),
    E(StartServiceCtrlDispatcherA), E(StartServiceCtrlDispatcherW), E(RegisterServiceCtrlHandlerExW), E(RegisterServiceCtrlHandlerW),
    { NULL, NULL }
};
USER_DLL(advapi32, "advapi32.dll", advapi32_exports);
/* kernel32 has the registry functions too (Windows 7+: api-ms-win-core-registry-*, kernelbase) */
static const export_t kbase_exports[] = {
    E(RegCloseKey), E(RegCreateKeyExA), E(RegCreateKeyExW), E(RegDeleteKeyExA), E(RegDeleteKeyExW), E(RegDeleteTreeA),
    E(RegDeleteTreeW), E(RegDeleteValueA), E(RegDeleteValueW), E(RegEnumKeyExA), E(RegEnumKeyExW), E(RegEnumValueA),
    E(RegEnumValueW), E(RegFlushKey), E(RegGetValueA), E(RegGetValueW), E(RegLoadMUIStringW), E(RegNotifyChangeKeyValue),
    E(RegOpenCurrentUser), E(RegOpenKeyExA), E(RegOpenKeyExW), E(RegQueryInfoKeyA), E(RegQueryInfoKeyW), E(RegQueryValueExA),
    E(RegQueryValueExW), E(RegSetValueExA), E(RegSetValueExW), E(RegSetKeyValueW), E(RegDeleteKeyValueW),
    E(GetUserNameW), E(OpenProcessToken), E(OpenThreadToken), E(GetTokenInformation), E(CheckTokenMembership),
    E(AllocateAndInitializeSid), E(FreeSid), E(EqualSid), E(GetLengthSid), E(IsValidSid), E(CopySid), E(CreateWellKnownSid),
    E(AdjustTokenPrivileges), E(InitializeSecurityDescriptor), E(SetSecurityDescriptorDacl),
    { NULL, NULL }
};
USER_DLL(kbase_reg, "kernel32.dll", kbase_exports);
USER_DLL(cryptbase, "cryptbase.dll", advapi32_exports);
