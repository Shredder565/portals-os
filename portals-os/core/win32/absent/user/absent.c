/*
 * absent.c - DLLs of Windows for things that Portals does not have. Programs import them although they can do without
 * (Qt links DirectWrite, Direct3D 12 and the ICU converters, for instance), so they are there and every function answers
 * with the error Windows would give where the feature is missing. Nothing here pretends to have worked.
 *
 *   d3d12.dll           no adapter: DXGI_ERROR_UNSUPPORTED
 *   d3dcompiler_47.dll  no HLSL compiler: E_NOTIMPL
 *   icuuc.dll, icu.dll  the converters: none is available (U_FILE_ACCESS_ERROR); UTF-8, UTF-16 and code pages are in kernel32
 *   authz.dll, mpr.dll, mscms.dll, mf.dll: no central access checks, network drives, colour profiles, cameras
 *   avrt.dll            thread priorities for media: accepted by name, without an effect on the scheduler
 */
#include "../../../src/user/user.h"
typedef int HR;
static void err(u32 e) { TEB_LAST_ERROR(teb()) = e; }
#define E(n) { #n, (void *)n }
#define S(n, f) { n, (void *)f }
static int WINAPI no(void) { err(50); return 0; }          /* FALSE or NULL, ERROR_NOT_SUPPORTED */
static HR WINAPI notimpl(void) { return (HR)0x80004001; }


static HR WINAPI D3D12CreateDevice(void *ad, u32 level, const void *iid, void **o) { (void)ad; (void)level; (void)iid; if (o) *o = NULL; return (HR)0x887A0004; }
static HR WINAPI D3D12GetDebugInterface(const void *iid, void **o) { (void)iid; if (o) *o = NULL; return (HR)0x887A002D; }          /* DXGI_ERROR_SDK_COMPONENT_MISSING */
static const export_t d3d12[] = { E(D3D12CreateDevice), E(D3D12GetDebugInterface), S("D3D12SerializeRootSignature", notimpl), S("D3D12SerializeVersionedRootSignature", notimpl), S("D3D12CreateRootSignatureDeserializer", notimpl),
    S("D3D12CreateVersionedRootSignatureDeserializer", notimpl), S("D3D12EnableExperimentalFeatures", notimpl), S("D3D12GetInterface", notimpl), { NULL, NULL } };
USER_DLL(d3d12, "d3d12.dll", d3d12);
const char *absent_ordinal_name(const char *dll, u16 o);
const char *absent_ordinal_name(const char *dll, u16 o) { return stricmp_(dll, "d3d12.dll") ? NULL : o == 101 ? "D3D12CreateDevice" : o == 102 ? "D3D12GetDebugInterface" : NULL; }
static const export_t d3dc[] = { S("D3DCompile", notimpl), S("D3DCompile2", notimpl), S("D3DCompileFromFile", notimpl), S("D3DPreprocess", notimpl), S("D3DReflect", notimpl), S("D3DDisassemble", notimpl), S("D3DCreateBlob", notimpl),
    S("D3DGetBlobPart", notimpl), S("D3DStripShader", notimpl), S("D3DCreateLinker", notimpl), S("D3DLoadModule", notimpl), S("D3DReadFileToBlob", notimpl), { NULL, NULL } };
USER_DLL(d3dc47, "d3dcompiler_47.dll", d3dc);

/* ICU: UErrorCode is the last argument */
static void *ucnv_open(const char *n, int *e) { (void)n; if (e && *e <= 0) *e = 4; return NULL; }        /* U_FILE_ACCESS_ERROR */
static int ucnv_count(void) { return 0; }
static const char *ucnv_none(void) { return NULL; }
static void ucnv_nop(void) { }
static const export_t icu[] = { E(ucnv_open), S("ucnv_close", ucnv_nop), S("ucnv_countAvailable", ucnv_count), S("ucnv_getAvailableName", ucnv_none), S("ucnv_getStandardName", ucnv_none), S("ucnv_getName", ucnv_none),
    S("ucnv_getMaxCharSize", ucnv_count), S("ucnv_reset", ucnv_nop), S("ucnv_fromUnicode", ucnv_nop), S("ucnv_toUnicode", ucnv_nop), S("ucnv_fromUCountPending", ucnv_count), S("ucnv_toUCountPending", ucnv_count),
    S("ucnv_setFromUCallBack", ucnv_nop), S("ucnv_setToUCallBack", ucnv_nop), S("ucnv_getFromUCallBack", ucnv_nop), S("ucnv_getToUCallBack", ucnv_nop), S("ucnv_cbFromUWriteUChars", ucnv_nop), S("ucnv_cbToUWriteUChars", ucnv_nop),
    S("UCNV_FROM_U_CALLBACK_SUBSTITUTE", ucnv_nop), S("UCNV_TO_U_CALLBACK_SUBSTITUTE", ucnv_nop), S("UCNV_FROM_U_CALLBACK_STOP", ucnv_nop), S("UCNV_TO_U_CALLBACK_STOP", ucnv_nop), { NULL, NULL } };
USER_DLL(icuuc, "icuuc.dll", icu);
USER_DLL(icu1, "icu.dll", icu);

static const export_t authz[] = { S("AuthzInitializeResourceManager", no), S("AuthzFreeResourceManager", no), S("AuthzInitializeContextFromSid", no), S("AuthzInitializeContextFromToken", no), S("AuthzFreeContext", no), S("AuthzAccessCheck", no), { NULL, NULL } };
USER_DLL(authz, "authz.dll", authz);
static u32 WINAPI no_net(void) { return 2250; }            /* ERROR_NOT_CONNECTED: no drive letter belongs to a network share */
static u32 WINAPI WNetOpenEnumW(u32 a, u32 b, u32 c, void *d, void **h) { (void)a; (void)b; (void)c; (void)d; if (h) *h = NULL; return 1222; }       /* ERROR_NO_NETWORK */
static const export_t mpr[] = { S("WNetGetUniversalNameW", no_net), S("WNetGetUniversalNameA", no_net), S("WNetGetConnectionW", no_net), S("WNetGetConnectionA", no_net), E(WNetOpenEnumW), S("WNetOpenEnumA", WNetOpenEnumW),
    S("WNetAddConnection2W", no_net), S("WNetCancelConnection2W", no_net), S("WNetGetLastErrorW", no_net), { NULL, NULL } };
USER_DLL(mpr, "mpr.dll", mpr);
static const export_t mscms[] = { S("OpenColorProfileW", no), S("OpenColorProfileA", no), S("CloseColorProfile", no), S("GetColorProfileFromHandle", no), S("WcsCreateIccProfile", no), S("GetColorDirectoryW", no), S("CreateMultiProfileTransform", no), { NULL, NULL } };
USER_DLL(mscms, "mscms.dll", mscms);
static HR WINAPI MFEnumDeviceSources(void *at, void ***l, u32 *n) { (void)at; if (l) *l = NULL; if (n) *n = 0; return 0; }           /* cameras and microphones: none */
static const export_t mfdll[] = { E(MFEnumDeviceSources), S("MFCreateMediaSession", notimpl), S("MFCreateTopology", notimpl), { NULL, NULL } };
USER_DLL(mfdll, "mf.dll", mfdll);

/* signatures of files: nobody checks them here, so no file has one */
static s32 WINAPI WinVerifyTrust(khandle h, const void *action, void *data) { (void)h; (void)action; (void)data; err(0x800B0100u); return (s32)0x800B0100u; }      /* TRUST_E_NOSIGNATURE */
static const export_t trust[] = { E(WinVerifyTrust), S("WinVerifyTrustEx", WinVerifyTrust), S("WTHelperProvDataFromStateData", no), S("WTHelperGetProvSignerFromChain", no), S("WTHelperGetProvCertFromChain", no), { NULL, NULL } };
USER_DLL(wintrust, "wintrust.dll", trust);
/* sensapi: is there a network? */
static int WINAPI IsNetworkAlive(u32 *f) { u32 st = 0; int (WINAPI *g)(u32 *, u32) = (int (WINAPI *)(u32 *, u32))find_export(find_dll("wininet.dll"), "InternetGetConnectedState"); const int r = g ? g(&st, 0) : 0; if (f) *f = r ? 1 : 0; err(0); return r; }
static const export_t sens[] = { E(IsNetworkAlive), S("IsDestinationReachableA", no), S("IsDestinationReachableW", no), { NULL, NULL } };
USER_DLL(sensapi, "sensapi.dll", sens);
static u32 WINAPI WNetEnumResourceW(void *h, u32 *n, void *b, u32 *z) { (void)h; (void)b; (void)z; if (n) *n = 0; return 1222; }
static u32 WINAPI WNetCloseEnum(void *h) { (void)h; return 0; }
static const export_t mpr2[] = { E(WNetEnumResourceW), S("WNetEnumResourceA", WNetEnumResourceW), E(WNetCloseEnum), { NULL, NULL } };
USER_DLL(mpr2, "mpr.dll", mpr2);
/* sfc: Windows' own files, protected against setup programs. The rights of the files do that here. */
static int WINAPI SfcIsFileProtected(void *rpc, const wchar *f) { (void)rpc; (void)f; return 0; }
static const export_t sfc[] = { E(SfcIsFileProtected), S("SfcIsKeyProtected", no), { NULL, NULL } };
USER_DLL(sfc, "sfc.dll", sfc);
