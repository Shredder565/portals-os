/* seh.c - structured exception handling in a mingw-built C program:
 *   - __try1/__except1 (mingw's SEH macros: a scope table handled by
 *     __C_specific_handler) around a NULL pointer write;
 *   - RaiseException with a custom code, seen by a vectored handler that
 *     continues execution (EXCEPTION_CONTINUE_EXECUTION);
 *   - an int3 breakpoint caught the same way (RIP moved past it). */
#include <stdio.h>
#include <windows.h>
#ifdef _WIN64
#define IP Rip
#else
#define IP Eip
#endif
#include <excpt.h>

static DWORD filter_code;
static volatile int *volatile bad_ptr;          /* NULL, hidden from the optimizer */
static int veh_calls;

long WINAPI seh_filter(EXCEPTION_POINTERS *ep, void *frame)
{
    (void)frame;
    filter_code = ep->ExceptionRecord->ExceptionCode;
    return EXCEPTION_EXECUTE_HANDLER;
}

static __attribute__((noinline)) int null_write(volatile int *p)
{
    volatile int reached = 0;                  /* volatile: the compiler cannot see the jump to __except1 */
    __try1(seh_filter)
    *p = 1;
    reached = 1;
    __except1
    return reached;
}

static LONG WINAPI veh(EXCEPTION_POINTERS *ep)
{
    DWORD c = ep->ExceptionRecord->ExceptionCode;
    if (c == 0xE0001234) { veh_calls++; return EXCEPTION_CONTINUE_EXECUTION; }
    if (c == EXCEPTION_BREAKPOINT) { veh_calls++; ep->ContextRecord->IP++; return EXCEPTION_CONTINUE_EXECUTION; }
    return EXCEPTION_CONTINUE_SEARCH;
}

int main(void)
{
    int r = null_write(bad_ptr);
    printf("after __except: reached=%d code=0x%lx\n", r, filter_code);
    PVOID h = AddVectoredExceptionHandler(1, veh);
    RaiseException(0xE0001234, 0, 0, NULL);
    __asm__ volatile("int3");
    RemoveVectoredExceptionHandler(h);
    int ok = r == 0 && filter_code == EXCEPTION_ACCESS_VIOLATION && veh_calls == 2;
    printf("RESULT seh %s veh=%d\n", ok ? "OK" : "FAIL", veh_calls);
    return ok ? 0 : 1;
}
