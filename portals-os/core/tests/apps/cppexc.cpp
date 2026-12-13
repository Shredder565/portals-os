// cppexc.cpp - C++ exceptions (GCC's SEH-based unwinder on Portals' RtlUnwindEx):
// throw through several frames with destructors, catch by base class,
// rethrow, catch(...), and an exception thrown in another thread.
#include <cstdio>
#include <stdexcept>
#include <string>
#include <windows.h>

static int dtors = 0;
struct Guard { ~Guard() { dtors++; } };

static void thrower(int depth) {
    Guard g;
    if (depth == 0) throw std::runtime_error("deep");
    thrower(depth - 1);
}

static int rethrow() {
    try { throw 42; }
    catch (int) { throw; }
}

static DWORD WINAPI thread_fn(void *) {
    try { thrower(3); } catch (const std::exception &e) { return 77; }
    return 1;
}

int main() {
    int caught = 0;
    try { thrower(5); }
    catch (const std::exception &e) { caught += std::string(e.what()) == "deep"; }
    try { rethrow(); }
    catch (int v) { caught += v == 42; }
    try { throw std::string("text"); }
    catch (...) { caught++; }
    HANDLE t = CreateThread(NULL, 0, thread_fn, NULL, 0, NULL);
    WaitForSingleObject(t, INFINITE);
    DWORD tc = 0;
    GetExitCodeThread(t, &tc);
    bool ok = caught == 3 && dtors == 10 && tc == 77;
    printf("RESULT cppexc %s caught=%d dtors=%d thread=%lu\n", ok ? "OK" : "FAIL", caught, dtors, tc);
    return ok ? 0 : 1;
}
