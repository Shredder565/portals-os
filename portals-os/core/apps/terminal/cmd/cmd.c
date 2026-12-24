/*
 * cmd.exe - a small command interpreter for Portals Core's terminal window
 * (terminal.exe starts it; it also runs on the kernel's text console like any
 * console program). Built-in commands: cd, dir, type, echo, cls, copy, move /
 * ren, del, mkdir, rmdir, set, ver, date, time, title, start, help, exit, a
 * drive letter ("D:"). Anything else is a program: it is started with
 * CreateProcess and waited for ("start" does not wait). "cmd /c command" runs
 * one command, "cmd /k command" runs it and stays.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>

static int in_window;                       /* attached to a terminal window (VT sequences work) */

static char *skip(char *s) { while (*s == ' ' || *s == '\t') s++; return s; }
static void trim(char *s) { size_t n = strlen(s); while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0; }
static char *unquote(char *s) { s = skip(s); trim(s); size_t n = strlen(s); if (n >= 2 && s[0] == '"' && s[n - 1] == '"') { s[n - 1] = 0; s++; } return s; }
static void last_error(const char *what)
{
    DWORD e = GetLastError();
    const char *m = e == 2 ? "The system cannot find the file specified." : e == 3 ? "The system cannot find the path specified." :
                    e == 5 ? "Access is denied." : e == 183 || e == 80 ? "A file with that name already exists." :
                    e == 145 ? "The directory is not empty." : e == 32 ? "The file is being used by another process." : NULL;
    if (m) printf("%s\n", m); else printf("%s failed (error %lu).\n", what, e);
}
/* two arguments (quotes allowed) */
static int two(char *args, char **a, char **b)
{
    char *s = skip(args);
    if (!*s) return 0;
    if (*s == '"') { *a = ++s; while (*s && *s != '"') s++; } else { *a = s; while (*s && *s != ' ') s++; }
    if (*s) *s++ = 0;
    s = skip(s);
    if (!*s) return 1;
    *b = unquote(s);
    return 2;
}

static void cmd_dir(char *arg)
{
    char pat[MAX_PATH], full[MAX_PATH];
    WIN32_FIND_DATAA fd;
    arg = unquote(arg);
    snprintf(pat, sizeof pat, "%s", *arg ? arg : ".");
    DWORD at = GetFileAttributesA(pat);
    if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) { size_t n = strlen(pat); snprintf(pat + n, sizeof pat - n, "%s*", pat[n - 1] == '\\' ? "" : "\\"); }
    if (!GetFullPathNameA(pat, MAX_PATH, full, NULL)) strcpy(full, pat);
    char *slash = strrchr(full, '\\');
    if (slash) *slash = 0;
    printf(" Directory of %s%s\n\n", full, strlen(full) == 2 ? "\\" : "");
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) { printf("File Not Found\n"); return; }
    unsigned files = 0, dirs = 0;
    unsigned long long bytes = 0;
    do {
        SYSTEMTIME st;
        FILETIME lt;
        FileTimeToLocalFileTime(&fd.ftLastWriteTime, &lt);
        FileTimeToSystemTime(&lt, &st);
        unsigned long long size = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { printf("%04d-%02d-%02d  %02d:%02d    <DIR>          %s\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, fd.cFileName); dirs++; }
        else { printf("%04d-%02d-%02d  %02d:%02d    %14llu %s\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, size, fd.cFileName); files++; bytes += size; }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    printf("%16u File(s) %14llu bytes\n%16u Dir(s)\n", files, bytes, dirs);
}

static void cmd_type(char *arg)
{
    arg = unquote(arg);
    HANDLE f = CreateFileA(arg, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { last_error("type"); return; }
    char buf[4096];
    DWORD n;
    while (ReadFile(f, buf, sizeof buf, &n, NULL) && n) fwrite(buf, 1, n, stdout);
    CloseHandle(f);
    printf("\n");
}

static int run_program(char *line, int wait)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    fflush(stdout);
    if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        char name[128];
        int n = 0;
        for (char *p = line; *p && *p != ' ' && n < 127; p++) name[n++] = *p;
        name[n] = 0;
        if (GetLastError() == 2 || GetLastError() == 3) printf("'%s' is not recognized as an internal or external command,\noperable program or batch file.\n", name);
        else last_error(name);
        return -1;
    }
    DWORD code = 0;
    if (wait) { WaitForSingleObject(pi.hProcess, INFINITE); GetExitCodeProcess(pi.hProcess, &code); }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

/* returns 0 to leave */
static int execute(char *line)
{
    line = skip(line);
    trim(line);
    if (!*line) return 1;
    if (*line == '@') line++;
    char cmd[32];
    int n = 0;
    char *p = line;
    while (*p && *p != ' ' && *p != '\t' && *p != '\\' && *p != '.' && *p != '/' && n < 31) cmd[n++] = (char)tolower((unsigned char)*p++);
    cmd[n] = 0;
    if (*p == '\\' || (*p == '.' && strcmp(cmd, "cd") && strcmp(cmd, "echo"))) cmd[0] = 0;       /* a path or a file name: a program */
    char *arg = skip(p);
    if (isalpha((unsigned char)line[0]) && line[1] == ':' && !line[2]) {                           /* "D:" */
        char root[4] = { line[0], ':', '\\', 0 };
        if (!SetCurrentDirectoryA(root)) printf("The system cannot find the drive specified.\n");
        return 1;
    }
    if (!strcmp(cmd, "exit")) return 0;
    if (!strcmp(cmd, "cd") || !strcmp(cmd, "chdir")) {
        char cur[MAX_PATH];
        if (*p == '.') arg = p;
        arg = unquote(arg);
        if (!*arg) { GetCurrentDirectoryA(MAX_PATH, cur); printf("%s\n", cur); }
        else if (!SetCurrentDirectoryA(arg)) printf("The system cannot find the path specified.\n");
    }
    else if (!strcmp(cmd, "dir")) cmd_dir(arg);
    else if (!strcmp(cmd, "type")) cmd_type(arg);
    else if (!strcmp(cmd, "echo")) { if (*p == '.') printf("\n"); else if (!*arg) printf("ECHO is on.\n"); else printf("%s\n", arg); }
    else if (!strcmp(cmd, "cls")) { if (in_window) printf("\x1b[2J\x1b[H"); else printf("\n"); }
    else if (!strcmp(cmd, "ver")) {
        OSVERSIONINFOA v;
        v.dwOSVersionInfoSize = sizeof v;
        GetVersionExA(&v);
        printf("\nPortals Core [Windows compatibility %lu.%lu.%lu]\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    }
    else if (!strcmp(cmd, "mkdir") || !strcmp(cmd, "md")) { if (!CreateDirectoryA(unquote(arg), NULL)) last_error("mkdir"); }
    else if (!strcmp(cmd, "rmdir") || !strcmp(cmd, "rd")) { if (!RemoveDirectoryA(unquote(arg))) last_error("rmdir"); }
    else if (!strcmp(cmd, "del") || !strcmp(cmd, "erase")) { if (!DeleteFileA(unquote(arg))) last_error("del"); }
    else if (!strcmp(cmd, "copy")) {
        char *a = NULL, *b = NULL, dst[MAX_PATH];
        if (two(arg, &a, &b) < 2) { printf("The syntax of the command is incorrect.\n"); return 1; }
        snprintf(dst, sizeof dst, "%s", b);
        DWORD at = GetFileAttributesA(b);
        if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) { const char *nm = strrchr(a, '\\'); snprintf(dst, sizeof dst, "%s\\%s", b, nm ? nm + 1 : a); }
        if (CopyFileA(a, dst, FALSE)) printf("        1 file(s) copied.\n"); else last_error("copy");
    }
    else if (!strcmp(cmd, "move") || !strcmp(cmd, "ren") || !strcmp(cmd, "rename")) {
        char *a = NULL, *b = NULL;
        if (two(arg, &a, &b) < 2) { printf("The syntax of the command is incorrect.\n"); return 1; }
        if (MoveFileA(a, b)) { if (cmd[0] == 'm') printf("        1 file(s) moved.\n"); } else last_error(cmd);
    }
    else if (!strcmp(cmd, "set")) {
        char *eq = strchr(arg, '=');
        if (eq) { *eq = 0; SetEnvironmentVariableA(arg, eq[1] ? eq + 1 : NULL); }
        else {
            char *env = GetEnvironmentStringsA();
            size_t al = strlen(arg);
            for (char *e = env; e && *e; e += strlen(e) + 1) if (!al || !_strnicmp(e, arg, al)) printf("%s\n", e);
            if (env) FreeEnvironmentStringsA(env);
        }
    }
    else if (!strcmp(cmd, "date") || !strcmp(cmd, "time")) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        if (cmd[0] == 'd') printf("The current date is: %04d-%02d-%02d\n", st.wYear, st.wMonth, st.wDay);
        else printf("The current time is: %02d:%02d:%02d\n", st.wHour, st.wMinute, st.wSecond);
    }
    else if (!strcmp(cmd, "title")) { if (in_window) printf("\x1b]0;%s\x07", arg); }
    else if (!strcmp(cmd, "start")) { if (*arg) run_program(arg, 0); }
    else if (!strcmp(cmd, "tasklist") || !strcmp(cmd, "taskkill")) {
        /* tasklist; taskkill /pid N | /im name.exe */
        typedef HANDLE (WINAPI *snap_fn)(DWORD, DWORD);
        typedef struct { DWORD dwSize, cntUsage, th32ProcessID; ULONG_PTR th32DefaultHeapID; DWORD th32ModuleID, cntThreads, th32ParentProcessID; LONG pcPriClassBase; DWORD dwFlags; char szExeFile[260]; } PE32;
        typedef BOOL (WINAPI *next_fn)(HANDLE, PE32 *);
        HMODULE k = GetModuleHandleA("kernel32.dll");
        snap_fn snap = (snap_fn)(void *)GetProcAddress(k, "CreateToolhelp32Snapshot");
        next_fn first = (next_fn)(void *)GetProcAddress(k, "Process32First"), next = (next_fn)(void *)GetProcAddress(k, "Process32Next");
        char *a = NULL, *b = NULL;
        int kill = cmd[4] == 'k', na = kill ? two(arg, &a, &b) : 0, done = 0;
        DWORD want_pid = kill && na == 2 && !_stricmp(a, "/pid") ? (DWORD)atoi(b) : 0;
        const char *want_name = kill && na == 2 && !_stricmp(a, "/im") ? b : NULL;
        if (kill && !want_pid && !want_name) { printf("Usage: TASKKILL /PID number | /IM name.exe\n"); return 1; }
        HANDLE s = snap && first && next ? snap(2 /* TH32CS_SNAPPROCESS */, 0) : INVALID_HANDLE_VALUE;
        if (s == INVALID_HANDLE_VALUE) { printf("The process list is not available.\n"); return 1; }
        PE32 pe;
        pe.dwSize = sizeof pe;
        if (!kill) printf("Image Name                     PID  Threads\n========================= ======== ========\n");
        for (BOOL ok = first(s, &pe); ok; ok = next(s, &pe)) {
            if (!kill) { printf("%-25s %8lu %8lu\n", pe.szExeFile, pe.th32ProcessID, pe.cntThreads); continue; }
            if ((want_pid && pe.th32ProcessID == want_pid) || (want_name && !_stricmp(pe.szExeFile, want_name))) {
                HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                if (h && TerminateProcess(h, 1)) { printf("SUCCESS: The process \"%s\" with PID %lu has been terminated.\n", pe.szExeFile, pe.th32ProcessID); done++; }
                else printf("ERROR: The process \"%s\" with PID %lu could not be terminated.\n", pe.szExeFile, pe.th32ProcessID);
                if (h) CloseHandle(h);
            }
        }
        CloseHandle(s);
        if (kill && !done) printf("ERROR: The process was not found.\n");
    }
    else if (!strcmp(cmd, "help")) {
        printf("Built-in commands:\n"
               "  CD [dir]      DIR [path]     TYPE file      ECHO text      CLS\n"
               "  COPY a b      MOVE a b       REN a b        DEL file\n"
               "  MKDIR dir     RMDIR dir      SET [n=v]      VER   DATE   TIME\n"
               "  TITLE text    START program  HELP           EXIT\n"
               "  TASKLIST      TASKKILL /PID n | /IM name.exe\n"
               "Anything else runs a program from the current folder or C:\\PORTALS\\APPS.\n");
    }
    else run_program(line, 1);
    return 1;
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    HMODULE k = GetModuleHandleA("kernel32.dll");
    typedef HWND (WINAPI *gcw_fn)(void);
    gcw_fn gcw = (gcw_fn)(void *)GetProcAddress(k, "GetConsoleWindow");
    in_window = gcw && gcw() != NULL;
    setvbuf(stdout, NULL, _IONBF, 0);
    /* cmd /c command   cmd /k command */
    char *cl = GetCommandLineA(), line[1024];
    cl = skip(cl);
    if (*cl == '"') { cl++; while (*cl && *cl != '"') cl++; if (*cl) cl++; } else while (*cl && *cl != ' ') cl++;
    cl = skip(cl);
    if ((cl[0] == '/' || cl[0] == '-') && (cl[1] == 'c' || cl[1] == 'C' || cl[1] == 'k' || cl[1] == 'K')) {
        int keep = cl[1] == 'k' || cl[1] == 'K';
        snprintf(line, sizeof line, "%s", skip(cl + 2));
        if (!execute(line) || !keep) return 0;
    } else {
        OSVERSIONINFOA v;
        v.dwOSVersionInfoSize = sizeof v;
        GetVersionExA(&v);
        printf("Portals Core [Windows compatibility %lu.%lu.%lu]\nType HELP for the list of commands.\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    }
    for (;;) {
        char cur[MAX_PATH];
        GetCurrentDirectoryA(MAX_PATH, cur);
        printf("\n%s>", cur);
        fflush(stdout);
        if (!fgets(line, sizeof line, stdin)) break;
        if (!execute(line)) break;
    }
    return 0;
}
