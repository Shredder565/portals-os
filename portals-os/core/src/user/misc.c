/*
 * misc.c - smaller families programs ask for: volume information by handle,
 * NUMA (one node), application policies (AppModel), memory hints; event tracing
 * (accepted, not recorded), the credential manager (empty), CryptoAPI
 * 1.0 beyond random numbers (not there, and it says so).
 */
#include "user.h"
#include "files.h"
#include "kio.h"
typedef int BOOL;
typedef u32 DWORD;
typedef khandle HANDLE;
static BOOL fail(DWORD e) { TEB_LAST_ERROR(teb()) = e; return 0; }
static void *k32(const char *n) { return find_export(find_dll("kernel32.dll"), n); }

static BOOL WINAPI GetVolumeInformationByHandleW(HANDLE h, wchar *name, DWORD nn, DWORD *ser, DWORD *maxc, DWORD *fl, wchar *fs, DWORD nfs)
{
    wchar p[1024];
    DWORD n = k32f_GetFinalPathNameByHandleW(h, p, 1024, 0);
    if (!n || n >= 1024) return 0;
    wchar *d = p;
    if (p[0] == '\\' && p[2] == '?') d = p + 4;            /* \\?\C:\... */
    wchar root[4] = { d[0], ':', '\\', 0 };
    return k32f_GetVolumeInformationW(root, name, nn, ser, maxc, fl, fs, nfs);
}
/* NUMA: one node */
static u64 all_cpus(void) { u64 n = sys_proc_info(0); return n >= 64 ? ~0ull : (1ull << n) - 1; }
static BOOL WINAPI GetNumaNodeProcessorMask(u8 node, u64 *m) { if (node) return fail(87); *m = all_cpus(); return 1; }
typedef struct { uptr mask; u16 group, reserved[3]; } GROUP_AFFINITY;
static GROUP_AFFINITY all_affinity(void) { return (GROUP_AFFINITY){ .mask = (uptr)all_cpus() }; }
static BOOL WINAPI GetNumaNodeProcessorMaskEx(u16 node, GROUP_AFFINITY *ga) { if (node) return fail(87); *ga = all_affinity(); return 1; }
static BOOL WINAPI GetNumaProcessorNode(u8 cpu, u8 *node) { *node = cpu < sys_proc_info(0) ? 0 : 0xFF; return 1; }
static BOOL WINAPI GetNumaProcessorNodeEx(void *pn, u16 *node) { (void)pn; *node = 0; return 1; }
static BOOL WINAPI GetNumaAvailableMemoryNode(u8 node, u64 *b) { if (node) return fail(87); *b = sys_proc_info(3) * 4096; return 1; }
static BOOL WINAPI SetThreadGroupAffinity(HANDLE t, const GROUP_AFFINITY *ga, GROUP_AFFINITY *old)
{
    if (!ga || ga->group) return fail(87);
    uptr r = ((uptr (WINAPI *)(HANDLE, uptr))k32("SetThreadAffinityMask"))(t, ga->mask);
    if (!r) return 0;
    if (old) { *old = all_affinity(); old->mask = r; }
    return 1;
}
static BOOL WINAPI GetThreadGroupAffinity(HANDLE t, GROUP_AFFINITY *ga) { (void)t; *ga = all_affinity(); return 1; }
/* memory hints: nothing is lost by not following them */
static BOOL WINAPI PrefetchVirtualMemory(HANDLE p, uptr n, void *r, DWORD f) { (void)p; (void)n; (void)r; (void)f; return 1; }
static DWORD WINAPI DiscardVirtualMemory(void *a, uptr n) { return ((void *(WINAPI *)(void *, uptr, DWORD, DWORD))k32("VirtualAlloc"))(a, n, 0x80000, 4) ? 0 : TEB_LAST_ERROR(teb()); }     /* MEM_RESET */
static DWORD WINAPI OfferVirtualMemory(void *a, uptr n, DWORD pr) { (void)pr; return DiscardVirtualMemory(a, n); }
static DWORD WINAPI ReclaimVirtualMemory(void *a, uptr n) { (void)a; (void)n; return 0; }
static HANDLE WINAPI CreateFileMappingFromApp(HANDLE f, void *sa, u32 prot, u64 size, const wchar *n) { return ((HANDLE (WINAPI *)(HANDLE, void *, DWORD, DWORD, DWORD, const wchar *))k32("CreateFileMappingW"))(f, sa, prot, (DWORD)(size >> 32), (DWORD)size, n); }
static void *WINAPI MapViewOfFileFromApp(HANDLE m, u32 acc, u64 off, uptr size) { return ((void *(WINAPI *)(HANDLE, DWORD, DWORD, DWORD, uptr))k32("MapViewOfFile"))(m, acc, (DWORD)(off >> 32), (DWORD)off, size); }
static BOOL WINAPI GetProcessMitigationPolicy(HANDLE p, int pol, void *b, uptr n) { (void)p; (void)pol; if (!b || !n) return fail(87); memset(b, 0, n); if (pol == 0) *(u32 *)b = 3; return 1; }    /* DEP is on, for good */
/* AppModel: a plain desktop program */
static s32 WINAPI policy0(DWORD *v) { *v = 0; return 0; }
static s32 WINAPI AppPolicyGetWindowingModel(HANDLE t, DWORD *v) { (void)t; *v = 2; return 0; }         /* ClassicDesktop */
static s32 WINAPI AppPolicyGet(HANDLE t, DWORD *v) { (void)t; return policy0(v); }                      /* ExitProcess, no developer diagnostics, MTA not created */
static s32 WINAPI GetCurrentPackage(DWORD *n, void *b) { (void)n; (void)b; return 15700; }                /* APPMODEL_ERROR_NO_PACKAGE */
static s32 WINAPI GetCurrentPackageInfo(DWORD f, DWORD *n, void *b, DWORD *c) { (void)f; (void)n; (void)b; (void)c; return 15700; }
static BOOL WINAPI Module32First(HANDLE s, void *e)
{
    u8 w[1080];
    *(u32 *)w = 1080;
    if (!((BOOL (WINAPI *)(HANDLE, void *))k32("Module32FirstW"))(s, w)) return 0;
    u8 *o = e;                                            /* MODULEENTRY32: the numbers, then char[256], char[260] */
    memcpy(o + 4, w + 4, 44);
    wchar *a = (wchar *)(w + 48), *b = a + 256;
    o[48 + utf16_to_utf8(a, wcslen(a), (char *)o + 48, 255)] = 0;
    o[48 + 256 + utf16_to_utf8(b, wcslen(b), (char *)o + 48 + 256, 259)] = 0;
    return 1;
}
static BOOL WINAPI Module32Next(HANDLE s, void *e) { (void)s; (void)e; return fail(18); }
/* AVX state (KUSER_SHARED_DATA.XState, filled by the kernel from what it saves) */
static u64 WINAPI GetEnabledXStateFeatures(void) { u64 m = *(volatile u64 *)(0x7FFE0000 + 0x3D8); return m ? m : 3; }
static u8 WINAPI RtlAreLongPathsEnabled(void) { return 1; }
static const export_t misc_k32[] = {
#define E(f) { #f, (void *)f }
    E(GetVolumeInformationByHandleW), E(GetNumaNodeProcessorMask), E(GetNumaNodeProcessorMaskEx), E(GetNumaProcessorNode), E(GetNumaProcessorNodeEx),
    E(GetNumaAvailableMemoryNode), E(SetThreadGroupAffinity), E(GetThreadGroupAffinity), E(PrefetchVirtualMemory), E(DiscardVirtualMemory),
    E(OfferVirtualMemory), E(ReclaimVirtualMemory), E(CreateFileMappingFromApp), E(MapViewOfFileFromApp), E(GetProcessMitigationPolicy),
    E(AppPolicyGetWindowingModel), { "AppPolicyGetProcessTerminationMethod", (void *)AppPolicyGet }, { "AppPolicyGetShowDeveloperDiagnostic", (void *)AppPolicyGet },
    { "AppPolicyGetThreadInitializationType", (void *)AppPolicyGet }, E(GetCurrentPackage), E(GetCurrentPackageInfo),
    { "GetCurrentPackageFullName", (void *)GetCurrentPackage }, { "GetCurrentPackageFamilyName", (void *)GetCurrentPackage }, { "GetCurrentPackageId", (void *)GetCurrentPackage },
    { "GetCurrentPackagePath", (void *)GetCurrentPackage }, { "GetCurrentApplicationUserModelId", (void *)GetCurrentPackage },
    E(Module32First), E(Module32Next), E(GetEnabledXStateFeatures),
    { NULL, NULL }
};
USER_DLL(misc_k32, "kernel32.dll", misc_k32);
static const export_t misc_nt[] = { E(RtlAreLongPathsEnabled), { NULL, NULL } };
USER_DLL(misc_nt, "ntdll.dll", misc_nt);

/* ---- advapi32 ---- */
/* event tracing: providers register, nobody listens */
static DWORD WINAPI EventRegister(const void *id, void *cb, void *ctx, u64 *h) { (void)id; (void)cb; (void)ctx; if (!h) return 87; *h = 1; return 0; }
static DWORD WINAPI EventUnregister(u64 h) { (void)h; return 0; }
static DWORD WINAPI ok0(void) { return 0; }
static u8 WINAPI no0(void) { return 0; }
/* the credential manager has nothing stored */
static BOOL WINAPI CredReadW(const wchar *t, DWORD ty, DWORD f, void **c) { (void)t; (void)ty; (void)f; if (c) *c = NULL; return fail(1168); }
static BOOL WINAPI CredWriteW(void *c, DWORD f) { (void)c; (void)f; return fail(50); }
static BOOL WINAPI CredDeleteW(const wchar *t, DWORD ty, DWORD f) { (void)t; (void)ty; (void)f; return fail(1168); }
static BOOL WINAPI CredEnumerateW(const wchar *t, DWORD f, DWORD *n, void **c) { (void)t; (void)f; if (n) *n = 0; if (c) *c = NULL; return fail(1168); }
static void WINAPI CredFree(void *p) { (void)p; }
static BOOL WINAPI crypt_no(void) { return fail(0x80090029u); }                                           /* NTE_NOT_SUPPORTED */
static BOOL WINAPI CryptEnumProvidersW(DWORD i, DWORD *r, DWORD f, DWORD *t, wchar *n, DWORD *l) { (void)i; (void)r; (void)f; (void)t; (void)n; (void)l; return fail(259); }
static DWORD WINAPI LsaNtStatusToWinError(u32 st) { return kio_status_error(st); }
static s32 WINAPI RegOpenKeyTransactedW(void *h, const wchar *s, DWORD o, DWORD sam, void **out, HANDLE t, void *x) { (void)t; (void)x; return ((s32 (WINAPI *)(void *, const wchar *, DWORD, DWORD, void **))find_export(find_dll("advapi32.dll"), "RegOpenKeyExW"))(h, s, o, sam, out); }
static s32 WINAPI RegCreateKeyTransactedW(void *h, const wchar *s, DWORD r, wchar *c, DWORD o, DWORD sam, void *sa, void **out, DWORD *disp, HANDLE t, void *x)
{
    (void)t; (void)x;                                     /* no transactions: it happens at once */
    return ((s32 (WINAPI *)(void *, const wchar *, DWORD, wchar *, DWORD, DWORD, void *, void **, DWORD *))find_export(find_dll("advapi32.dll"), "RegCreateKeyExW"))(h, s, r, c, o, sam, sa, out, disp);
}
static s32 WINAPI RegQueryReflectionKey(void *h, BOOL *off) { (void)h; *off = 1; return 0; }
static const export_t misc_adv[] = {
    E(EventRegister), E(EventUnregister), { "EventWrite", (void *)ok0 }, { "EventWriteTransfer", (void *)ok0 }, { "EventWriteEx", (void *)ok0 }, { "EventWriteString", (void *)ok0 },
    { "EventSetInformation", (void *)ok0 }, { "EventActivityIdControl", (void *)ok0 }, { "EventEnabled", (void *)no0 }, { "EventProviderEnabled", (void *)no0 },
    E(CredReadW), E(CredWriteW), E(CredDeleteW), E(CredEnumerateW), E(CredFree), { "CryptCreateHash", (void *)crypt_no }, { "CryptHashData", (void *)crypt_no },
    { "CryptGetHashParam", (void *)crypt_no }, { "CryptDecrypt", (void *)crypt_no }, { "CryptEncrypt", (void *)crypt_no }, { "CryptDestroyHash", (void *)crypt_no },
    { "CryptDestroyKey", (void *)crypt_no }, { "CryptExportKey", (void *)crypt_no }, { "CryptImportKey", (void *)crypt_no }, { "CryptGetProvParam", (void *)crypt_no },
    { "CryptGetUserKey", (void *)crypt_no }, { "CryptSetHashParam", (void *)crypt_no }, { "CryptSignHashW", (void *)crypt_no }, { "CryptDeriveKey", (void *)crypt_no }, { "CryptGenKey", (void *)crypt_no }, E(CryptEnumProvidersW),
    E(LsaNtStatusToWinError), E(RegOpenKeyTransactedW), E(RegCreateKeyTransactedW), { "RegDisableReflectionKey", (void *)ok0 }, { "RegEnableReflectionKey", (void *)ok0 }, E(RegQueryReflectionKey),
    { NULL, NULL }
};
USER_DLL(misc_adv, "advapi32.dll", misc_adv);
static DWORD WINAPI NetGetDCName(const wchar *s, const wchar *d, void **o) { (void)s; (void)d; if (o) *o = NULL; return 2453; }    /* no domain controller */
static const export_t misc_net[] = { E(NetGetDCName), { "NetGetAnyDCName", (void *)NetGetDCName }, { NULL, NULL } };
USER_DLL(misc_net, "netapi32.dll", misc_net);
static BOOL WINAPI PathIsNetworkPathW(const wchar *p) { return p && p[0] == '\\' && p[1] == '\\' && p[2] != '?' && p[2] != '.'; }
static BOOL WINAPI PathIsNetworkPathA(const char *p) { return p && p[0] == '\\' && p[1] == '\\' && p[2] != '?' && p[2] != '.'; }
static const export_t misc_shl[] = { E(PathIsNetworkPathW), E(PathIsNetworkPathA), { NULL, NULL } };
USER_DLL(misc_shl, "shlwapi.dll", misc_shl);
