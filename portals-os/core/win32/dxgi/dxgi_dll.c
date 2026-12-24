/*
 * dxgi_dll.c - dxgi.dll of Portals: CreateDXGIFactory, CreateDXGIFactory1
 * and CreateDXGIFactory2. The DXGI objects live in d3d11.dll (dxgi_impl.c:
 * a swap chain's back buffer is a texture of the Direct3D device), so the
 * entry points load it and forward; nothing else is in this DLL.
 */
#include <windows.h>

typedef HRESULT (WINAPI *create_fn)(REFIID iid, void **out);
static HRESULT create(REFIID iid, void **out)
{
    static create_fn fn;
    if (out) *out = NULL;
    if (!fn) {
        HMODULE m = LoadLibraryA("d3d11.dll");
        fn = m ? (create_fn)(void *)GetProcAddress(m, "PortalsCreateDXGIFactory") : NULL;
    }
    return fn ? fn(iid, out) : E_NOINTERFACE;
}
HRESULT WINAPI CreateDXGIFactory(REFIID iid, void **out) { return create(iid, out); }
HRESULT WINAPI CreateDXGIFactory1(REFIID iid, void **out) { return create(iid, out); }
HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID iid, void **out) { (void)flags; return create(iid, out); }
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) { (void)inst; (void)reason; (void)reserved; return TRUE; }
