/*
 * wiccls.c - CoCreateInstance(CLSID_WICImagingFactory...): the classes of windowscodecs.dll, which is a DLL of its own in
 * C:\PORTALS\SYSTEM (../wincodec.cpp) and is loaded when a program first asks for one.
 */
#include "../../../src/user/user.h"
#include "../../ole32/com.h"

typedef HRESULT (WINAPI *gco_fn)(const CLSID *, const IID *, void **);
static HRESULT wic_class(const CLSID *c, const IID *iid, void **out)
{
    static const GUID known[] = {
        { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } },      /* CLSID_WICImagingFactory1 */
        { 0x317d06e8, 0x5f24, 0x433d, { 0xbd, 0xf7, 0x79, 0xce, 0x68, 0xd8, 0xab, 0xc2 } },      /* CLSID_WICImagingFactory2 */
        { 0x389ea17b, 0x5078, 0x4cde, { 0xb6, 0xef, 0x25, 0xc1, 0x51, 0x75, 0xc7, 0x51 } },      /* CLSID_WICPngDecoder */
        { 0x9456a480, 0xe88b, 0x43ea, { 0x9e, 0x73, 0x0b, 0x2d, 0x9b, 0x71, 0xb1, 0xca } },      /* CLSID_WICJpegDecoder */
        { 0x6b462062, 0x7cbf, 0x400d, { 0x9f, 0xdb, 0x81, 0x3d, 0xd1, 0x0f, 0x27, 0x78 } },      /* CLSID_WICBmpDecoder */
        { 0x27949969, 0x876a, 0x41d7, { 0x94, 0x47, 0x56, 0x8f, 0x6a, 0x35, 0xa4, 0xdc } } };    /* CLSID_WICPngEncoder */
    static gco_fn fn;
    int k = 0;
    while (k < (int)(sizeof known / sizeof *known) && memcmp(c, &known[k], sizeof *c)) k++;
    if (k == (int)(sizeof known / sizeof *known)) return CLASS_E_CLASSNOTAVAILABLE;
    if (!fn) {
        void *(WINAPI *load)(const char *) = (void *(WINAPI *)(const char *))find_export(find_dll("kernel32.dll"), "LoadLibraryA");
        void *(WINAPI *proc)(void *, const char *) = (void *(WINAPI *)(void *, const char *))find_export(find_dll("kernel32.dll"), "GetProcAddress");
        void *h = load ? load("windowscodecs.dll") : NULL;
        fn = h && proc ? (gco_fn)proc(h, "DllGetClassObject") : NULL;
    }
    return fn ? fn(c, iid, out) : CLASS_E_CLASSNOTAVAILABLE;
}
BUILTIN_CLASS_PROVIDER(wic_class);
