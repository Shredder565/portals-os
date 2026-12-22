/* dirwatch.c - folder change notices on Portals: ReadDirectoryChangesW
 * (synchronous, with an OVERLAPPED + event, subtree, CancelIo) and
 * FindFirst/Next/CloseChangeNotification.   dirwatch D:\WATCH */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int fails;
static char base[MAX_PATH];
#define CHECK(c, ...) do { if (c) { printf("ok   "); printf(__VA_ARGS__); printf("\n"); } \
    else { printf("FAIL dirwatch: "); printf(__VA_ARGS__); printf(" (error %lu)\n", GetLastError()); fails++; } } while (0)

static void touch(const char *name, const char *data)
{
    char p[MAX_PATH];
    sprintf(p, "%s\\%s", base, name);
    HANDLE h = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD n;
    if (h != INVALID_HANDLE_VALUE) { if (data) WriteFile(h, data, (DWORD)strlen(data), &n, NULL); CloseHandle(h); }
}

static DWORD WINAPI maker(void *arg) { (void)arg; Sleep(300); touch("made by a thread.txt", NULL); return 0; }

/* Is there a record (action, name) in the buffer, after *from? */
static int has(const BYTE *buf, DWORD n, DWORD action, const char *name)
{
    WCHAR w[MAX_PATH];
    int wl = MultiByteToWideChar(CP_UTF8, 0, name, -1, w, MAX_PATH) - 1;
    for (DWORD off = 0; n && off < n; ) {
        const FILE_NOTIFY_INFORMATION *r = (const FILE_NOTIFY_INFORMATION *)(buf + off);
        if (r->Action == action && r->FileNameLength == (DWORD)wl * 2 && !memcmp(r->FileName, w, wl * 2)) return 1;
        if (!r->NextEntryOffset) break;
        off += r->NextEntryOffset;
    }
    return 0;
}

static void dump(const BYTE *buf, DWORD n)
{
    for (DWORD off = 0; n && off < n; ) {
        const FILE_NOTIFY_INFORMATION *r = (const FILE_NOTIFY_INFORMATION *)(buf + off);
        char s[MAX_PATH];
        int k = WideCharToMultiByte(CP_UTF8, 0, r->FileName, (int)(r->FileNameLength / 2), s, sizeof s - 1, NULL, NULL);
        s[k] = 0;
        printf("     record: action %lu \"%s\"\n", r->Action, s);
        if (!r->NextEntryOffset) break;
        off += r->NextEntryOffset;
    }
}

int main(int argc, char **argv)
{
    strcpy(base, argc > 1 ? argv[1] : "D:\\WATCH");
    CreateDirectoryA(base, NULL);
    HANDLE d = CreateFileA(base, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    CHECK(d != INVALID_HANDLE_VALUE, "open %s as a directory", base);
    static BYTE buf[8192];
    DWORD n = 0;

    /* 1. synchronous: blocks until another thread makes a file */
    HANDLE t = CreateThread(NULL, 0, maker, NULL, 0, NULL);
    BOOL ok = ReadDirectoryChangesW(d, buf, sizeof buf, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE, &n, NULL, NULL);
    CHECK(ok && n > 0 && has(buf, n, FILE_ACTION_ADDED, "made by a thread.txt"), "synchronous read: ADDED \"made by a thread.txt\" (%lu bytes)", n);
    if (!ok || !n) dump(buf, n);
    WaitForSingleObject(t, INFINITE);

    /* 2. changes are kept between calls: rename, write, delete, then one read gets them all */
    char a[MAX_PATH], b[MAX_PATH];
    sprintf(a, "%s\\made by a thread.txt", base); sprintf(b, "%s\\renamed.txt", base);
    MoveFileA(a, b);
    touch("written.txt", "some data");
    DeleteFileA(b);
    ok = ReadDirectoryChangesW(d, buf, sizeof buf, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE, &n, NULL, NULL);
    CHECK(ok && has(buf, n, FILE_ACTION_RENAMED_OLD_NAME, "made by a thread.txt") && has(buf, n, FILE_ACTION_RENAMED_NEW_NAME, "renamed.txt") &&
          has(buf, n, FILE_ACTION_ADDED, "written.txt") && has(buf, n, FILE_ACTION_MODIFIED, "written.txt") && has(buf, n, FILE_ACTION_REMOVED, "renamed.txt"),
          "queued: RENAMED_OLD/NEW, ADDED + MODIFIED (a write), REMOVED");
    if (!ok) dump(buf, n);

    /* 3. OVERLAPPED with an event: pending until something happens */
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    ok = ReadDirectoryChangesW(d, buf, sizeof buf, TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME, NULL, &ov, NULL);
    CHECK(ok && WaitForSingleObject(ov.hEvent, 200) == WAIT_TIMEOUT, "overlapped read is pending (event not set yet)");
    char sub[MAX_PATH];
    sprintf(sub, "%s\\sub", base);
    CreateDirectoryA(sub, NULL);
    CHECK(WaitForSingleObject(ov.hEvent, 5000) == WAIT_OBJECT_0 && GetOverlappedResult(d, &ov, &n, FALSE) && n > 0 &&
          has(buf, n, FILE_ACTION_ADDED, "sub"), "overlapped completion: event set, GetOverlappedResult gives ADDED \"sub\" (%lu bytes)", n);

    /* 4. subtree: a file inside the new folder comes as "sub\deep.txt" */
    ResetEvent(ov.hEvent);
    ok = ReadDirectoryChangesW(d, buf, sizeof buf, TRUE, FILE_NOTIFY_CHANGE_FILE_NAME, NULL, &ov, NULL);
    touch("sub\\deep.txt", NULL);
    CHECK(ok && GetOverlappedResult(d, &ov, &n, TRUE) && has(buf, n, FILE_ACTION_ADDED, "sub\\deep.txt"), "subtree: ADDED \"sub\\deep.txt\"");

    /* 5. CancelIo ends a pending read */
    ok = ReadDirectoryChangesW(d, buf, sizeof buf, TRUE, FILE_NOTIFY_CHANGE_FILE_NAME, NULL, &ov, NULL);
    CancelIo(d);
    CHECK(ok && !GetOverlappedResult(d, &ov, &n, TRUE) && GetLastError() == ERROR_OPERATION_ABORTED, "CancelIo: ERROR_OPERATION_ABORTED");
    CloseHandle(d);

    /* 6. FindFirstChangeNotification: a waitable handle */
    HANDLE c = FindFirstChangeNotificationA(base, TRUE, FILE_NOTIFY_CHANGE_FILE_NAME);
    CHECK(c != INVALID_HANDLE_VALUE && WaitForSingleObject(c, 0) == WAIT_TIMEOUT, "FindFirstChangeNotification: not signalled yet");
    touch("sub\\another.txt", NULL);
    CHECK(WaitForSingleObject(c, 2000) == WAIT_OBJECT_0, "signalled after a file was made in a subfolder");
    CHECK(FindNextChangeNotification(c) && WaitForSingleObject(c, 100) == WAIT_TIMEOUT, "FindNextChangeNotification re-arms it");
    sprintf(a, "%s\\sub\\another.txt", base);
    DeleteFileA(a);
    CHECK(WaitForSingleObject(c, 2000) == WAIT_OBJECT_0, "signalled again after a delete");
    CHECK(FindCloseChangeNotification(c), "FindCloseChangeNotification");

    printf("RESULT dirwatch %s\n", fails ? "FAILED" : "OK");
    return fails;
}
