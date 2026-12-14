/* cwdtest.c - the current directory: per process, inherited by children.
 *
 *   cwdtest          the parent: changes into C:\CWDTEST, makes rel.txt there
 *                    by a relative name, starts "cwdtest child" (found in
 *                    C:\PORTALS\APPS) and a program by its full path.
 *   cwdtest child    checks that it started in C:\CWDTEST and can read
 *                    rel.txt by its relative name; exits 0 if so.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <direct.h>

static int run(const char *cmd)
{
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    char line[MAX_PATH];
    strcpy(line, cmd);
    if (!CreateProcessA(NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return -1000 - (int)GetLastError();
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 99;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}

int main(int argc, char **argv)
{
    char cwd[MAX_PATH], buf[64] = {0};
    GetCurrentDirectoryA(sizeof cwd, cwd);
    if (argc > 1 && !strcmp(argv[1], "child")) {
        FILE *f = fopen("rel.txt", "r");
        int ok = !strcmp(cwd, "C:\\CWDTEST") && f && fgets(buf, sizeof buf, f) && !strcmp(buf, "made by the parent\n");
        if (f) fclose(f);
        printf("cwdtest child: current directory %s, rel.txt %s\n", cwd, ok ? "read" : "MISSING");
        return ok ? 0 : 1;
    }
    printf("cwdtest: started in %s\n", cwd);
    CreateDirectoryA("C:\\CWDTEST", NULL);
    int ok = SetCurrentDirectoryA("C:\\CWDTEST");
    FILE *f = fopen("rel.txt", "w");
    if (f) { fputs("made by the parent\n", f); fclose(f); }
    ok = ok && GetFileAttributesA("C:\\CWDTEST\\rel.txt") != INVALID_FILE_ATTRIBUTES;
    int child = run("cwdtest child");
    int full = run("C:\\PORTALS\\APPS\\exitcode.exe");               /* by its full path: exits with 42 */
    _chdir("..");
    char up[MAX_PATH];
    _getcwd(up, sizeof up);
    DeleteFileA("C:\\CWDTEST\\rel.txt");
    ok = ok && RemoveDirectoryA("C:\\CWDTEST") && !strcmp(up, "C:\\");
    if (ok && child == 0 && full == 42) printf("RESULT cwdtest OK cwd=C:\\CWDTEST child=0 fullpath=42\n");
    else printf("RESULT cwdtest FAILED ok=%d child=%d fullpath=%d up=%s\n", ok, child, full, up);
    return ok && child == 0 && full == 42 ? 0 : 1;
}
