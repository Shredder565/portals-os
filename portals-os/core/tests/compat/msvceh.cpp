// msvceh.cpp - C++ as Microsoft's compiler does it: clang makes the same tables (__CxxFrameHandler3), and
// vcruntime140.dll is ours. Throw, catch by value, reference and pointer, base classes, rethrow, an exception out
// of a catch block, destructors in the right order, dynamic_cast, SEH.
extern "C" {
int printf(const char *, ...);
int strcmp(const char *, const char *);
void *malloc(unsigned long long);
void free(void *);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);
__declspec(dllimport) void __stdcall RaiseException(unsigned long, unsigned long, unsigned long, const unsigned long long *);
int _fltused = 0;
}
void *operator new(unsigned long long n) { return malloc(n); }
void operator delete(void *p) noexcept { free(p); }
void operator delete(void *p, unsigned long long) noexcept { free(p); }
// the compiler's type descriptors point at type_info's virtual table, which is in Microsoft's static library
extern "C" const void *const type_info_vft[2] __asm__("??_7type_info@@6B@") = { nullptr, nullptr };

static int trail[64], nt, alive;
static void mark(int v) { if (nt < 64) trail[nt++] = v; }
struct Obj { int v; Obj(int x) : v(x) { alive++; } Obj(const Obj &o) : v(o.v) { alive++; } ~Obj() { alive--; mark(v); } };
struct Base { int a = 1; virtual ~Base() {} virtual int id() const { return 1; } };
struct Mid { int m = 7; virtual ~Mid() {} };
struct Derived : Mid, Base { int d = 5; int id() const override { return 2; } };
struct Other { virtual ~Other() {} };
static int ok, bad;
#define CHECK(c) do { if (c) ok++; else { bad++; printf("  line %d: %s\n", __LINE__, #c); } } while (0)

__declspec(noinline) static void thrower(int k)
{
    Obj a(100 + k);
    switch (k) {
    case 0: throw 42;
    case 1: throw Obj(7);
    case 2: throw Derived();
    case 3: throw new Derived();
    case 4: throw "text";
    case 5: { const unsigned long long z[1] = { 0 }; RaiseException(0xE0001234, 0, 0, z); break; }
    }
}
__declspec(noinline) static int catcher(int k)
{
    Obj local(200 + k);
    try { Obj inner(300 + k); thrower(k); }
    catch (int i) { return i; }
    catch (Obj o) { return o.v * 1000; }
    catch (Base &b) { return b.id() * 10 + b.a; }
    catch (Mid *m) { int v = m->m; delete m; return v; }
    catch (const char *s) { return s[0]; }
    return -1;
}
static int nested()
{
    int r = 0;
    try {
        try { Obj a(1); throw 1; }
        catch (int i) {
            Obj b(2);
            r += i;
            try { throw; } catch (int j) { r += j * 10; }
            try { Obj c(3); throw 2.5; } catch (double d) { r += (int)(d * 40); }
            throw Obj(4);                                  // out of the catch block
        }
        catch (Obj &) { r = -1000; }                       // not this one: the same try is over
    } catch (Obj &o) { r += o.v * 1000; }
    return r;
}
static int loops()
{
    int s = 0;
    for (int i = 0; i < 1000; i++) { try { if (i % 3) throw i; s++; } catch (int v) { s += v & 1; continue; } catch (...) { s = -1; } }
    return s;
}
static int seh_filter(unsigned c) { return c == 0xE0001234 ? 1 : 0; }
extern "C" unsigned long _exception_code(void);
__declspec(noinline) static int seh()
{
    __try { catcher(5); return 1; } __except (seh_filter(_exception_code())) { return 2; }
}
extern "C" void start()
{
    CHECK(catcher(0) == 42);
    CHECK(nt == 3 && trail[0] == 100 && trail[1] == 300 && trail[2] == 200);
    CHECK(catcher(1) == 7000);
    CHECK(catcher(2) == 21);
    CHECK(catcher(3) == 7);
    CHECK(catcher(4) == 't');
    CHECK(alive == 0);
    nt = 0;
    CHECK(nested() == 1 + 10 + 100 + 4000);
    CHECK(nt == 4 && trail[0] == 1 && trail[1] == 3 && trail[2] == 2 && trail[3] == 4 && alive == 0);
    CHECK(loops() == 334 + 333);
    nt = 0;
    CHECK(seh() == 2 && nt == 3 && alive == 0);            // the destructors ran, and catch (...) is not asked
    Derived d;
    Base *b = &d;
    Mid *m = dynamic_cast<Mid *>(b);
    CHECK(m == static_cast<Mid *>(&d) && dynamic_cast<Derived *>(m) == &d && !dynamic_cast<Other *>(b) && dynamic_cast<void *>(b) == &d);
    int threw = 0;
    try { (void)dynamic_cast<Other &>(*b); } catch (...) { threw = 1; }
    CHECK(threw);
    printf("RESULT msvceh %s %d checks\n", bad ? "FAIL" : "OK", ok + bad);
    ExitProcess(bad ? 1 : 0);
}
