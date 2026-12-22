/* mmap.c - memory-mapped files and shared memory on Portals.
 *   mmap D:                     the test (files in D:\MAPTEST, or E:\Small on NTFS)
 *   mmap view PATH SEED SIZE    child: map the file, check the pattern (same pages as the parent's view)
 *   mmap reader PATH SEED SIZE  child: ReadFile the file, check the pattern (after the parent's flush)
 *   mmap shm NAME               child: open the named shared memory, check it, answer in it */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int fails;
#define CHECK(c, ...) do { if (c) { printf("ok   "); printf(__VA_ARGS__); printf("\n"); } \
    else { printf("FAIL mmap: "); printf(__VA_ARGS__); printf(" (error %lu)\n", GetLastError()); fails++; } } while (0)

static void pattern(BYTE *p, DWORD n, DWORD seed)
{
    DWORD x = seed;
    for (DWORD i = 0; i < n; i++) { x = x * 1103515245u + 12345u; p[i] = (BYTE)(x >> 16); }
}

static int run(const char *cmd)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    char line[512];
    strcpy(line, cmd);
    if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 99;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return (int)code;
}

#define SHM_MAGIC 0x50524F54u

int main(int argc, char **argv)
{
    if (argc >= 5 && (!strcmp(argv[1], "view") || !strcmp(argv[1], "reader"))) {
        DWORD seed = (DWORD)atoi(argv[3]), size = (DWORD)atoi(argv[4]);
        BYTE *want = malloc(size), *got = malloc(size);
        pattern(want, size, seed);
        if (argv[1][0] == 'r') memcpy(want + 4096, "HELLO", 5);   /* the reader runs after the parent's WriteFile */
        HANDLE f = CreateFileA(argv[2], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (f == INVALID_HANDLE_VALUE) return 2;
        if (argv[1][0] == 'r') {
            DWORD n = 0;
            return ReadFile(f, got, size, &n, NULL) && n == size && !memcmp(got, want, size) ? 0 : 3;
        }
        HANDLE m = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
        const BYTE *v = m ? MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : NULL;
        int r = v && !memcmp(v, want, size) ? 0 : 4;
        if (v) UnmapViewOfFile(v);
        if (m) CloseHandle(m);
        CloseHandle(f);
        return r;
    }
    if (argc >= 3 && !strcmp(argv[1], "shm")) {
        HANDLE m = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, argv[2]);
        DWORD *v = m ? MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
        if (!v) return 5;
        int r = v[0] == SHM_MAGIC && !strcmp((char *)(v + 1), "hello from the parent") ? 0 : 6;
        v[25] = 0xC0FFEE00u + (DWORD)GetCurrentProcessId() % 256;
        strcpy((char *)(v + 26), "hello from the child");
        UnmapViewOfFile(v);
        CloseHandle(m);
        return r;
    }

    const char *drive = argc > 1 ? argv[1] : "D:";
    char dir[MAX_PATH], path[MAX_PATH], cmd[512];
    if (drive[0] == 'E' || drive[0] == 'e') sprintf(dir, "%s\\Small", drive);     /* NTFS (safe mode): a small folder */
    else { sprintf(dir, "%s\\MAPTEST", drive); CreateDirectoryA(dir, NULL); }
    sprintf(path, "%s\\mapped.bin", dir);
    const DWORD size = 3 * 4096 + 100;

    HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, 0, NULL);
    CHECK(f != INVALID_HANDLE_VALUE, "create %s", path);
    HANDLE m = CreateFileMappingA(f, NULL, PAGE_READWRITE, 0, size, NULL);
    CHECK(m != NULL && GetFileSize(f, NULL) == size, "CreateFileMapping extends the file to %lu bytes", size);
    BYTE *v = m ? MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
    CHECK(v != NULL, "MapViewOfFile (read/write)");
    if (!v) { printf("RESULT mmap %s FAILED\n", drive); return 1; }
    BYTE *want = malloc(size);
    pattern(want, size, 1);
    memcpy(v, want, size);                                     /* demand-paged, written through the view */
    MEMORY_BASIC_INFORMATION mbi;
    CHECK(VirtualQuery(v, &mbi, sizeof mbi) && mbi.Type == MEM_MAPPED && mbi.Protect == PAGE_READWRITE, "VirtualQuery: MEM_MAPPED, PAGE_READWRITE");
    sprintf(cmd, "mmap view %s 1 %lu", path, size);
    CHECK(run(cmd) == 0, "another process maps the file and sees the data before any flush (the same pages)");
    CHECK(FlushViewOfFile(v, 0), "FlushViewOfFile");
    sprintf(cmd, "mmap reader %s 1 %lu", path, size);
    memcpy(want + 4096, "HELLO", 5);
    /* 5. WriteFile through the handle shows up in the view (coherence) */
    DWORD n;
    SetFilePointer(f, 4096, NULL, FILE_BEGIN);
    CHECK(WriteFile(f, "HELLO", 5, &n, NULL) && !memcmp(v + 4096, "HELLO", 5), "WriteFile shows up in the mapped view");
    CHECK(run(cmd) == 0, "another process reads the flushed file with ReadFile");
    /* 6. copy-on-write */
    BYTE *c = MapViewOfFile(m, FILE_MAP_COPY, 0, 0, 0);
    CHECK(c != NULL && c[0] == want[0], "a FILE_MAP_COPY view");
    if (c) {
        c[0] ^= 0xFF; c[8000] ^= 0xFF;
        CHECK(v[0] == want[0] && v[8000] == want[8000] && c[0] == (BYTE)(want[0] ^ 0xFF), "writing the copy changes neither the file's pages nor the other view");
        UnmapViewOfFile(c);
    }
    v[size - 1] = 0x5A; want[size - 1] = 0x5A;                 /* the partial last page */
    CHECK(UnmapViewOfFile(v), "UnmapViewOfFile (writes back)");
    CloseHandle(m);
    CloseHandle(f);
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    BYTE *back = malloc(size);
    CHECK(f != INVALID_HANDLE_VALUE && ReadFile(f, back, size, &n, NULL) && n == size && !memcmp(back, want, size), "the file has everything after unmap + close");
    CloseHandle(f);
    CHECK(MapViewOfFile(NULL, FILE_MAP_READ, 0, 0, 0) == NULL, "MapViewOfFile(NULL) fails");

    /* 8. pagefile-backed shared memory between two processes */
    HANDLE s = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 65536, "Local\\PortalsShmTest");
    CHECK(s != NULL && GetLastError() == 0, "named shared memory created");
    DWORD *sv = s ? MapViewOfFile(s, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
    if (sv) { sv[0] = SHM_MAGIC; strcpy((char *)(sv + 1), "hello from the parent"); }
    HANDLE s2 = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 65536, "PortalsShmTest");
    CHECK(s2 != NULL && GetLastError() == ERROR_ALREADY_EXISTS, "the same name again: ERROR_ALREADY_EXISTS");
    CloseHandle(s2);
    CHECK(run("mmap shm Local\\PortalsShmTest") == 0 && sv && (sv[25] & 0xFFFFFF00u) == 0xC0FFEE00u && !strcmp((char *)(sv + 26), "hello from the child"),
          "a child process opens it by name, reads ours, and its answer appears in our view");
    CHECK(OpenFileMappingA(FILE_MAP_READ, FALSE, "Local\\NoSuchSection") == NULL && GetLastError() == ERROR_FILE_NOT_FOUND, "OpenFileMapping of a missing name");
    if (sv) UnmapViewOfFile(sv);
    CloseHandle(s);
    printf("RESULT mmap %s %s\n", drive, fails ? "FAILED" : "OK");
    return fails;
}
