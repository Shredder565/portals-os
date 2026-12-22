/* fswrite.c - writing to an exFAT D: and an NTFS E: (run-win32.sh checks both
 * afterwards on the host).   fswrite        (ntfs_write = safe)
 *                            fswrite full   (after "ntfs_write full")   */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int fails;
#define CHECK(c, ...) do { if (c) { printf("ok   "); printf(__VA_ARGS__); printf("\n"); } \
    else { printf("FAIL fswrite: "); printf(__VA_ARGS__); printf(" (error %lu)\n", GetLastError()); fails++; } } while (0)

static void pattern(BYTE *p, DWORD n, DWORD seed)
{
    DWORD x = seed;
    for (DWORD i = 0; i < n; i++) { x = x * 1103515245u + 12345u; p[i] = (BYTE)(x >> 16); }
}
static BOOL put(const char *path, const void *data, DWORD n, DWORD disp)
{
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, disp, 0, NULL);
    DWORD w = 0;
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = WriteFile(h, data, n, &w, NULL) && w == n;
    CloseHandle(h);
    return ok;
}
static BOOL same(const char *path, const void *data, DWORD n)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BYTE *b = malloc(n + 1);
    DWORD r = 0;
    BOOL ok = ReadFile(h, b, n + 1, &r, NULL) && r == n && !memcmp(b, data, n);
    CloseHandle(h);
    free(b);
    return ok;
}

int main(int argc, char **argv)
{
    int full = argc > 1 && !strcmp(argv[1], "full");
    char fs[16] = "";
    DWORD flags = 0;
    const char *text = "Hello from Portals Core!\r\n";
    DWORD big = 1 << 20;
    BYTE *pat = malloc(big);
    pattern(pat, big, 7);
    if (!full) {
        CHECK(GetVolumeInformationA("D:\\", NULL, 0, NULL, NULL, &flags, fs, sizeof fs) && !strcmp(fs, "exFAT") && !(flags & FILE_READ_ONLY_VOLUME), "D: is exFAT, writable");
        CHECK(CreateDirectoryA("D:\\Portals Wrote This", NULL) && CreateDirectoryA("D:\\Portals Wrote This\\Sub Folder", NULL), "exFAT: mkdir");
        CHECK(put("D:\\Portals Wrote This\\Hello From Portals Core.txt", text, (DWORD)strlen(text), CREATE_NEW), "exFAT: a long-named text file");
        CHECK(put("D:\\Portals Wrote This\\Sub Folder\\pattern.bin", pat, big, CREATE_ALWAYS) && same("D:\\portals wrote this\\SUB FOLDER\\PATTERN.BIN", pat, big), "exFAT: 1 MB written and read back");
        CHECK(MoveFileA("D:\\Portals Wrote This\\Hello From Portals Core.txt", "D:\\Portals Wrote This\\Sub Folder\\Hello Again.txt"), "exFAT: move");
        CHECK(put("D:\\temp.tmp", "x", 1, CREATE_ALWAYS) && DeleteFileA("D:\\temp.tmp"), "exFAT: create and delete");
        flags = 0;
        CHECK(GetVolumeInformationA("E:\\", NULL, 0, NULL, NULL, &flags, fs, sizeof fs) && !strcmp(fs, "NTFS") && !(flags & FILE_READ_ONLY_VOLUME), "E: is NTFS, writable (ntfs_write = safe)");
        /* safe mode: in-place, growth, a small folder */
        HANDLE h = CreateFileA("E:\\TestData\\inplace.bin", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        DWORD n = 0;
        SetFilePointer(h, 1000, NULL, FILE_BEGIN);
        CHECK(h != INVALID_HANDLE_VALUE && WriteFile(h, "PORTALS WAS HERE", 16, &n, NULL) && n == 16 && GetFileSize(h, NULL) == 65536, "NTFS: overwrite in place (size unchanged)");
        CloseHandle(h);
        h = CreateFileA("E:\\TestData\\grow.bin", GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        SetFilePointer(h, 0, NULL, FILE_END);
        CHECK(h != INVALID_HANDLE_VALUE && WriteFile(h, pat, 100000, &n, NULL) && n == 100000 && GetFileSize(h, NULL) == 110000, "NTFS: append 100000 bytes (new clusters)");
        CloseHandle(h);
        CHECK(put("E:\\Small\\from portals.txt", text, (DWORD)strlen(text), CREATE_NEW) && same("E:\\Small\\FROM PORTALS.TXT", text, (DWORD)strlen(text)), "NTFS: a new file in a small folder");
        SetLastError(0);
        CHECK(!put("E:\\not in safe mode.txt", "x", 1, CREATE_NEW) && GetLastError() == ERROR_NOT_SUPPORTED, "NTFS safe: creating in the root (a B-tree) is refused: ERROR_NOT_SUPPORTED");
    } else {
        CHECK(put("E:\\Root From Portals.txt", text, (DWORD)strlen(text), CREATE_NEW), "NTFS full: a new file in the root (B-tree insertion)");
        CHECK(CreateDirectoryA("E:\\New Folder From Portals", NULL), "NTFS full: mkdir in the root");
        CHECK(put("E:\\New Folder From Portals\\pattern.bin", pat, big, CREATE_NEW) && same("E:\\new folder from portals\\PATTERN.BIN", pat, big), "NTFS full: 1 MB file in it, read back");
        int ok = 1;
        for (int i = 0; i < 60 && ok; i++) {
            char p[MAX_PATH], b[64];
            sprintf(p, "E:\\New Folder From Portals\\file %02d with a long name to fill index blocks.txt", i);
            sprintf(b, "file %d\r\n", i);
            ok = put(p, b, (DWORD)strlen(b), CREATE_NEW);
        }
        CHECK(ok, "NTFS full: 60 more files there (the folder's index grows: root promotion, splits)");
        CHECK(MoveFileA("E:\\Root From Portals.txt", "E:\\New Folder From Portals\\moved.txt"), "NTFS full: move a file");
    }
    printf("RESULT fswrite%s %s\n", full ? " full" : "", fails ? "FAILED" : "OK");
    return fails;
}
