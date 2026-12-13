/* tls.c - thread-local storage: TlsAlloc slots and __declspec(thread)
 * variables (the static TLS directory) must be separate in each thread. */
#include <stdio.h>
#include <windows.h>

static DWORD slot;
static __thread int tvar = 5;                  /* static TLS, initial value 5 in every thread */
static int seen[3], seen_tls[3];

static DWORD WINAPI worker(void *arg) {
    int id = (int)(INT_PTR)arg;
    TlsSetValue(slot, (void *)(INT_PTR)(1000 + id));
    tvar += id * 10;
    Sleep(50);                                 /* let the other threads write theirs */
    seen[id] = (int)(INT_PTR)TlsGetValue(slot);
    seen_tls[id] = tvar;
    return 0;
}

int main(void) {
    slot = TlsAlloc();
    TlsSetValue(slot, (void *)(INT_PTR)999);
    HANDLE t[3];
    for (int i = 0; i < 3; i++) t[i] = CreateThread(NULL, 0, worker, (void *)(INT_PTR)i, 0, NULL);
    WaitForMultipleObjects(3, t, TRUE, INFINITE);
    int ok = slot != TLS_OUT_OF_INDEXES && (int)(INT_PTR)TlsGetValue(slot) == 999 && tvar == 5;
    for (int i = 0; i < 3; i++) {
        ok &= seen[i] == 1000 + i && seen_tls[i] == 5 + i * 10;
        CloseHandle(t[i]);
    }
    printf("slot=%lu main=%d tvar=%d threads=%d,%d,%d tls=%d,%d,%d\n", slot, (int)(INT_PTR)TlsGetValue(slot), tvar,
           seen[0], seen[1], seen[2], seen_tls[0], seen_tls[1], seen_tls[2]);
    TlsFree(slot);
    printf("RESULT tls %s\n", ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}
