/* bigdll.c - a DLL of over 2 MB with pointers to itself everywhere, also
 * across page edges (a packed table: 9 bytes per entry). big.c loads two
 * copies with the same preferred address. */
#include <windows.h>
#include <stdint.h>
extern uint8_t ptrs[];
extern uint8_t ptrs_end[];
#define N 260000
__asm__(".data\n.balign 4096\n.globl ptrs\nptrs:\n.set v, 0\n.rept 260000\n.quad ptrs + v\n.byte 0x5A\n.set v, v + 1\n.endr\n.globl ptrs_end\nptrs_end:\n.text\n");
__declspec(dllexport) int bigdll_check(void)
{
    for (int i = N - 1; i >= 0; i--) {
        uint64_t v;
        __builtin_memcpy(&v, ptrs + 9 * i, 8);
        if (v != (uint64_t)(uintptr_t)ptrs + (uint64_t)i || ptrs[9 * i + 8] != 0x5A) return i + 1;
    }
    return 0;
}
BOOL WINAPI DllMain(HINSTANCE h, DWORD r, void *p) { (void)h; (void)r; (void)p; return TRUE; }
