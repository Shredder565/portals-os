/*
 * cmd.exe - a small command interpreter for Portals Core's terminal window
 * (terminal.exe starts it; it also runs on the kernel's text console like any
 * console program). Built-in commands: cd, dir, type, echo, cls, copy, move /
 * ren, del, mkdir, rmdir, set, ver, date, time, title, start, help, exit, a
 * drive letter ("D:"). Anything else is a program: it is started with
 * CreateProcess and waited for ("start" does not wait). "cmd /c command" runs
 * one command, "cmd /k command" runs it and stays.
 *
 * Command lines as programs like make, ninja or npm write them: a & b, a && b,
 * a || b, a | b, ( ... ), > >> < 2> 2>&1, %VAR%, ^ before a special character;
 * if [not] errorlevel n / exist name / a==b, for %x in (...) do, for /l; and
 * batch files (.bat, .cmd) with labels, goto, call, shift, exit /b, %0..%9 and %*.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <io.h>
#include <fcntl.h>

static int rc;                              /* ERRORLEVEL */
static int in_window;                       /* attached to a terminal window (VT sequences work) */

static char *skip(char *s) { while (*s == ' ' || *s == '\t') s++; return s; }
static void trim(char *s) { size_t n = strlen(s); while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0; }
static char *unquote(char *s) { s = skip(s); trim(s); size_t n = strlen(s); if (n >= 2 && s[0] == '"' && s[n - 1] == '"') { s[n - 1] = 0; s++; } return s; }
static void last_error(const char *what)
{
    DWORD e = GetLastError();
    rc = 1;
    const char *m = e == 2 ? "The system cannot find the file specified." : e == 3 ? "The system cannot find the path specified." :
                    e == 5 ? "Access is denied." : e == 183 || e == 80 ? "A file with that name already exists." :
                    e == 145 ? "The directory is not empty." : e == 32 ? "The file is being used by another process." : NULL;
    fflush(stdout);
    if (m) fprintf(stderr, "%s\n", m); else fprintf(stderr, "%s failed (error %lu).\n", what, e);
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
}

static int spawn(const char *app, char *line, HANDLE *proc)
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE); si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE); si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    fflush(stdout);
    if (!CreateProcessA(app, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    *proc = pi.hProcess;
    return 1;
}
static int run_batch(const char *file, char *args);
/* the program a command line names: 1 = a program (path), 2 = a batch file (path) */
static int find_command(const char *line, char *path, char **rest)
{
    char name[MAX_PATH];
    int n = 0;
    const char *p = line;
    if (*p == '"') { p++; while (*p && *p != '"' && n < MAX_PATH - 1) name[n++] = *p++; if (*p) p++; }
    else while (*p && *p != ' ' && *p != '\t' && *p != '/' && n < MAX_PATH - 1) name[n++] = *p++;
    if (*p == '/' && n && (name[n - 1] == ':' || name[n - 1] == '.' || (n > 1 && strchr(name, '\\')) || p[1] != ' ')) {      /* D:/x/y.exe, ./x: not a switch */
        const char *q = p;
        int m = n;
        while (*q && *q != ' ' && *q != '\t' && m < MAX_PATH - 1) name[m++] = *q++;
        name[m] = 0;
        if (GetFileAttributesA(name) != INVALID_FILE_ATTRIBUTES) { p = q; n = m; }
        else { strcat(name, ".exe"); if (GetFileAttributesA(name) != INVALID_FILE_ATTRIBUTES) { p = q; n = m; } }
    }
    name[n] = 0;
    for (char *c = name; *c; c++) if (*c == '/') *c = '\\';
    *rest = (char *)p;
    static const char *const ext[] = { ".com", ".exe", ".bat", ".cmd" };
    const char *base = strrchr(name, '\\');
    int dotted = strrchr(base ? base : name, '.') != NULL, r = 0;
    if (dotted) r = SearchPathA(NULL, name, NULL, MAX_PATH, path, NULL) != 0;
    for (int i = 0; i < 4 && !r; i++) r = SearchPathA(NULL, name, ext[i], MAX_PATH, path, NULL) != 0;
    if (!r) return 0;
    size_t l = strlen(path);
    return l > 4 && (!_stricmp(path + l - 4, ".bat") || !_stricmp(path + l - 4, ".cmd")) ? 2 : 1;
}
static int run_program(char *line, int wait)
{
    char path[MAX_PATH], *rest;
    HANDLE h;
    int kind = find_command(line, path, &rest);
    if (kind == 2 && wait) return run_batch(path, skip(rest));
    if (!kind || !spawn(path, line, &h)) {
        if (!kind || GetLastError() == 2 || GetLastError() == 3) {
            char name[128];
            int n = 0, q = *line == '"';
            for (char *p = line + q; *p && (q ? *p != '"' : *p != ' ') && n < 127; p++) name[n++] = *p;
            name[n] = 0;
            fflush(stdout);
            fprintf(stderr, "'%s' is not recognized as an internal or external command,\noperable program or batch file.\n", name);
            return 9009;
        }
        last_error(path);
        return 1;
    }
    DWORD code = 0;
    if (wait) { WaitForSingleObject(h, INFINITE); GetExitCodeProcess(h, &code); }
    CloseHandle(h);
    return (int)code;
}

/* ---- batch files ---- */
typedef struct batch { struct batch *up; char *text, *at; char *arg[64]; char all[1024], file[MAX_PATH]; int shift, quit; } batch;
static batch *bat;
static int echo_on = 1, leaving;

/* %VAR% %1 %* %% (and %x of a for loop: for_var) */
static char for_var; static const char *for_val;
static void expand(const char *s, char *o, size_t n)
{
    size_t k = 0;
    char num[MAX_PATH];
    while (*s && k + 1 < n) {
        if (*s != '%') { o[k++] = *s++; continue; }
        const char *v = NULL;
        if (bat && s[1] == '%') { if (for_var && s[2] == for_var) { v = for_val; s += 3; } else { o[k++] = '%'; s += 2; continue; } }
        else if (for_var && s[1] == for_var) { v = for_val; s += 2; }
        else if (bat && (isdigit((unsigned char)s[1]) || s[1] == '*' || s[1] == '~')) {
            int tilde = s[1] == '~', dp = 0;
            if (tilde) { s++; while (s[1] && strchr("dpnxf", s[1])) { if (s[1] == 'd' || s[1] == 'p') dp = 1; s++; } }
            if (s[1] == '*') v = bat->all;
            else { int i = s[1] - '0' + (s[1] == '0' ? 0 : bat->shift); v = i >= 0 && i < 64 && bat->arg[i] ? bat->arg[i] : ""; }
            snprintf(num, sizeof num, "%s", v);
            if (tilde) {
                char *u = unquote(num);
                memmove(num, u, strlen(u) + 1);
                if (dp) { char full[MAX_PATH]; if (GetFullPathNameA(num, MAX_PATH, full, NULL)) { char *b = strrchr(full, '\\'); if (b) b[1] = 0; strcpy(num, full); } }
            }
            v = num;
            s += 2;
        }
        else {
            const char *e = strchr(s + 1, '%');
            char name[128];
            size_t l = e ? (size_t)(e - s - 1) : 0;
            if (!e || !l || l > 127) { o[k++] = *s++; continue; }
            memcpy(name, s + 1, l); name[l] = 0;
            v = getenv(name);
            if (!v && !_stricmp(name, "ERRORLEVEL")) { snprintf(num, sizeof num, "%d", rc); v = num; }
            if (!v && !_stricmp(name, "CD")) { GetCurrentDirectoryA(MAX_PATH, num); v = num; }
            if (!v) { if (bat) { s = e + 1; } else { o[k++] = *s++; } continue; }
            s = e + 1;
        }
        while (v && *v && k + 1 < n) o[k++] = *v++;
    }
    o[k] = 0;
}

static void run_line(char *s);
static void delete_tree(const char *dir)
{
    char p[MAX_PATH];
    WIN32_FIND_DATAA fd;
    snprintf(p, sizeof p, "%s\\*", dir);
    HANDLE h = FindFirstFileA(p, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            snprintf(p, sizeof p, "%s\\%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) delete_tree(p); else DeleteFileA(p);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (!RemoveDirectoryA(dir)) last_error("rmdir");
}
/* take the switches ("/s /q") out of the front of an argument; which of the letters were there */
static unsigned switches(char **a)
{
    unsigned m = 0;
    for (;;) { char *s = skip(*a); if (s[0] != '/' || !isalpha((unsigned char)s[1])) { *a = s; return m; } m |= 1u << (tolower((unsigned char)s[1]) - 'a'); s += 2; while (*s && *s != ' ' && *s != '/') s++; *a = s; }
}
static void cmd_del(char *arg)
{
    WIN32_FIND_DATAA fd;
    char p[MAX_PATH];
    switches(&arg);
    arg = unquote(arg);
    if (!strpbrk(arg, "*?")) { if (!DeleteFileA(arg)) { if (GetLastError() == 2) { printf("Could Not Find %s\n", arg); } else last_error("del"); } return; }
    char *b = strrchr(arg, '\\');
    HANDLE h = FindFirstFileA(arg, &fd);
    if (h == INVALID_HANDLE_VALUE) { printf("Could Not Find %s\n", arg); return; }
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        snprintf(p, sizeof p, "%.*s%s", b ? (int)(b + 1 - arg) : 0, arg, fd.cFileName);
        DeleteFileA(p);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
static int make_dirs(char *d)                              /* mkdir a\b\c makes all of them */
{
    for (char *p = d; *p; p++) if (*p == '/') *p = '\\';
    for (char *p = strchr(d, '\\'); p; p = strchr(p + 1, '\\')) if (p > d && p[-1] != ':') { *p = 0; CreateDirectoryA(d, NULL); *p = '\\'; }
    return CreateDirectoryA(d, NULL);
}
static int goto_label(const char *name)
{
    size_t l = strcspn(name, " \t");
    if (*name == ':') name++, l--;
    if (l == 3 && !_strnicmp(name, "eof", 3)) { bat->quit = 1; return 1; }
    for (char *p = bat->text; *p; ) {
        char *s = skip(p), *e = strchr(p, '\n');
        if (*s == ':' && !_strnicmp(s + 1, name, l) && !isalnum((unsigned char)s[1 + l]) && s[1 + l] != '_') { bat->at = e ? e + 1 : p + strlen(p); return 1; }
        if (!e) break;
        p = e + 1;
    }
    printf("The system cannot find the batch label specified - %s\n", name);
    bat->quit = 1; rc = 1;
    return 0;
}

/* one simple command; returns 0 to leave */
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
    if (!strcmp(cmd, "rem")) return 1;
    if (!strcmp(cmd, "exit")) {
        int b = (arg[0] == '/' && (arg[1] | 32) == 'b');
        if (b) arg = skip(arg + 2);
        if (*arg) rc = atoi(arg);
        if (b && bat) { bat->quit = 1; return 1; }
        leaving = 1;
        return 0;
    }
    if (bat && !strcmp(cmd, "goto")) { goto_label(arg); return 1; }
    if (bat && !strcmp(cmd, "shift")) { bat->shift++; return 1; }
    if (!strcmp(cmd, "call")) {
        if (*arg == ':' && bat) {
            char *back = bat->at, *a2 = strpbrk(arg, " \t");
            batch b = *bat;
            char copy[1024];
            snprintf(copy, sizeof copy, "%s", a2 ? skip(a2) : "");
            b.up = bat; b.shift = 0; b.quit = 0;
            snprintf(b.all, sizeof b.all, "%s", copy);
            for (int i = 1; i < 64; i++) b.arg[i] = NULL;
            char *q = copy;
            for (int i = 1; i < 64 && *(q = skip(q)); i++) { b.arg[i] = q; int in = 0; while (*q && (in || (*q != ' ' && *q != '\t'))) { if (*q == '"') in = !in; q++; } if (*q) *q++ = 0; }
            bat = &b;
            if (goto_label(arg)) while (!b.quit && !leaving && *b.at) { char *e = strchr(b.at, '\n'), l2[4096]; size_t n2 = e ? (size_t)(e - b.at) : strlen(b.at); snprintf(l2, sizeof l2, "%.*s", (int)n2, b.at); b.at = e ? e + 1 : b.at + n2; char x[8192]; expand(l2, x, sizeof x); if (*skip(x) != ':') run_line(x); }
            bat = b.up; bat->at = back;
            return !leaving;
        }
        return execute(arg);
    }
    if (!strcmp(cmd, "setlocal") || !strcmp(cmd, "endlocal")) return 1;
    if (!strcmp(cmd, "pause")) { printf("Press any key to continue . . . \n"); fflush(stdout); char b[8]; if (fgets(b, sizeof b, stdin)) { } return 1; }
    static char dirs[16][MAX_PATH]; static int ndirs;
    if (!strcmp(cmd, "pushd")) { if (ndirs < 16) GetCurrentDirectoryA(MAX_PATH, dirs[ndirs++]); if (!SetCurrentDirectoryA(unquote(arg))) last_error("pushd"); return 1; }
    if (!strcmp(cmd, "popd")) { if (ndirs) SetCurrentDirectoryA(dirs[--ndirs]); return 1; }
    rc = 0;
    if (!strcmp(cmd, "cd") || !strcmp(cmd, "chdir")) {
        char cur[MAX_PATH];
        if (*p == '.') arg = p;
        switches(&arg);
        arg = unquote(arg);
        if (!*arg) { GetCurrentDirectoryA(MAX_PATH, cur); printf("%s\n", cur); }
        else if (!SetCurrentDirectoryA(arg)) { printf("The system cannot find the path specified.\n"); rc = 1; }
    }
    else if (!strcmp(cmd, "dir")) cmd_dir(arg);
    else if (!strcmp(cmd, "type")) cmd_type(arg);
    else if (!strcmp(cmd, "echo")) {
        if (*p == '.' || *p == ':') printf("%s\n", p + 1);
        else if (!*arg) printf("ECHO is %s.\n", echo_on ? "on" : "off");
        else if (!_stricmp(arg, "off") || !_stricmp(arg, "on")) echo_on = (arg[1] | 32) == 'n';
        else printf("%s\n", arg);
    }
    else if (!strcmp(cmd, "cls")) { if (in_window) printf("\x1b[2J\x1b[H"); else printf("\n"); }
    else if (!strcmp(cmd, "ver")) {
        OSVERSIONINFOA v;
        v.dwOSVersionInfoSize = sizeof v;
        GetVersionExA(&v);
        printf("\nPortals Core [Windows compatibility %lu.%lu.%lu]\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    }
    else if (!strcmp(cmd, "mkdir") || !strcmp(cmd, "md")) { if (!make_dirs(unquote(arg))) last_error("mkdir"); }
    else if (!strcmp(cmd, "rmdir") || !strcmp(cmd, "rd")) { unsigned sw = switches(&arg); arg = unquote(arg); if (sw & 1u << ('s' - 'a')) delete_tree(arg); else if (!RemoveDirectoryA(arg)) last_error("rmdir"); }
    else if (!strcmp(cmd, "del") || !strcmp(cmd, "erase")) cmd_del(arg);
    else if (!strcmp(cmd, "copy")) {
        char *a = NULL, *b = NULL, dst[MAX_PATH];
        switches(&arg);
        if (two(arg, &a, &b) < 2) { printf("The syntax of the command is incorrect.\n"); return 1; }
        snprintf(dst, sizeof dst, "%s", b);
        DWORD at = GetFileAttributesA(b);
        if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) { const char *nm = strrchr(a, '\\'); snprintf(dst, sizeof dst, "%s\\%s", b, nm ? nm + 1 : a); }
        if (CopyFileA(a, dst, FALSE)) printf("        1 file(s) copied.\n"); else last_error("copy");
    }
    else if (!strcmp(cmd, "move") || !strcmp(cmd, "ren") || !strcmp(cmd, "rename")) {
        char *a = NULL, *b = NULL;
        switches(&arg);
        if (two(arg, &a, &b) < 2) { printf("The syntax of the command is incorrect.\n"); return 1; }
        char dst[MAX_PATH], *ab = strrchr(a, '\\');
        DWORD at = GetFileAttributesA(b);
        if (cmd[0] == 'm' && at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) { snprintf(dst, sizeof dst, "%s\\%s", b, ab ? ab + 1 : a); b = dst; }
        else if (cmd[0] == 'r' && ab && !strchr(b, '\\')) { snprintf(dst, sizeof dst, "%.*s%s", (int)(ab + 1 - a), a, b); b = dst; }
        if (cmd[0] == 'm' ? MoveFileExA(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) : MoveFileA(a, b)) { if (cmd[0] == 'm') printf("        1 file(s) moved.\n"); } else last_error(cmd);
    }
    else if (!strcmp(cmd, "set")) {
        if (!_strnicmp(arg, "/p", 2)) {                    /* set /p name=question */
            char *q = strchr(arg, '='), in[1024];
            if (!q) return 1;
            *q = 0;
            printf("%s", q + 1);
            fflush(stdout);
            if (fgets(in, sizeof in, stdin)) { trim(in); SetEnvironmentVariableA(skip(arg + 2), in); } else rc = 1;
            return 1;
        }
        if (!_strnicmp(arg, "/a", 2)) {                    /* set /a name=a+b*c: left to right */
            char *q = strchr(arg, '='), num[24];
            if (!q) return 1;
            *q = 0;
            long v = 0; char op = '+';
            for (char *x = q + 1; *(x = skip(x)); ) {
                long t;
                char *e;
                if (isdigit((unsigned char)*x) || *x == '-') { t = strtol(x, &e, 0); if (e == x) break; }
                else { char nm[64]; int k2 = 0; while ((isalnum((unsigned char)*x) || *x == '_') && k2 < 63) nm[k2++] = *x++; nm[k2] = 0; e = x; if (!k2) break; const char *g = getenv(nm); t = g ? atol(g) : 0; }
                v = op == '+' ? v + t : op == '-' ? v - t : op == '*' ? v * t : op == '/' ? (t ? v / t : 0) : op == '%' ? (t ? v % t : 0) : v;
                x = skip(e);
                if (!*x) break;
                op = *x++;
            }
            snprintf(num, sizeof num, "%ld", v);
            SetEnvironmentVariableA(skip(arg + 2), num);
            return 1;
        }
        if (*arg == '"') arg = unquote(arg);               /* set "name=value" */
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
    else if (!strcmp(cmd, "start")) {
        if (*arg == '"') { char *e = strchr(arg + 1, '"'); if (e) arg = skip(e + 1); }        /* a title */
        switches(&arg);
        if (*arg) rc = run_program(arg, 0);
    }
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
               "  IF  FOR  CALL  GOTO  SHIFT  PUSHD  POPD  PAUSE  REM\n"
               "a & b, a && b, a || b, a | b, > >> < 2>&1 and .bat files work as usual.\n"
               "Anything else runs a program from the current folder or C:\\PORTALS\\APPS.\n");
    }
    else rc = run_program(line, 1);
    return !leaving;
}

/* ---- command lines: & && || | ( ) > < ---- */
static char *scan2(char *s, int ops)                       /* the next & | (ops) or ) or the end, outside quotes and parentheses */
{
    int q = 0, depth = 0;
    for (; *s; s++) {
        if (*s == '^' && !q && s[1]) { s++; continue; }
        if (*s == '"') q = !q;
        if (q) continue;
        if (*s == '(') depth++;
        else if (*s == ')') { if (!depth) return s; depth--; }
        else if (ops && !depth && (*s == '&' || *s == '|')) { if (*s == '&' && s[-1] == '>') continue; return s; }
    }
    return s;
}
static char *scan(char *s) { return scan2(s, 1); }
static char *closing(char *s) { return scan2(s, 0); }
typedef struct { int fd, save; HANDLE old; } redir;
static const DWORD std_id[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
static void put_std(int fd, int from, redir *r)            /* descriptor from becomes 0, 1 or 2 for us and the programs we start */
{
    fflush(stdout); fflush(stderr);
    r->fd = fd; r->old = GetStdHandle(std_id[fd]);
    r->save = _dup(fd);
    _dup2(from, fd);
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetStdHandle(std_id[fd], h);
}
static void undo_std(redir *r, int n)
{
    fflush(stdout); fflush(stderr);
    while (n--) { if (r[n].save >= 0) { _dup2(r[n].save, r[n].fd); _close(r[n].save); } else _close(r[n].fd); SetStdHandle(std_id[r[n].fd], r[n].old); }
}
/* take the redirections out of a command and do them; how many, or -1 */
static int redirect(char *s, redir *r, int max)
{
    int n = 0, q = 0;
    char *o = s;
    for (char *p = s; *p; ) {
        if (*p == '^' && !q && p[1]) { *o++ = *p++; *o++ = *p++; continue; }
        if (*p == '"') q = !q;
        if (q || (*p != '>' && *p != '<')) { *o++ = *p++; continue; }
        int fd = *p == '<' ? 0 : 1, app = 0, in = *p == '<';
        if (o > s && isdigit((unsigned char)o[-1]) && (o - 1 == s || o[-2] == ' ' || o[-2] == '\t')) { fd = o[-1] - '0'; o--; }
        p++;
        if (*p == '>' && !in) { app = 1; p++; }
        if (fd > 2 || n >= max) return undo_std(r, n), -1;
        if (*p == '&' && isdigit((unsigned char)p[1])) { put_std(fd, p[1] - '0', &r[n++]); p += 2; continue; }
        p = skip(p);
        char name[MAX_PATH];
        int k = 0, iq = 0;
        for (; *p && (iq || !strchr(" \t<>", *p)) && k < MAX_PATH - 1; p++) { if (*p == '"') iq = !iq; else name[k++] = *p; }
        name[k] = 0;
        int f = _open(name, in ? _O_RDONLY | _O_BINARY : _O_WRONLY | _O_CREAT | _O_BINARY | (app ? _O_APPEND : _O_TRUNC), 0600);
        if (f < 0) { undo_std(r, n); last_error(name); return -1; }
        put_std(fd, f, &r[n++]);
        _close(f);
    }
    *o = 0;
    return n;
}
static void unescape(char *s) { char *o = s; int q = 0; for (; *s; s++) { if (*s == '"') q = !q; if (*s == '^' && !q && s[1]) s++; *o++ = *s; } *o = 0; }
static char *word(char **p, char *o, int n)                /* one word, quotes kept */
{
    char *s = skip(*p);
    int k = 0, q = 0;
    while (*s && (q || (*s != ' ' && *s != '\t')) && !(!q && s[0] == '=' && s[1] == '=')) { if (*s == '"') q = !q; if (k < n - 1) o[k++] = *s; s++; }
    o[k] = 0;
    *p = s;
    return o;
}
static void run_if(char *s)
{
    int neg = 0, yes = 0, ic = 0;
    char w[1024], a[1024], op[8];
    s = skip(s);
    if (!_strnicmp(s, "/i ", 3)) { ic = 1; s = skip(s + 3); }
    if (!_strnicmp(s, "not ", 4)) { neg = 1; s = skip(s + 4); }
    word(&s, w, sizeof w);
    if (!_stricmp(w, "errorlevel")) { yes = rc >= atoi(word(&s, a, sizeof a)); }
    else if (!_stricmp(w, "exist")) {
        WIN32_FIND_DATAA fd;
        char *u = unquote(word(&s, a, sizeof a));
        size_t l = strlen(u);
        if (l && (u[l - 1] == '\\' || u[l - 1] == '/')) u[l - 1] = 0;
        HANDLE h = strpbrk(u, "*?") ? FindFirstFileA(u, &fd) : INVALID_HANDLE_VALUE;
        yes = h != INVALID_HANDLE_VALUE || (!strpbrk(u, "*?") && GetFileAttributesA(u) != INVALID_FILE_ATTRIBUTES);
        if (h != INVALID_HANDLE_VALUE) FindClose(h);
    }
    else if (!_stricmp(w, "defined")) yes = getenv(word(&s, a, sizeof a)) != NULL;
    else {
        s = skip(s);
        if (s[0] == '=' && s[1] == '=') { strcpy(op, "equ"); s += 2; } else word(&s, op, sizeof op);
        word(&s, a, sizeof a);
        char *e1, *e2;
        long x = strtol(w, &e1, 0), y = strtol(a, &e2, 0);
        long c = *w && *a && !*e1 && !*e2 ? (x > y) - (x < y) : ic ? _stricmp(w, a) : strcmp(w, a);
        yes = !_stricmp(op, "equ") ? !c : !_stricmp(op, "neq") ? c != 0 : !_stricmp(op, "lss") ? c < 0 : !_stricmp(op, "leq") ? c <= 0 : !_stricmp(op, "gtr") ? c > 0 : c >= 0;
    }
    s = skip(s);
    /* the else part follows a parenthesis */
    char *els = NULL;
    if (*s == '(') {
        char *e = closing(s + 1);
        if (*e == ')') { char *t = skip(e + 1); if (!_strnicmp(t, "else", 4)) { els = t + 4; e[1] = 0; } }
    }
    if (yes != neg) run_line(s); else if (els) run_line(els);
}
static void run_for(char *s)
{
    int l = 0;
    char list[2048], body[4096], full[4096];
    s = skip(s);
    if (!_strnicmp(s, "/l ", 3)) { l = 1; s = skip(s + 3); }
    else if (*s == '/') { printf("FOR %.2s is not supported.\n", s); rc = 1; return; }
    if (*s != '%') { printf("The syntax of the command is incorrect.\n"); rc = 1; return; }
    while (*s == '%') s++;
    char v = *s++, *o = strchr(s, '('), *c = o ? closing(o + 1) : NULL;
    if (!c || *c != ')') { printf("The syntax of the command is incorrect.\n"); rc = 1; return; }
    snprintf(list, sizeof list, "%.*s", (int)(c - o - 1), o + 1);
    s = skip(c + 1);
    if (!_strnicmp(s, "do", 2)) s = skip(s + 2);
    snprintf(body, sizeof body, "%s", s);
    char ov = for_var; const char *ol = for_val;
#define TURN(val) do { for_var = v; for_val = (val); char out_[8192], *q_ = body; size_t k_ = 0; \
        while (*q_ && k_ < sizeof out_ - MAX_PATH) { if (*q_ == '%' && (q_[1] == v || (q_[1] == '%' && q_[2] == v))) { k_ += (size_t)sprintf(out_ + k_, "%s", for_val); q_ += q_[1] == v ? 2 : 3; } else out_[k_++] = *q_++; } \
        out_[k_] = 0; run_line(out_); } while (0)
    if (l) {
        long a = 0, st = 1, e = 0;
        for (char *p = list; *p; p++) if (*p == ',') *p = ' ';
        sscanf(list, "%ld %ld %ld", &a, &st, &e);
        for (long i = a; !leaving && (st >= 0 ? i <= e : i >= e); i += st) { char n[24]; sprintf(n, "%ld", i); TURN(n); if (!st) break; }
    } else {
        for (char *p = list; *p; p++) if (*p == ',' || *p == ';' || *p == '\n') *p = ' ';
        char *p = list, w[MAX_PATH];
        while (*(p = skip(p)) && !leaving && !(bat && bat->quit)) {
            word(&p, w, sizeof w);
            if (*p == '=') p++;
            if (!strpbrk(w, "*?")) { TURN(w); continue; }
            WIN32_FIND_DATAA fd;
            char *u = unquote(w), *b = strrchr(u, '\\');
            HANDLE h = FindFirstFileA(u, &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { snprintf(full, MAX_PATH, "%.*s%s", b ? (int)(b + 1 - u) : 0, u, fd.cFileName); TURN(full); } while (FindNextFileA(h, &fd) && !leaving);
            FindClose(h);
        }
    }
    for_var = ov; for_val = ol;
}
static void run_one(char *s)                               /* one command, without & and | */
{
    redir r[8];
    s = skip(s);
    if (*s == '@') s = skip(s + 1);
    if (!*s) return;
    if (!_strnicmp(s, "if ", 3)) { run_if(s + 3); return; }
    if (!_strnicmp(s, "for ", 4)) { run_for(s + 4); return; }
    if (*s == '(') {
        char *e = closing(s + 1), rest[1024];
        snprintf(rest, sizeof rest, "%s", *e == ')' ? e + 1 : "");
        *e = 0;
        int n = redirect(rest, r, 8);
        if (n < 0) { rc = 1; return; }
        run_line(s + 1);
        undo_std(r, n);
        return;
    }
    int n = redirect(s, r, 8);
    if (n < 0) { rc = 1; return; }
    unescape(s);
    execute(s);
    undo_std(r, n);
}
static void run_pipe(char **part, int n)                   /* a | b | c: each in a cmd of its own (or the program itself), all at once */
{
    HANDLE ps[16];
    int np = 0, in = -1;
    char self[MAX_PATH];
    GetModuleFileNameA(NULL, self, MAX_PATH);
    for (int i = 0; i < n; i++) {
        int p[2] = { -1, -1 };
        redir r[2];
        int nr = 0;
        if (i < n - 1 && _pipe(p, 4096, _O_BINARY | _O_NOINHERIT)) { last_error("pipe"); break; }
        if (in >= 0) { put_std(0, in, &r[nr++]); _close(in); }
        if (p[1] >= 0) { put_std(1, p[1], &r[nr++]); _close(p[1]); }
        in = p[0];
        size_t l = strlen(part[i]) + MAX_PATH + 16;
        char *c = malloc(l);
        snprintf(c, l, "\"%s\" /c %s", self, skip(part[i]));
        if (np < 16 && spawn(self, c, &ps[np])) np++; else last_error("cmd");
        free(c);
        undo_std(r, nr);
    }
    if (in >= 0) _close(in);
    DWORD code = 0;
    for (int i = 0; i < np; i++) { WaitForSingleObject(ps[i], INFINITE); GetExitCodeProcess(ps[i], &code); CloseHandle(ps[i]); }
    rc = (int)code;                                        /* that of the last one */
}
static void run_line(char *s)
{
    int go = 1;
    while (*(s = skip(s)) && !leaving && !(bat && bat->quit)) {
        char *t = s;
        if (!_strnicmp(t, "if ", 3) || !_strnicmp(t, "for ", 4)) { if (go) run_one(t); return; }      /* the rest of the line belongs to it */
        if (!_strnicmp(t, "rem", 3) && (t[3] == ' ' || !t[3])) return;
        char *part[16];
        int n = 0;
        char *e;
        for (;;) {
            e = scan(s);
            if (n < 16) part[n++] = s;
            if (*e == '|' && e[1] != '|') { *e = 0; s = e + 1; continue; }
            break;
        }
        char op = *e, two_ = op && e[1] == op;
        if (op == ')') two_ = 0;
        *e = 0;
        if (go) { if (n == 1) run_one(part[0]); else run_pipe(part, n); }
        if (!op) break;
        s = e + 1 + two_;
        go = !two_ ? 1 : op == '&' ? (go && rc == 0) : (go ? rc != 0 : 0);
        if (two_ && op == '|' && !go) { /* a || b || c: the others do not run either, but what follows a single & does */ }
    }
}
static int run_batch(const char *file, char *args)
{
    batch *b = calloc(1, sizeof *b);
    FILE *f = fopen(file, "rb");
    if (!b || !f) { if (f) fclose(f); free(b); last_error(file); return 1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    b->text = calloc((size_t)n + 2, 1);
    if (!b->text || (n && fread(b->text, 1, (size_t)n, f) != (size_t)n)) n = 0;
    fclose(f);
    char *o = b->text, *split = _strdup(args);
    for (char *p = b->text; *p; p++) if (*p != '\r') *o++ = *p;
    *o = 0;
    snprintf(b->all, sizeof b->all, "%s", args);
    snprintf(b->file, sizeof b->file, "%s", file);
    b->arg[0] = b->file;
    char *q = split;
    for (int i = 1; i < 64 && *(q = skip(q)); i++) { b->arg[i] = q; int in = 0; while (*q && (in || (*q != ' ' && *q != '\t'))) { if (*q == '"') in = !in; q++; } if (*q) *q++ = 0; }
    b->at = b->text;
    b->up = bat;
    bat = b;
    int was = echo_on;
    static char line[16384], x[16384];
    while (!b->quit && !leaving && *b->at) {
        size_t k = 0;
        int depth = 0;
        do {                                               /* a line, with those that belong to it: ^ at the end, open parentheses */
            char *e = strchr(b->at, '\n'), *end = e ? e : b->at + strlen(b->at);
            if (k && depth > 0 && k < sizeof line - 1) { line[k] = line[k - 1] == '(' ? ' ' : '&'; k++; }
            int in = 0;
            for (char *p = b->at; p < end && k < sizeof line - 2; p++) { if (*p == '"') in = !in; if (!in && *p == '(') depth++; if (!in && *p == ')') depth--; line[k++] = *p; }
            b->at = e ? e + 1 : end;
            if (k && line[k - 1] == '^') { k--; if (!depth) { depth = 0; if (*b->at) { char *e2 = strchr(b->at, '\n'); size_t l = e2 ? (size_t)(e2 - b->at) : strlen(b->at); if (k + l < sizeof line - 2) { memcpy(line + k, b->at, l); k += l; } b->at += l + (e2 != NULL); } } }
        } while (depth > 0 && *b->at);
        line[k] = 0;
        char *s = skip(line);
        if (!*s || *s == ':') continue;
        expand(s, x, sizeof x);
        if (echo_on && *s != '@') { char d[MAX_PATH]; GetCurrentDirectoryA(MAX_PATH, d); printf("\n%s>%s\n", d, x); }
        char *own = _strdup(*x == '@' ? x + 1 : x);        /* the line buffers are shared by nested files */
        run_line(own);
        free(own);
    }
    echo_on = was;
    bat = b->up;
    free(split); free(b->text); free(b);
    return rc;
}
static int run_text(char *line) { char *x = malloc(32768); if (!x) return 1; trim(line); expand(line, x, 32768); run_line(x); free(x); return !leaving; }

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    HMODULE k = GetModuleHandleA("kernel32.dll");
    typedef HWND (WINAPI *gcw_fn)(void);
    gcw_fn gcw = (gcw_fn)(void *)GetProcAddress(k, "GetConsoleWindow");
    in_window = gcw && gcw() != NULL;
    setvbuf(stdout, NULL, _IONBF, 0);
    /* cmd /c command   cmd /k command */
    char *cl = GetCommandLineA();
    static char line[32768];
    cl = skip(cl);
    if (*cl == '"') { cl++; while (*cl && *cl != '"') cl++; if (*cl) cl++; } else while (*cl && *cl != ' ') cl++;
    cl = skip(cl);
    while (cl[0] == '/' && cl[1] && strchr("dDsSqQaAuU", cl[1]) && (cl[2] == ' ' || cl[2] == '/')) cl = skip(cl + 2);      /* /d /s /q: nothing to do here */
    if ((cl[0] == '/' || cl[0] == '-') && (cl[1] == 'c' || cl[1] == 'C' || cl[1] == 'k' || cl[1] == 'K')) {
        int keep = cl[1] == 'k' || cl[1] == 'K';
        snprintf(line, sizeof line, "%s", skip(cl + 2));
        trim(line);
        size_t l = strlen(line);
        int quotes = 0;
        for (char *p = line; *p; p++) quotes += *p == '"';
        /* "the whole command" in quotes: they come off, unless they are just the two around a program's name */
        if (line[0] == '"' && l > 1 && (quotes != 2 || (line[l - 1] == '"' && strchr(line, ' ') && GetFileAttributesA(unquote(_strdup(line))) == INVALID_FILE_ATTRIBUTES))) {
            char *e = strrchr(line, '"');
            memmove(e, e + 1, strlen(e));
            memmove(line, line + 1, strlen(line));
        }
        if (!run_text(line) || !keep) { fflush(stdout); return rc; }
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
        if (!run_text(line)) break;
    }
    return rc;
}
