/* elevated.c - says who it runs as (started through the UAC prompt by uacdemo; built twice:
 * elevated.exe, and needadmin.exe with a manifest that asks for an administrator). */
#include <windows.h>
#include <stdio.h>
int main(int argc, char **argv)
{
    char user[64] = "?", line[200];
    DWORD n = sizeof user, elev = 0, type = 0, il = 0;
    HANDLE t;
    BYTE buf[64];
    GetUserNameA(user, &n);
    OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t);
    GetTokenInformation(t, TokenElevation, &elev, 4, &n);
    GetTokenInformation(t, TokenElevationType, &type, 4, &n);
    if (GetTokenInformation(t, TokenIntegrityLevel, buf, sizeof buf, &n)) il = *GetSidSubAuthority(((TOKEN_MANDATORY_LABEL *)buf)->Label.Sid, 0);
    snprintf(line, sizeof line, "RESULT elevated tag=%s user=%s elevated=%lu type=%lu il=0x%lx\n", argc > 1 ? argv[1] : "-", user, elev, type, il);
    printf("%s", line);
    OutputDebugStringA(line);
    return 0;
}
