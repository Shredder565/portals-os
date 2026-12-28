// seh32.cpp - structured exceptions of 32-bit code as Microsoft's compiler makes them (clang does the same): a chain of
// registrations at FS:[0], _except_handler3 with its scope tables. Filters that go on, filters that look further, __finally
// on the way (also with return), nested functions, an access violation, division by zero, a stack overflow that is caught,
// and an exception inside a filter.
extern "C" {
int printf(const char *, ...);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);
__declspec(dllimport) void __stdcall RaiseException(unsigned long, unsigned long, unsigned long, const unsigned long *);
int _fltused = 0;
}
extern "C" const void *const type_info_vft[2] __asm__("??_7type_info@@6B@") = { nullptr, nullptr };
struct ER { unsigned long code, flags; ER *next; void *at; unsigned long n, info[15]; };
struct EP { ER *r; void *ctx; };
static int ok, bad, trail[32], nt;
#define CHECK(c) do { if (c) ok++; else { bad++; printf("  line %d: %s\n", __LINE__, #c); } } while (0)
static int mark(int v) { if (nt < 32) trail[nt++] = v; return 0; }
static volatile int zero;
static int *volatile nowhere = (int *)0x10;

__declspec(noinline) static void store() { *nowhere = 5; }          // (the compiler takes only calls for something that can fail)
__declspec(noinline) static void divide() { zero = 5 / zero; }
static int filter(EP *e, unsigned long want, int answer) { mark((int)(e->r->code & 0xFF)); return e->r->code == want ? answer : 0; }
__declspec(noinline) static int simple()
{
    int r = 1;
    __try { store(); r = 2; } __except (filter((EP *)_exception_info(), 0xC0000005, 1)) { r = 3 + (_exception_code() == 0xC0000005); }
    return r;
}
__declspec(noinline) static int go_on()
{
    __try { RaiseException(0xE0000001, 0, 0, 0); return 7; } __except (filter((EP *)_exception_info(), 0xE0000001, -1)) { return 8; }
}
__declspec(noinline) static void inner(int k)
{
    __try {
        __try { if (k == 1) RaiseException(0xE0000002, 0, 0, 0); if (k == 2) divide(); }
        __finally { mark(100 + _abnormal_termination()); }
    } __except (filter((EP *)_exception_info(), 0xE0000099, 1)) { mark(99); }
    mark(3);
}
__declspec(noinline) static int outer(int k)
{
    __try { inner(k); return 0; } __except (filter((EP *)_exception_info(), k == 1 ? 0xE0000002 : 0xC0000094, 1)) { return (int)_exception_code(); }
}
__declspec(noinline) static int early(int k) { __try { if (k) return 5; k = 6; } __finally { mark(200 + k); } return k; }
__declspec(noinline) static int deep(int n) { volatile char b[1024]; b[0] = (char)n; return n > 1000000 ? 0 : deep(n + 1) + b[0]; }
__declspec(noinline) static int overflow() { __try { return deep(0); } __except (_exception_code() == 0xC00000FD) { return 77; } }
static int bad_filter() { __try { store(); } __except (1) { mark(55); } return 1; }
__declspec(noinline) static int in_filter() { __try { RaiseException(0xE0000003, 0, 0, 0); } __except (bad_filter()) { return 12; } return 0; }
__declspec(noinline) static int args(EP *e) { return e->r->n == 3 && e->r->info[0] == 11 && e->r->info[2] == 0xFFFFFFFF; }
__declspec(noinline) static int with_args() { const unsigned long a[3] = { 11, 22, 0xFFFFFFFF }; __try { RaiseException(0xE0000004, 1, 3, a); } __except (args((EP *)_exception_info())) { return 1; } return 0; }

extern "C" void start()
{
    CHECK(simple() == 4 && nt == 1 && trail[0] == 5);
    nt = 0; CHECK(go_on() == 7 && nt == 1);
    nt = 0; CHECK(outer(0) == 0 && nt == 2 && trail[0] == 100 && trail[1] == 3);
    nt = 0; CHECK(outer(1) == (int)0xE0000002 && nt == 3 && trail[0] == 2 && trail[1] == 2 && trail[2] == 101);
    nt = 0; CHECK(outer(2) == (int)0xC0000094 && nt == 3 && trail[2] == 101);
    nt = 0; CHECK(early(1) == 5 && early(0) == 6 && nt == 2 && trail[0] == 201 && trail[1] == 206);
    CHECK(overflow() == 77);
    nt = 0; CHECK(in_filter() == 12 && nt == 1 && trail[0] == 55);
    CHECK(with_args() == 1);
    for (int i = 0; i < 1000; i++) if (simple() != 4) { CHECK(!"again and again"); break; }
    printf("RESULT seh32 %s %d checks\n", bad ? "FAIL" : "OK", ok + bad);
    ExitProcess(bad ? 1 : 0);
}
