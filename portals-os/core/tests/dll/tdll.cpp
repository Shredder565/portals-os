/* tdll.dll - the milestone 4 test DLL (C++, mingw-w64): exports by name and
 * by ordinal only (tdll.def), a DllMain that counts process and thread
 * attach/detach, a native TLS variable (the .tls section, like MSVC's
 * __declspec(thread)) and C++ exceptions thrown here and caught by the EXE. */
#include <windows.h>
#include <stdio.h>
#include <stdexcept>

static volatile LONG n_pattach, n_pdetach, n_tattach, n_tdetach;
static int static_load = -1;

/* Native TLS: a variable in the image's .tls section; every thread gets its
 * own copy (initialised to 100), found through TEB.ThreadLocalStoragePointer
 * [_tls_index] exactly as the code MSVC generates for __declspec(thread). */
extern "C" char _tls_start;
extern "C" unsigned int _tls_index;
__attribute__((section(".tls$BBB"))) int tls_value = 100;
static int *tls_ptr(void)
{
    char **arr = 
#ifdef _WIN64
        (char **)__readgsqword(0x58);
#else
        (char **)__readfsdword(0x2C);
#endif
    return (int *)(arr[_tls_index] + ((char *)&tls_value - &_tls_start));
}

extern "C" {
int tdll_data = 1234;
int tdll_add(int a, int b) { return a + b; }
void tdll_counts(int *c) { c[0] = n_pattach; c[1] = n_pdetach; c[2] = n_tattach; c[3] = n_tdetach; }
int tdll_tls_get(void) { return *tls_ptr(); }
void tdll_tls_set(int v) { *tls_ptr() = v; }
int tdll_static_load(void) { return static_load; }
int tdll_secret(void) { return 777; }
void tdll_throw(int kind)
{
    if (kind == 1) throw std::runtime_error("thrown in tdll");
    throw 42;
}
/* a hardware exception inside the DLL, caught by the EXE's __try1/__except1 or C++ catch(...) */
int tdll_fault(volatile int *p) { return *p; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID reserved)
{
    (void)h;
    switch (reason) {
    case DLL_PROCESS_ATTACH: InterlockedIncrement(&n_pattach); static_load = reserved != NULL; break;
    case DLL_THREAD_ATTACH:  InterlockedIncrement(&n_tattach); break;
    case DLL_THREAD_DETACH:  InterlockedIncrement(&n_tdetach); break;
    case DLL_PROCESS_DETACH:
        InterlockedIncrement(&n_pdetach);
        printf("tdll: process detach (%s, process end %d, threads attached %ld detached %ld)\n",
               static_load ? "static" : "dynamic", reserved != NULL, n_tattach, n_tdetach);
        fflush(stdout);
        break;
    }
    return TRUE;
}
}
