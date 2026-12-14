/* files.c - Win32 and C runtime file access on a Portals drive.
 *
 *   files [BASE]   BASE = a folder to work in (default C:\FTEST; "D:\FTEST" for
 *                  the data disk). Everything made there is removed again,
 *                  except BASE\..\KEEP.TXT (for the shell's "type" test).
 *
 * CreateFile dispositions and share modes, ReadFile/WriteFile (also with an
 * OVERLAPPED offset), SetFilePointer(Ex), SetEndOfFile, attributes, times,
 * FindFirstFile, directories, MoveFile(Ex), CopyFile, delete-on-close,
 * DuplicateHandle/WaitForSingleObject on a file, GetFullPathName, drives
 * and volumes, temp files, GetModuleFileName; then fopen/fprintf/fgets/
 * fseek/ftell/fread/ungetc, text mode, _open/_read/_write/_lseek, _stat,
 * _findfirst, remove/rename; a 3 MB file with a checksum; two threads
 * writing two files at the same time.
 * Prints "RESULT files OK checksum=..." and exits with the number of failures.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <direct.h>
#include <errno.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL files line %d: ", __LINE__); printf(__VA_ARGS__); \
    printf(" (GetLastError %lu)\n", GetLastError()); fails++; } } while (0)

static char base[MAX_PATH];
static wchar_t wbase[MAX_PATH];
static char *P(const char *rel) { static char buf[4][MAX_PATH]; static int k; char *b = buf[k++ & 3]; sprintf(b, "%s\\%s", base, rel); return b; }
static wchar_t *W(const char *rel) { static wchar_t buf[4][MAX_PATH]; static int k; wchar_t *b = buf[k++ & 3]; MultiByteToWideChar(CP_UTF8, 0, P(rel), -1, b, MAX_PATH); return b; }

static unsigned crc_table[256];
static unsigned crc32_(const unsigned char *p, size_t n, unsigned c)
{
    if (!crc_table[1]) for (unsigned i = 0; i < 256; i++) { unsigned x = i; for (int k = 0; k < 8; k++) x = x & 1 ? 0xEDB88320u ^ (x >> 1) : x >> 1; crc_table[i] = x; }
    c = ~c;
    while (n--) c = crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}
static void fill(unsigned char *b, size_t n, unsigned *seed) { for (size_t i = 0; i < n; i++) { *seed = *seed * 1103515245u + 12345u; b[i] = (unsigned char)(*seed >> 16); } }

static DWORD put(const char *rel, const char *text)
{
    HANDLE h = CreateFileA(P(rel), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD n;
    BOOL ok = WriteFile(h, text, (DWORD)strlen(text), &n, NULL);
    CloseHandle(h);
    return ok && n == strlen(text) ? 0 : 1;
}
static int get(const char *rel, char *out, int max)
{
    HANDLE h = CreateFileA(P(rel), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    DWORD n = 0;
    ReadFile(h, out, (DWORD)max - 1, &n, NULL);
    out[n] = 0;
    CloseHandle(h);
    return (int)n;
}

/* Remove a folder and everything in it. */
static void rmtree(const char *dir)
{
    char pat[MAX_PATH], sub[MAX_PATH];
    WIN32_FIND_DATAA fd;
    sprintf(pat, "%s\\*", dir);
    HANDLE f = FindFirstFileA(pat, &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            sprintf(sub, "%s\\%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) rmtree(sub);
            else { SetFileAttributesA(sub, FILE_ATTRIBUTE_NORMAL); DeleteFileA(sub); }
        } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    RemoveDirectoryA(dir);
}

static void test_win32(void)
{
    char buf[256];
    DWORD n;
    /* CreateFile dispositions */
    HANDLE h = CreateFileW(W("one.txt"), GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(h != INVALID_HANDLE_VALUE && GetLastError() == 0, "CreateFileW CREATE_NEW");
    CHECK(WriteFile(h, "hello world\r\n", 13, &n, NULL) && n == 13, "WriteFile");
    CHECK(GetFileType(h) == FILE_TYPE_DISK, "GetFileType disk");
    CHECK(SetFilePointer(h, 0, NULL, FILE_BEGIN) == 0, "SetFilePointer begin");
    memset(buf, 0, sizeof buf);
    CHECK(ReadFile(h, buf, sizeof buf, &n, NULL) && n == 13 && !memcmp(buf, "hello world\r\n", 13), "ReadFile back");
    CHECK(ReadFile(h, buf, sizeof buf, &n, NULL) && n == 0, "ReadFile at end: TRUE, 0 bytes");
    CHECK(SetFilePointer(h, 6, NULL, FILE_BEGIN) == 6 && ReadFile(h, buf, 5, &n, NULL) && !memcmp(buf, "world", 5), "seek + read");
    LARGE_INTEGER li, np;
    li.QuadPart = -2;
    CHECK(SetFilePointerEx(h, li, &np, FILE_END) && np.QuadPart == 11, "SetFilePointerEx from the end");
    CHECK(GetFileSize(h, NULL) == 13, "GetFileSize");
    CHECK(GetFileSizeEx(h, &li) && li.QuadPart == 13, "GetFileSizeEx");
    OVERLAPPED ov = {0};
    ov.Offset = 2;
    CHECK(ReadFile(h, buf, 3, &n, &ov) && n == 3 && !memcmp(buf, "llo", 3), "ReadFile with an OVERLAPPED offset");
    ov.Offset = 100;
    CHECK(!ReadFile(h, buf, 3, &n, &ov) && GetLastError() == ERROR_HANDLE_EOF, "OVERLAPPED read past the end -> ERROR_HANDLE_EOF");
    CHECK(SetFilePointer(h, 5, NULL, FILE_BEGIN) == 5 && SetEndOfFile(h) && GetFileSize(h, NULL) == 5, "SetEndOfFile shrinks");
    CHECK(FlushFileBuffers(h), "FlushFileBuffers");
    CHECK(WaitForSingleObject(h, 0) == WAIT_OBJECT_0, "WaitForSingleObject on a file");
    HANDLE dup = NULL;
    CHECK(DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS), "DuplicateHandle");
    SetFilePointer(dup, 0, NULL, FILE_END);
    WriteFile(dup, "!", 1, &n, NULL);
    CHECK(SetFilePointer(h, 0, NULL, FILE_CURRENT) == 6, "duplicated handles share the file position");
    CloseHandle(dup);
    /* share modes */
    HANDLE h2 = CreateFileW(W("one.txt"), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(h2 == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION, "share mode 0 -> ERROR_SHARING_VIOLATION");
    CHECK(!DeleteFileW(W("one.txt")) && GetLastError() == ERROR_SHARING_VIOLATION, "delete an open file refused");
    CHECK(CloseHandle(h), "CloseHandle");
    CHECK(!CloseHandle(h), "second CloseHandle fails");
    h = CreateFileW(W("one.txt"), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    h2 = CreateFileW(W("one.txt"), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(h != INVALID_HANDLE_VALUE && h2 != INVALID_HANDLE_VALUE, "two readers with FILE_SHARE_READ");
    HANDLE h3 = CreateFileW(W("one.txt"), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(h3 == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION, "writer refused while readers deny writing");
    CloseHandle(h); CloseHandle(h2);
    CHECK(CreateFileW(W("one.txt"), GENERIC_READ, 0, NULL, CREATE_NEW, 0, NULL) == INVALID_HANDLE_VALUE &&
          GetLastError() == ERROR_FILE_EXISTS, "CREATE_NEW on an existing file -> ERROR_FILE_EXISTS");
    h = CreateFileW(W("one.txt"), GENERIC_READ, 0, NULL, OPEN_ALWAYS, 0, NULL);
    CHECK(h != INVALID_HANDLE_VALUE && GetLastError() == ERROR_ALREADY_EXISTS, "OPEN_ALWAYS existing -> ERROR_ALREADY_EXISTS + handle");
    CloseHandle(h);
    h = CreateFileW(W("one.txt"), GENERIC_WRITE, 0, NULL, TRUNCATE_EXISTING, 0, NULL);
    CHECK(h != INVALID_HANDLE_VALUE && GetFileSize(h, NULL) == 0, "TRUNCATE_EXISTING");
    CloseHandle(h);
    CHECK(CreateFileW(W("nope\\x.txt"), GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE &&
          GetLastError() == ERROR_PATH_NOT_FOUND, "missing folder -> ERROR_PATH_NOT_FOUND");
    CHECK(CreateFileW(W("nope.txt"), GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE &&
          GetLastError() == ERROR_FILE_NOT_FOUND, "missing file -> ERROR_FILE_NOT_FOUND");
    CHECK(DeleteFileW(W("one.txt")) && GetFileAttributesW(W("one.txt")) == INVALID_FILE_ATTRIBUTES &&
          GetLastError() == ERROR_FILE_NOT_FOUND, "DeleteFileW");

    /* directories, find, move, copy */
    CHECK(CreateDirectoryW(W("sub"), NULL) && CreateDirectoryA(P("sub\\deeper"), NULL), "CreateDirectory (nested)");
    CHECK(!CreateDirectoryW(W("sub"), NULL) && GetLastError() == ERROR_ALREADY_EXISTS, "CreateDirectory existing -> 183");
    CHECK(GetFileAttributesW(W("sub")) == FILE_ATTRIBUTE_DIRECTORY, "folder attributes");
    CHECK(!put("a.txt", "alpha") && !put("b.txt", "bravo") && !put("c.dat", "charlie") && !put("sub\\deeper\\d.txt", "delta"), "files made");
    WIN32_FIND_DATAW fd;
    int total = 0, txt = 0, dots = 0;
    HANDLE f = FindFirstFileW(W("*"), &fd);
    CHECK(f != INVALID_HANDLE_VALUE, "FindFirstFileW *");
    if (f != INVALID_HANDLE_VALUE) {
        do { total++; if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) dots++; } while (FindNextFileW(f, &fd));
        CHECK(GetLastError() == ERROR_NO_MORE_FILES, "FindNextFileW ends with ERROR_NO_MORE_FILES");
        CHECK(FindClose(f), "FindClose");
    }
    CHECK(total == 6 && dots == 2, "listing: . .. a.txt b.txt c.dat sub (%d entries, %d dots)", total, dots);
    f = FindFirstFileW(W("*.TXT"), &fd);
    if (f != INVALID_HANDLE_VALUE) { do txt++; while (FindNextFileW(f, &fd)); FindClose(f); }
    CHECK(txt == 2, "pattern *.TXT matches 2 (%d)", txt);
    CHECK(FindFirstFileW(W("*.zip"), &fd) == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND, "no match -> ERROR_FILE_NOT_FOUND");
    f = FindFirstFileW(W("b.txt"), &fd);
    CHECK(f != INVALID_HANDLE_VALUE && !wcscmp(fd.cFileName, L"b.txt") && fd.nFileSizeLow == 5, "FindFirstFileW on one name");
    FindClose(f);
    CHECK(!RemoveDirectoryW(W("sub")) && GetLastError() == ERROR_DIR_NOT_EMPTY, "RemoveDirectory non-empty -> 145");
    CHECK(MoveFileW(W("a.txt"), W("sub\\moved.txt")) && get("sub\\moved.txt", buf, sizeof buf) == 5, "MoveFileW into a folder");
    CHECK(!MoveFileW(W("b.txt"), W("sub\\moved.txt")) && GetLastError() == ERROR_ALREADY_EXISTS, "MoveFileW onto a file -> 183");
    CHECK(MoveFileExW(W("b.txt"), W("sub\\moved.txt"), MOVEFILE_REPLACE_EXISTING) && get("sub\\moved.txt", buf, sizeof buf) == 5 &&
          !strcmp(buf, "bravo"), "MoveFileExW REPLACE_EXISTING");
    CHECK(MoveFileW(W("c.dat"), W("Charlie Long Name.dat")) && get("charlie long name.DAT", buf, sizeof buf) == 7, "rename to a long name");
    CHECK(CopyFileW(W("Charlie Long Name.dat"), W("copy.dat"), TRUE) && get("copy.dat", buf, sizeof buf) == 7 && !strcmp(buf, "charlie"), "CopyFileW");
    CHECK(!CopyFileW(W("Charlie Long Name.dat"), W("copy.dat"), TRUE) && GetLastError() == ERROR_FILE_EXISTS, "CopyFile fail-if-exists -> 80");
    CHECK(CopyFileA(P("sub\\moved.txt"), P("copy.dat"), FALSE) && get("copy.dat", buf, sizeof buf) == 5, "CopyFileA overwrite");

    /* attributes, information, times */
    WIN32_FILE_ATTRIBUTE_DATA ad;
    CHECK(GetFileAttributesExW(W("copy.dat"), GetFileExInfoStandard, &ad) && ad.nFileSizeLow == 5 &&
          (ad.dwFileAttributes & FILE_ATTRIBUTE_ARCHIVE) && ad.ftLastWriteTime.dwHighDateTime, "GetFileAttributesExW");
    CHECK(SetFileAttributesW(W("copy.dat"), FILE_ATTRIBUTE_READONLY) && GetFileAttributesW(W("copy.dat")) == FILE_ATTRIBUTE_READONLY, "SetFileAttributesW");
    CHECK(!DeleteFileW(W("copy.dat")) && GetLastError() == ERROR_ACCESS_DENIED, "read-only file: delete refused");
    CHECK(CreateFileW(W("copy.dat"), GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE &&
          GetLastError() == ERROR_ACCESS_DENIED, "read-only file: open for writing refused");
    SetFileAttributesW(W("copy.dat"), FILE_ATTRIBUTE_NORMAL);
    h = CreateFileW(W("copy.dat"), GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    BY_HANDLE_FILE_INFORMATION bi;
    CHECK(GetFileInformationByHandle(h, &bi) && bi.nFileSizeLow == 5 && bi.nNumberOfLinks == 1 && bi.dwVolumeSerialNumber, "GetFileInformationByHandle");
    SYSTEMTIME st = { 2024, 2, 0, 29, 13, 37, 42, 0 };
    FILETIME ft, ct, at, wt;
    SystemTimeToFileTime(&st, &ft);
    CHECK(SetFileTime(h, NULL, NULL, &ft) && GetFileTime(h, &ct, &at, &wt) &&
          wt.dwLowDateTime == ft.dwLowDateTime && wt.dwHighDateTime == ft.dwHighDateTime, "SetFileTime / GetFileTime (write time)");
    CloseHandle(h);
    CHECK(GetFileAttributesExW(W("copy.dat"), GetFileExInfoStandard, &ad) && ad.ftLastWriteTime.dwLowDateTime == ft.dwLowDateTime,
          "the write time is on the disk");

    /* delete on close */
    h = CreateFileW(W("temp.tmp"), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
    CHECK(h != INVALID_HANDLE_VALUE && GetFileAttributesW(W("temp.tmp")) != INVALID_FILE_ATTRIBUTES, "FILE_FLAG_DELETE_ON_CLOSE file exists");
    CloseHandle(h);
    CHECK(GetFileAttributesW(W("temp.tmp")) == INVALID_FILE_ATTRIBUTES, "... and is gone after CloseHandle");
    /* a directory handle needs FILE_FLAG_BACKUP_SEMANTICS */
    CHECK(CreateFileW(W("sub"), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE, "folder without BACKUP_SEMANTICS refused");
    h = CreateFileW(W("sub"), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    CHECK(h != INVALID_HANDLE_VALUE && GetFileInformationByHandle(h, &bi) && (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY), "folder handle");
    CloseHandle(h);

    /* paths and the current directory */
    WCHAR cwd[MAX_PATH], full[MAX_PATH], *part;
    GetCurrentDirectoryW(MAX_PATH, cwd);
    CHECK(SetCurrentDirectoryW(wbase), "SetCurrentDirectoryW");
    CHECK(GetFullPathNameW(L"sub\\..\\x.txt", MAX_PATH, full, &part) == wcslen(wbase) + 6 && !wcscmp(part, L"x.txt"), "GetFullPathNameW");
    CHECK(GetFullPathNameW(L"y", 2, full, NULL) == wcslen(wbase) + 3, "GetFullPathNameW: size needed");
    h = CreateFileA("rel.txt", GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
    CHECK(h != INVALID_HANDLE_VALUE && GetFileAttributesA(P("rel.txt")) != INVALID_FILE_ATTRIBUTES, "relative name in the current folder");
    CloseHandle(h);
    CHECK(!SetCurrentDirectoryW(L"nope") && GetLastError() == ERROR_FILE_NOT_FOUND, "SetCurrentDirectory to a missing folder");
    SetCurrentDirectoryW(cwd);

    /* drives, volumes, temp files, our own file name */
    DWORD drives = GetLogicalDrives();
    WCHAR root[4] = { base[0], ':', '\\', 0 }, label[64], fsname[16];
    DWORD serial = 0, maxlen = 0, fl = 0;
    CHECK(drives & (1u << ((base[0] | 32) - 'a')), "GetLogicalDrives has %c:", base[0]);
    CHECK(GetDriveTypeW(root) == DRIVE_FIXED && GetDriveTypeW(L"Q:\\") == DRIVE_NO_ROOT_DIR, "GetDriveTypeW");
    CHECK(GetVolumeInformationW(root, label, 64, &serial, &maxlen, &fl, fsname, 16) && !wcsncmp(fsname, L"FAT", 3) && maxlen == 255,
          "GetVolumeInformationW (%ls)", fsname);
    ULARGE_INTEGER av, tot, fr;
    CHECK(GetDiskFreeSpaceExW(root, &av, &tot, &fr) && tot.QuadPart > fr.QuadPart && fr.QuadPart > 3000000, "GetDiskFreeSpaceExW");
    WCHAR tmp[MAX_PATH], tname[MAX_PATH];
    CHECK(GetTempPathW(MAX_PATH, tmp) && !wcscmp(tmp, L"C:\\TEMP\\") && GetFileAttributesW(tmp) == FILE_ATTRIBUTE_DIRECTORY, "GetTempPathW = C:\\TEMP\\ (%ls)", tmp);
    CHECK(GetTempFileNameW(tmp, L"pt", 0, tname) && GetFileAttributesW(tname) != INVALID_FILE_ATTRIBUTES, "GetTempFileNameW makes a file");
    DeleteFileW(tname);
    WCHAR me[MAX_PATH];
    DWORD ml = GetModuleFileNameW(NULL, me, MAX_PATH);
    CHECK(ml > 10 && !_wcsicmp(me + ml - 10, L"\\files.exe") && me[1] == ':' && GetFileAttributesW(me) != INVALID_FILE_ATTRIBUTES,
          "GetModuleFileNameW = %ls (a real file)", me);
}

static void test_crt(void)
{
    char line[128];
    FILE *f = fopen(P("crt.txt"), "w");
    CHECK(f != NULL, "fopen w");
    if (!f) return;
    for (int i = 0; i < 100; i++) fprintf(f, "line %d of %s\n", i, "the file");
    fputs("last\n", f);
    CHECK(fclose(f) == 0, "fclose");
    struct stat sb;
    long expect = 0;
    for (int i = 0; i < 100; i++) expect += (long)strlen("line  of the file\r\n") + (i < 10 ? 1 : 2);
    expect += 6;
    CHECK(stat(P("crt.txt"), &sb) == 0 && sb.st_size == expect && S_ISREG(sb.st_mode), "stat: text mode wrote \\r\\n (%ld, want %ld)", (long)sb.st_size, expect);
    f = fopen(P("crt.txt"), "r");
    int lines = 0, ok = 1;
    while (fgets(line, sizeof line, f)) {
        char want[64];
        if (lines < 100) sprintf(want, "line %d of the file\n", lines); else strcpy(want, "last\n");
        if (strcmp(line, want)) ok = 0;
        lines++;
    }
    CHECK(ok && lines == 101 && feof(f), "fgets reads \\n lines back (%d)", lines);
    CHECK(fseek(f, 0, SEEK_END) == 0 && ftell(f) == expect, "fseek/ftell end");
    CHECK(fseek(f, 6, SEEK_SET) == 0 && fgetc(f) == ' ' && ftell(f) == 7, "fseek/fgetc/ftell");
    CHECK(ungetc('X', f) == 'X' && fgetc(f) == 'X' && fgetc(f) == 'o', "ungetc");
    fclose(f);
    f = fopen(P("crt.txt"), "rb");
    char raw[32] = {0};
    CHECK(fread(raw, 1, 20, f) == 20 && !memcmp(raw, "line 0 of the file\r\n", 20), "binary read sees \\r\\n");
    fclose(f);
    f = fopen(P("crt.txt"), "a");
    fprintf(f, "appended %d\n", 42);
    fclose(f);
    f = fopen(P("crt.txt"), "r");
    fseek(f, -13, SEEK_END);
    CHECK(fgets(line, sizeof line, f) && !strcmp(line, "appended 42\n"), "append mode (%s)", line);
    fclose(f);
    f = fopen(P("crt.txt"), "r+b");
    fseek(f, 0, SEEK_SET);
    fwrite("LINE", 1, 4, f);
    fseek(f, 0, SEEK_SET);
    CHECK(fread(raw, 1, 6, f) == 6 && !memcmp(raw, "LINE 0", 6), "r+b: write then read");
    fclose(f);
    CHECK(fopen(P("missing.txt"), "r") == NULL && errno == ENOENT, "fopen missing -> ENOENT");
    CHECK(rename(P("crt.txt"), P("crt2.txt")) == 0 && remove(P("crt2.txt")) == 0 && remove(P("crt2.txt")) == -1 && errno == ENOENT, "rename / remove");

    int fd = _open(P("low.bin"), _O_CREAT | _O_RDWR | _O_BINARY, _S_IREAD | _S_IWRITE);
    CHECK(fd >= 3, "_open");
    CHECK(_write(fd, "0123456789", 10) == 10 && _lseek(fd, 3, SEEK_SET) == 3 && _read(fd, line, 4) == 4 && !memcmp(line, "3456", 4), "_write/_lseek/_read");
    CHECK(_filelength(fd) == 10 && _tell(fd) == 7, "_filelength/_tell");
    struct _stat64 s64;
    CHECK(_fstat64(fd, &s64) == 0 && s64.st_size == 10, "_fstat64");
    CHECK(_close(fd) == 0 && _close(fd) == -1, "_close");
    CHECK(_mkdir(P("cdir")) == 0 && _mkdir(P("cdir")) == -1 && errno == EEXIST, "_mkdir");
    struct _finddata_t fdd;
    intptr_t fh = _findfirst(P("*.bin"), &fdd);
    CHECK(fh != -1 && !strcmp(fdd.name, "low.bin") && fdd.size == 10 && _findnext(fh, &fdd) == -1, "_findfirst/_findnext");
    _findclose(fh);
    char cwd[MAX_PATH], old[MAX_PATH];
    _getcwd(old, sizeof old);
    CHECK(_chdir(P("cdir")) == 0 && _getcwd(cwd, sizeof cwd) && !_stricmp(cwd, P("cdir")), "_chdir/_getcwd (%s)", cwd);
    _chdir(old);
    CHECK(_rmdir(P("cdir")) == 0 && _access(P("low.bin"), 0) == 0 && _unlink(P("low.bin")) == 0 && _access(P("low.bin"), 0) == -1, "_rmdir/_access/_unlink");
}

/* 3 MB in 64 KB pieces, read back in odd pieces through Win32 and stdio. */
static unsigned test_big(void)
{
    const size_t size = 3u << 20;
    unsigned char *b = malloc(size), *r = malloc(size);
    unsigned seed = 2024, crc = 0;
    fill(b, size, &seed);
    crc = crc32_(b, size, 0);
    HANDLE h = CreateFileW(W("big.bin"), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD n, t0 = GetTickCount();
    for (size_t off = 0; off < size; off += 65536) WriteFile(h, b + off, 65536, &n, NULL);
    CloseHandle(h);
    DWORD t1 = GetTickCount();
    h = CreateFileW(W("big.bin"), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    size_t got = 0;
    while (got < size && ReadFile(h, r + got, 100003, &n, NULL) && n) got += n;
    CloseHandle(h);
    DWORD t2 = GetTickCount();
    CHECK(got == size && crc32_(r, size, 0) == crc, "3 MB file read back (crc32 %08x)", crc);
    FILE *f = fopen(P("big.bin"), "rb");
    memset(r, 0, size);
    CHECK(f && fread(r, 1, size, f) == size && !memcmp(r, b, size), "3 MB through fread");
    if (f) fclose(f);
    printf("files: 3 MB written in %lu ms, read in %lu ms\n", t1 - t0, t2 - t1);
    DeleteFileW(W("big.bin"));
    free(b); free(r);
    return crc;
}

/* Two threads, two files, written at the same time in small pieces. */
static DWORD WINAPI writer(void *arg)
{
    int id = (int)(intptr_t)arg;
    char name[16];
    sprintf(name, "thread%d.bin", id);
    HANDLE h = CreateFileA(P(name), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    unsigned char chunk[4093];
    unsigned seed = (unsigned)id * 7919u;
    DWORD n;
    for (int i = 0; i < 256; i++) { fill(chunk, sizeof chunk, &seed); WriteFile(h, chunk, sizeof chunk, &n, NULL); }
    CloseHandle(h);
    return 0;
}
static void test_threads(void)
{
    HANDLE t[2];
    for (int i = 0; i < 2; i++) t[i] = CreateThread(NULL, 0, writer, (void *)(intptr_t)(i + 1), 0, NULL);
    WaitForMultipleObjects(2, t, TRUE, INFINITE);
    for (int i = 0; i < 2; i++) {
        CloseHandle(t[i]);
        char name[16];
        sprintf(name, "thread%d.bin", i + 1);
        FILE *f = fopen(P(name), "rb");
        unsigned char chunk[4093], back[4093];
        unsigned seed = (unsigned)(i + 1) * 7919u;
        int ok = f != NULL;
        for (int k = 0; ok && k < 256; k++) { fill(chunk, sizeof chunk, &seed); if (fread(back, 1, sizeof back, f) != sizeof back || memcmp(back, chunk, sizeof back)) ok = 0; }
        CHECK(ok && fgetc(f) == EOF, "thread %d's file is intact", i + 1);
        if (f) fclose(f);
        DeleteFileA(P(name));
    }
}

int main(int argc, char **argv)
{
    strcpy(base, argc > 1 ? argv[1] : "C:\\FTEST");
    MultiByteToWideChar(CP_UTF8, 0, base, -1, wbase, MAX_PATH);
    rmtree(base);
    CHECK(CreateDirectoryA(base, NULL), "CreateDirectory %s", base);
    test_win32();
    test_crt();
    unsigned crc = test_big();
    test_threads();
    rmtree(base);
    CHECK(GetFileAttributesA(base) == INVALID_FILE_ATTRIBUTES, "everything removed again");
    char keep[MAX_PATH];
    sprintf(keep, "%c:\\KEEP.TXT", base[0]);
    FILE *k = fopen(keep, "w");
    if (k) { fprintf(k, "kept by files.exe on %c:\n", base[0]); fclose(k); }
    if (!fails) printf("RESULT files OK checksum=%08x drive=%c\n", crc, base[0]);
    else printf("RESULT files FAILED %d\n", fails);
    return fails;
}
