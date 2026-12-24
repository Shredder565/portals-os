/* shc.exe - test-build tool: HLSL or shader assembly -> bytecode through d3dcompiler_47.dll (Wine's on the build host). Never shipped. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct ID3DBlob ID3DBlob;
typedef struct { HRESULT (WINAPI *QueryInterface)(ID3DBlob*, REFIID, void**); ULONG (WINAPI *AddRef)(ID3DBlob*); ULONG (WINAPI *Release)(ID3DBlob*);
                 void *(WINAPI *GetBufferPointer)(ID3DBlob*); SIZE_T (WINAPI *GetBufferSize)(ID3DBlob*); } ID3DBlobVtbl;
struct ID3DBlob { const ID3DBlobVtbl *v; };
int main(int argc, char **argv)
{
    if (argc < 6) { fprintf(stderr, "usage: shc hlsl|asm PROFILE ENTRY IN OUT\n"); return 2; }
    HMODULE m = LoadLibraryA("d3dcompiler_47.dll");
    if (!m) { fprintf(stderr, "no d3dcompiler_47.dll\n"); return 3; }
    FILE *f = fopen(argv[4], "rb"); if (!f) { perror(argv[4]); return 2; }
    static char src[1 << 20]; size_t n = fread(src, 1, sizeof src - 1, f); fclose(f);
    ID3DBlob *code = NULL, *err = NULL; HRESULT hr;
    if (!strcmp(argv[1], "asm")) {
        HRESULT (WINAPI *as)(const void*, SIZE_T, const char*, const void*, void*, UINT, ID3DBlob**, ID3DBlob**) = (void *)GetProcAddress(m, "D3DAssemble");
        hr = as(src, n, argv[4], NULL, NULL, 0, &code, &err);
    } else {
        HRESULT (WINAPI *cc)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**) = (void *)GetProcAddress(m, "D3DCompile");
        hr = cc(src, n, argv[4], NULL, NULL, argv[3], argv[2], 0, 0, &code, &err);
    }
    if (err) fprintf(stderr, "%.*s\n", (int)err->v->GetBufferSize(err), (char *)err->v->GetBufferPointer(err));
    if (FAILED(hr) || !code) { fprintf(stderr, "shc: %s failed: 0x%08lx\n", argv[4], (unsigned long)hr); return 1; }
    f = fopen(argv[5], "wb"); fwrite(code->v->GetBufferPointer(code), 1, code->v->GetBufferSize(code), f); fclose(f);
    return 0;
}
