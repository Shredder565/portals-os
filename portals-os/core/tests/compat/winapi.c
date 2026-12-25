/* winapi.c - assorted families: file information classes, rename and delete by handle, dates and numbers
 * as text, console modes and key events, the C runtime's _spawn, _popen, _getch and time functions. */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <process.h>
#include <conio.h>
#include <io.h>
#include <fcntl.h>
#include <sys/utime.h>
#include <sys/stat.h>
#include <time.h>
#include "t.h"

static volatile LONG ctrl;
static BOOL WINAPI on_ctrl(DWORD ev) { ctrl = (LONG)ev + 1; return TRUE; }

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "ctrl")) {            /* child: told Ctrl+Break by its parent */
        SetConsoleCtrlHandler(on_ctrl, TRUE);
        printf("ready\n"); fflush(stdout);
        for (int i = 0; i < 500 && !ctrl; i++) Sleep(10);
        return ctrl == 2 ? 33 : 1;
    }
    if (argc > 1) return atoi(argv[1]);
    WCHAR w[200];
    char s[300];
    DWORD n;
    /* files by handle */
    HANDLE f = CreateFileA("C:\\WINAPI.TMP", GENERIC_READ | GENERIC_WRITE | DELETE, 7, NULL, CREATE_ALWAYS, 0, NULL);
    CHECK(f != INVALID_HANDLE_VALUE && WriteFile(f, "12345", 5, &n, NULL));
    FILE_STANDARD_INFO st;
    FILE_ID_INFO id;
    BYTE nm[600];
    CHECK(GetFileInformationByHandleEx(f, FileStandardInfo, &st, sizeof st) && st.EndOfFile.QuadPart == 5 && !st.Directory);
    CHECK(GetFileInformationByHandleEx(f, FileIdInfo, &id, sizeof id));
    CHECK(GetFileInformationByHandleEx(f, FileNameInfo, nm, sizeof nm) && !_wcsnicmp(((FILE_NAME_INFO *)nm)->FileName, L"\\WINAPI.TMP", 11));
    CHECK(GetFinalPathNameByHandleW(f, w, 200, 0) && !_wcsicmp(w, L"\\\\?\\C:\\WINAPI.TMP"));
    FILE_RENAME_INFO *ri = calloc(1, sizeof *ri + 100);
    wcscpy(ri->FileName, L"C:\\WINAPI2.TMP");
    ri->FileNameLength = 28; ri->ReplaceIfExists = TRUE;
    CHECK(SetFileInformationByHandle(f, FileRenameInfo, ri, (DWORD)sizeof *ri + 28));
    CHECK(GetFileAttributesW(L"\\\\?\\C:\\WINAPI2.TMP") != INVALID_FILE_ATTRIBUTES && GetFileAttributesA("C:\\WINAPI.TMP") == INVALID_FILE_ATTRIBUTES);
    FILE_DISPOSITION_INFO di = { TRUE };
    CHECK(SetFileInformationByHandle(f, FileDispositionInfo, &di, sizeof di));
    CloseHandle(f);
    CHECK(GetFileAttributesA("C:\\WINAPI2.TMP") == INVALID_FILE_ATTRIBUTES);
    /* dates and numbers */
    SYSTEMTIME t = { 2024, 2, 0, 29, 15, 4, 9, 0 };
    CHECK(GetDateFormatW(LOCALE_USER_DEFAULT, 0, &t, L"dddd, d. MMMM yyyy 'at'", w, 200) && !wcscmp(w, L"Thursday, 29. February 2024 at"));
    CHECK(GetTimeFormatA(LOCALE_USER_DEFAULT, 0, &t, "hh:mm:ss tt|H", s, sizeof s) == 15 && !strcmp(s, "03:04:09 PM|15"));
    t.wDay = 30;
    CHECK(!GetDateFormatA(LOCALE_USER_DEFAULT, 0, &t, NULL, s, sizeof s) && GetLastError() == ERROR_INVALID_PARAMETER);
    CHECK(GetNumberFormatW(LOCALE_USER_DEFAULT, 0, L"-1234567.895", NULL, w, 200) && !wcscmp(w, L"-1,234,567.90"));
    FILETIME ft, ft2;
    WORD dd, dt;
    t.wDay = 28;
    CHECK(SystemTimeToFileTime(&t, &ft) && FileTimeToDosDateTime(&ft, &dd, &dt) && DosDateTimeToFileTime(dd, dt, &ft2) && ((*(ULONGLONG *)&ft2 - *(ULONGLONG *)&ft) <= 20000000));
    CHECK(WideCharToMultiByte(CP_ACP, 0, L"x", 1, s, 10, "_", (BOOL *)&n) == 1 && !n);
    SetEnvironmentVariableA("=X:", "X:\\a");
    CHECK(GetEnvironmentVariableA("=X:", s, sizeof s) == 4);
    /* a private heap and its end */
    MEMORYSTATUSEX m1 = { sizeof m1 }, m2 = { sizeof m2 };
    GlobalMemoryStatusEx(&m1);
    for (int k = 0; k < 8; k++) {
        HANDLE hp = HeapCreate(0, 0, 0);
        char *b = NULL;
        for (int i = 0; i < 64; i++) b = HeapAlloc(hp, HEAP_ZERO_MEMORY, 200000);
        CHECK(b && HeapSize(hp, 0, b) == 200000 && !b[199999]);
        b[0] = 9;
        b = HeapReAlloc(hp, HEAP_ZERO_MEMORY, b, 500000);
        CHECK(b && b[0] == 9 && !b[499999] && HeapFree(hp, 0, b) && HeapDestroy(hp));
    }
    GlobalMemoryStatusEx(&m2);
    CHECK(m2.ullAvailPageFile + (20 << 20) > m1.ullAvailPageFile);
    /* console input: key events both ways */
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;
    CHECK(GetConsoleMode(in, &mode) && (mode & ENABLE_LINE_INPUT));
    CHECK(SetConsoleMode(in, ENABLE_PROCESSED_INPUT) && GetConsoleMode(in, &n) && n == ENABLE_PROCESSED_INPUT);
    CHECK(!SetConsoleMode(in, ENABLE_ECHO_INPUT));          /* echo needs line input */
    INPUT_RECORD r[3];
    memset(r, 0, sizeof r);
    for (int i = 0; i < 3; i++) { r[i].EventType = KEY_EVENT; r[i].Event.KeyEvent.bKeyDown = TRUE; r[i].Event.KeyEvent.wRepeatCount = 1; }
    r[0].Event.KeyEvent.uChar.UnicodeChar = 'q'; r[0].Event.KeyEvent.wVirtualKeyCode = 'Q';
    r[1].Event.KeyEvent.wVirtualKeyCode = VK_UP; r[1].Event.KeyEvent.wVirtualScanCode = 0x48; r[1].Event.KeyEvent.dwControlKeyState = ENHANCED_KEY;
    r[2].Event.KeyEvent.uChar.UnicodeChar = 'z';
    FlushConsoleInputBuffer(in);
    CHECK(WriteConsoleInputW(in, r, 3, &n) && n == 3 && GetNumberOfConsoleInputEvents(in, &n) && n == 3);
    CHECK(_kbhit() && _getch() == 'q' && _getch() == 0xE0 && _getch() == 0x48);
    CHECK(ReadConsoleInputW(in, r, 3, &n) && n == 1 && r[0].Event.KeyEvent.uChar.UnicodeChar == 'z');
    SetConsoleMode(in, mode);
    /* the C runtime: programs, pipes, times */
    CHECK(_spawnlp(_P_WAIT, "winapi", "winapi", "17", NULL) == 17);
    CHECK(system("exit 9") == 9);
    FILE *p = _popen("echo through a pipe", "r");
    CHECK(p && fgets(s, sizeof s, p) && !strncmp(s, "through a pipe", 14) && _pclose(p) == 0);
    int fd = _open("C:\\CRT.TMP", _O_CREAT | _O_TRUNC | _O_RDWR | _O_BINARY, 0600);
    struct __utimbuf64 ub = { 1000000000, 1000000000 };
    struct _stat64 sb;
    _write(fd, "abc", 3); _close(fd);
    CHECK(_utime64("C:\\CRT.TMP", &ub) == 0 && _stat64("C:\\CRT.TMP", &sb) == 0 && sb.st_mtime == 1000000000 && sb.st_size == 3);
    CHECK(_chmod("C:\\CRT.TMP", _S_IREAD) == 0 && remove("C:\\CRT.TMP") != 0 && _chmod("C:\\CRT.TMP", _S_IREAD | _S_IWRITE) == 0 && remove("C:\\CRT.TMP") == 0);
    time_t now = 86400 * 365;
    struct tm *lt = localtime(&now);
    CHECK(lt && mktime(lt) == now);
    /* Ctrl+Break for a child: its handler runs */
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE pr, pw;
    CreatePipe(&pr, &pw, &sa, 0);
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = si.hStdError = pw; si.hStdInput = in;
    snprintf(s, sizeof s, "\"%s\" ctrl", argv[0]);
    CHECK(CreateProcessA(NULL, s, NULL, NULL, TRUE, CREATE_NEW_PROCESS_GROUP, NULL, NULL, &si, &pi));
    CloseHandle(pw);
    ReadFile(pr, s, sizeof s, &n, NULL);
    CHECK(GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pi.dwProcessId));
    CHECK(WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess, &n) && n == 33);
    DONE("winapi");
}
