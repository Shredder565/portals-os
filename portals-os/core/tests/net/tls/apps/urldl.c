/*
 * urldl.c - URLDownloadToFileW (mingw-w64, -lurlmon) with an IBindStatusCallback
 * that counts OnProgress calls, then the file's size and CRC-32.
 *   urldl URL FILE EXPECTED_CRC_HEX
 * Prints "RESULT urldl OK bytes=N crc=X progress=K" or "RESULT urldl FAIL hr=0x...".
 */
#define COBJMACROS
#include <windows.h>
#include <urlmon.h>
#include <stdio.h>
#include <stdlib.h>

static int progress_calls, started, stopped;
static HRESULT STDMETHODCALLTYPE qi(IBindStatusCallback *s, REFIID r, void **o) { (void)r; *o = s; return S_OK; }
static ULONG STDMETHODCALLTYPE addref(IBindStatusCallback *s) { (void)s; return 1; }
static ULONG STDMETHODCALLTYPE release(IBindStatusCallback *s) { (void)s; return 1; }
static HRESULT STDMETHODCALLTYPE on_start(IBindStatusCallback *s, DWORD r, IBinding *b) { (void)s; (void)r; (void)b; started++; return S_OK; }
static HRESULT STDMETHODCALLTYPE get_prio(IBindStatusCallback *s, LONG *p) { (void)s; *p = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE low_res(IBindStatusCallback *s, DWORD r) { (void)s; (void)r; return S_OK; }
static HRESULT STDMETHODCALLTYPE on_progress(IBindStatusCallback *s, ULONG p, ULONG m, ULONG st, LPCWSTR t) { (void)s; (void)p; (void)m; (void)st; (void)t; progress_calls++; return S_OK; }
static HRESULT STDMETHODCALLTYPE on_stop(IBindStatusCallback *s, HRESULT hr, LPCWSTR e) { (void)s; (void)hr; (void)e; stopped++; return S_OK; }
static HRESULT STDMETHODCALLTYPE bind_info(IBindStatusCallback *s, DWORD *f, BINDINFO *b) { (void)s; (void)f; (void)b; return S_OK; }
static HRESULT STDMETHODCALLTYPE on_data(IBindStatusCallback *s, DWORD f, DWORD n, FORMATETC *fe, STGMEDIUM *sm) { (void)s; (void)f; (void)n; (void)fe; (void)sm; return S_OK; }
static HRESULT STDMETHODCALLTYPE on_obj(IBindStatusCallback *s, REFIID r, IUnknown *u) { (void)s; (void)r; (void)u; return S_OK; }
static IBindStatusCallbackVtbl vt = { qi, addref, release, on_start, get_prio, low_res, on_progress, on_stop, bind_info, on_data, on_obj };
static IBindStatusCallback cbobj = { &vt };

int wmain(int argc, wchar_t **argv)
{
    if (argc < 4) { printf("usage: urldl URL FILE CRC\n"); return 2; }
    HRESULT hr = URLDownloadToFileW(NULL, argv[1], argv[2], 0, &cbobj);
    if (hr != S_OK) { printf("RESULT urldl FAIL hr=0x%08lx started=%d stopped=%d\n", (unsigned long)hr, started, stopped); return 1; }
    FILE *f = _wfopen(argv[2], L"rb");
    if (!f) { printf("RESULT urldl FAIL no file\n"); return 1; }
    unsigned long crc = 0xFFFFFFFFul, n = 0;
    int c;
    while ((c = fgetc(f)) != EOF) { crc ^= (unsigned)c; for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320ul & (0ul - (crc & 1))); n++; }
    fclose(f);
    crc = ~crc & 0xFFFFFFFFul;
    unsigned long want = wcstoul(argv[3], NULL, 16);
    printf("RESULT urldl %s bytes=%lu crc=%08lx progress=%d started=%d stopped=%d\n", crc == want ? "OK" : "FAIL", n, crc, progress_calls, started, stopped);
    return crc == want ? 0 : 3;
}
