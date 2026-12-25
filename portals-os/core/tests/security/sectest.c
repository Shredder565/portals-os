/*
 * sectest.c - users, tokens and access checks on Portals (tests/security/run.sh).
 *
 *   sectest            (elevated administrator, from the shell) boot 1: token
 *                      information, privileges, SIDs, SDDL, accounts
 *                      (NetUserAdd alice + boss), a protected file, registry
 *                      key and named event; then runs itself as alice with
 *                      LogonUser + CreateProcessAsUser ("user1": everything
 *                      must be denied), changes the ACLs, runs "user2" (now
 *                      allowed), impersonation. Boot 2 of the same disk: the
 *                      accounts and the file's ACL are still there.
 *   sectest limited    (runas /limited: the filtered administrator token)
 */
#include <windows.h>
#include <sddl.h>
#include <aclapi.h>
#include <lm.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>

static int checks, failed;
static void check(const char *name, int ok, const char *fmt, ...)
{
    char d[300] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d, sizeof d, fmt, ap);
    va_end(ap);
    checks++;
    if (!ok) failed++;
    printf("check %s %s %s\n", name, ok ? "ok" : "FAILED", d);
}
#define FILE_DIR "C:\\SECTEST"
#define FILE_NAME FILE_DIR "\\secret.txt"
#define KEY_NAME "SOFTWARE\\PortalsSecTest"
#define EVENT_NAME "Global\\PortalsSecTestEvent"
#define ALICE_PW L"alice-pw1"

static DWORD write_file(const char *path, const char *text)
{
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD n;
    SetFilePointer(h, 0, NULL, FILE_END);
    WriteFile(h, text, (DWORD)strlen(text), &n, NULL);
    CloseHandle(h);
    return 0;
}
static DWORD read_file(const char *path)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    CloseHandle(h);
    return 0;
}
static DWORD token_dword(HANDLE t, TOKEN_INFORMATION_CLASS c)
{
    DWORD v = 0xDEAD, n;
    GetTokenInformation(t, c, &v, sizeof v, &n);
    return v;
}
static DWORD token_il(HANDLE t)
{
    BYTE buf[64];
    DWORD n;
    if (!GetTokenInformation(t, TokenIntegrityLevel, buf, sizeof buf, &n)) return 0;
    PSID s = ((TOKEN_MANDATORY_LABEL *)buf)->Label.Sid;
    return *GetSidSubAuthority(s, 0);
}
static void sid_string(HANDLE t, char *out)
{
    BYTE buf[128];
    DWORD n;
    char *s = NULL;
    out[0] = 0;
    if (GetTokenInformation(t, TokenUser, buf, sizeof buf, &n) && ConvertSidToStringSidA(((TOKEN_USER *)buf)->User.Sid, &s)) { strcpy(out, s); LocalFree(s); }
}
static int priv_state(HANDLE t, const char *name)          /* -1 not held, 0 disabled, 1 enabled */
{
    BYTE buf[1024];
    DWORD n;
    LUID l;
    if (!LookupPrivilegeValueA(NULL, name, &l) || !GetTokenInformation(t, TokenPrivileges, buf, sizeof buf, &n)) return -2;
    TOKEN_PRIVILEGES *tp = (TOKEN_PRIVILEGES *)buf;
    for (DWORD i = 0; i < tp->PrivilegeCount; i++)
        if (tp->Privileges[i].Luid.LowPart == l.LowPart) return (tp->Privileges[i].Attributes & SE_PRIVILEGE_ENABLED) != 0;
    return -1;
}
static int in_group(HANDLE t, const char *sidstr, DWORD *attr)
{
    BYTE buf[2048];
    DWORD n;
    PSID sid;
    int r = 0;
    if (!ConvertStringSidToSidA(sidstr, &sid) || !GetTokenInformation(t, TokenGroups, buf, sizeof buf, &n)) return 0;
    TOKEN_GROUPS *g = (TOKEN_GROUPS *)buf;
    for (DWORD i = 0; i < g->GroupCount; i++) if (EqualSid(g->Groups[i].Sid, sid)) { r = 1; if (attr) *attr = g->Groups[i].Attributes; }
    LocalFree(sid);
    return r;
}
static DWORD set_file_sddl(const char *path, const char *sddl)
{
    PSECURITY_DESCRIPTOR sd;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd, NULL)) return GetLastError();
    DWORD e = SetFileSecurityA(path, DACL_SECURITY_INFORMATION, sd) ? 0 : GetLastError();
    LocalFree(sd);
    return e;
}
static DWORD run_as(HANDLE tok, const char *args)
{
    char cmd[200];
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    DWORD code = 9999;
    snprintf(cmd, sizeof cmd, "sectest.exe %s", args);
    if (!CreateProcessAsUserA(tok, NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return 10000 + GetLastError();
    WaitForSingleObject(pi.hProcess, 60000);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return code;
}

/* ---- running as alice, a standard user ---------------------------------------------------- */
static int user_phase(int allowed, DWORD parent_pid)
{
    char name[64] = "";
    DWORD n = sizeof name, e;
    HKEY k;
    HANDLE t, h;
    GetUserNameA(name, &n);
    check("user: GetUserName", !strcmp(name, "alice"), "%s", name);
    OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t);
    check("user: not elevated, medium integrity", token_dword(t, TokenElevation) == 0 && token_il(t) == 0x2000 && token_dword(t, TokenElevationType) == TokenElevationTypeDefault,
          "elevated=%lu il=0x%lx type=%lu", token_dword(t, TokenElevation), token_il(t), token_dword(t, TokenElevationType));
    check("user: no SeDebugPrivilege, not an administrator", priv_state(t, "SeDebugPrivilege") == -1 && !in_group(t, "S-1-5-32-544", NULL) && !IsUserAnAdmin(), "");
    CloseHandle(t);
    if (!allowed) {
        e = write_file(FILE_NAME, "alice was here\r\n");
        check("user: writing the protected file is denied", e == ERROR_ACCESS_DENIED, "error %lu", e);
        e = read_file(FILE_NAME);
        check("user: reading it is denied", e == ERROR_ACCESS_DENIED, "error %lu", e);
        check("user: deleting it is denied", !DeleteFileA(FILE_NAME) && GetLastError() == ERROR_ACCESS_DENIED, "error %lu", GetLastError());
        e = write_file(FILE_DIR "\\public.txt", "anyone\r\n");
        check("user: a file next to it (inherited Everyone ACL) can be written", e == 0, "error %lu", e);
        char sd[512], *ss = NULL;
        DWORD need = 0;
        if (GetFileSecurityA(FILE_DIR "\\public.txt", DACL_SECURITY_INFORMATION, sd, sizeof sd, &need)) ConvertSecurityDescriptorToStringSecurityDescriptorA(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &ss, NULL);
        check("user: its DACL is inherited from the folder", ss && !strcmp(ss, "D:AI(A;ID;FA;;;BA)(A;ID;FA;;;SY)(A;ID;0x1301bf;;;WD)"), "%s", ss ? ss : "?");
        e = write_file("C:\\PORTALS\\APPS\\evil.exe", "MZ");
        check("user: the system's program folder is read-only (no new file)", e == ERROR_ACCESS_DENIED, "error %lu", e);
        check("user: ... and a system program cannot be replaced or deleted", !CopyFileA(FILE_DIR "\\public.txt", "C:\\PORTALS\\APPS\\services.exe", FALSE) && GetLastError() == ERROR_ACCESS_DENIED &&
              !DeleteFileA("C:\\PORTALS\\APPS\\sc.exe") && GetLastError() == ERROR_ACCESS_DENIED && read_file("C:\\PORTALS\\APPS\\sc.exe") == 0, "error %lu", GetLastError());
        e = write_file("C:\\Users\\User\\Documents\\alice.txt", "x");
        check("user: another user's profile is closed", e == ERROR_ACCESS_DENIED, "error %lu", e);
        e = read_file("C:\\PORTALS\\CONFIG\\SAM");
        check("user: the account database file is not readable", e == ERROR_ACCESS_DENIED, "error %lu", e);
        e = (DWORD)RegOpenKeyExA(HKEY_LOCAL_MACHINE, KEY_NAME, 0, KEY_SET_VALUE, &k);
        check("user: HKLM key for writing is denied", e == ERROR_ACCESS_DENIED, "error %lu", e);
        e = (DWORD)RegOpenKeyExA(HKEY_LOCAL_MACHINE, KEY_NAME, 0, KEY_READ, &k);
        check("user: HKLM key for reading is allowed", e == 0, "error %lu", e);
        if (!e) {
            DWORD v = 1;
            e = (DWORD)RegSetValueExA(k, "ByAlice", 0, REG_DWORD, (BYTE *)&v, 4);
            check("user: RegSetValueEx through a read handle is denied", e == ERROR_ACCESS_DENIED, "error %lu", e);
            RegCloseKey(k);
        }
        e = (DWORD)RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\PortalsSecTestByAlice", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
        check("user: creating a key in HKLM\\SOFTWARE is denied", e == ERROR_ACCESS_DENIED, "error %lu", e);
        e = (DWORD)RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SAM\\SAM", 0, KEY_READ, &k);
        check("user: HKLM\\SAM is closed", e == ERROR_ACCESS_DENIED, "error %lu", e);
        e = (DWORD)RegCreateKeyExA(HKEY_CURRENT_USER, "Software\\SecTest", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
        check("user: the user's own HKCU is writable", e == 0, "error %lu", e);
        if (!e) RegCloseKey(k);
        h = OpenEventA(EVENT_MODIFY_STATE, FALSE, EVENT_NAME);
        check("user: OpenEvent of the administrators' event is denied", !h && GetLastError() == ERROR_ACCESS_DENIED, "error %lu", GetLastError());
        h = OpenProcess(PROCESS_TERMINATE, FALSE, parent_pid);
        check("user: OpenProcess(PROCESS_TERMINATE) of the elevated parent is denied", !h && GetLastError() == ERROR_ACCESS_DENIED, "error %lu", GetLastError());
        h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, parent_pid);
        check("user: OpenProcess(QUERY | VM_READ) is denied too", !h && GetLastError() == ERROR_ACCESS_DENIED, "error %lu", GetLastError());
        USER_INFO_1 ui = { L"mallory", L"x", 0, USER_PRIV_ADMIN, NULL, NULL, UF_SCRIPT, NULL };
        e = NetUserAdd(NULL, 1, (BYTE *)&ui, NULL);
        check("user: NetUserAdd is denied", e == ERROR_ACCESS_DENIED, "error %lu", e);
        HANDLE bt;
        check("user: LogonUser with a wrong password fails", !LogonUserW(L"boss", NULL, L"guess", LOGON32_LOGON_INTERACTIVE, 0, &bt) && GetLastError() == ERROR_LOGON_FAILURE, "error %lu", GetLastError());
        e = set_file_sddl(FILE_NAME, "D:(A;;FA;;;WD)");
        check("user: changing the file's DACL is denied", e == ERROR_ACCESS_DENIED, "error %lu", e);
    } else {
        e = write_file(FILE_NAME, "alice was here\r\n");
        check("user: after the ACL change the file can be written", e == 0, "error %lu", e);
        e = (DWORD)RegOpenKeyExA(HKEY_LOCAL_MACHINE, KEY_NAME, 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &k);
        check("user: after the ACL change the key opens for writing", e == 0, "error %lu", e);
        if (!e) {
            DWORD v = 77;
            e = (DWORD)RegSetValueExA(k, "ByAlice", 0, REG_DWORD, (BYTE *)&v, 4);
            check("user: RegSetValueEx", e == 0, "error %lu", e);
            RegCloseKey(k);
        }
        e = (DWORD)RegOpenKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft", 0, KEY_SET_VALUE, &k);
        check("user: other HKLM keys stay closed", e == ERROR_ACCESS_DENIED, "error %lu", e);
        h = OpenEventA(EVENT_MODIFY_STATE, FALSE, EVENT_NAME);
        check("user: OpenEvent after SetKernelObjectSecurity", h != NULL, "error %lu", GetLastError());
        if (h) { check("user: SetEvent", SetEvent(h), ""); CloseHandle(h); }
    }
    printf("RESULT sectest user%d %s checks=%d\n", allowed ? 2 : 1, failed ? "FAILED" : "OK", checks);
    return failed ? 1 : 0;
}

/* ---- the filtered administrator token (UAC) ----------------------------------------------- */
static int limited_phase(void)
{
    HANDLE t, l;
    DWORD attr = 0, n, e;
    HKEY k;
    char sid[128];
    OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t);
    sid_string(t, sid);
    check("limited: the same user", !strcmp(sid, "S-1-5-21-3623811015-3361044348-30300820-1001"), "%s", sid);
    check("limited: TokenElevationType = Limited, not elevated, medium", token_dword(t, TokenElevationType) == TokenElevationTypeLimited &&
          token_dword(t, TokenElevation) == 0 && token_il(t) == 0x2000, "type=%lu il=0x%lx", token_dword(t, TokenElevationType), token_il(t));
    check("limited: Administrators is deny-only", in_group(t, "S-1-5-32-544", &attr) && (attr & SE_GROUP_USE_FOR_DENY_ONLY) && !(attr & SE_GROUP_ENABLED), "attr=0x%lx", attr);
    check("limited: IsUserAnAdmin = FALSE", !IsUserAnAdmin(), "");
    check("limited: no SeDebugPrivilege", priv_state(t, "SeDebugPrivilege") == -1, "");
    if (GetTokenInformation(t, TokenLinkedToken, &l, sizeof l, &n)) {
        check("limited: the linked token is the full one", token_dword(l, TokenElevationType) == TokenElevationTypeFull && token_il(l) == 0x3000, "type=%lu", token_dword(l, TokenElevationType));
        CloseHandle(l);
    } else check("limited: TokenLinkedToken", 0, "error %lu", GetLastError());
    e = (DWORD)RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SOFTWARE\\PortalsSecTestLimited", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    check("limited: writing HKLM is denied", e == ERROR_ACCESS_DENIED, "error %lu", e);
    e = read_file("C:\\PORTALS\\CONFIG\\SYSTEM");
    check("limited: the hive files are closed", e == ERROR_ACCESS_DENIED, "error %lu", e);
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    char cmd[] = "needadmin.exe direct";
    BOOL r = CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    check("limited: CreateProcess of a requireAdministrator program = ERROR_ELEVATION_REQUIRED", !r && GetLastError() == ERROR_ELEVATION_REQUIRED, "r=%d error %lu", r, GetLastError());
    CloseHandle(t);
    printf("RESULT sectest limited %s checks=%d\n", failed ? "FAILED" : "OK", checks);
    return failed ? 1 : 0;
}

int main(int argc, char **argv)
{
    HKEY k;
    DWORD e, n;
    /* stdout stays as it is: Portals writes it line by line, so other output cannot land inside a line */
    if (argc > 1 && !strcmp(argv[1], "user1")) return user_phase(0, argc > 2 ? (DWORD)atoi(argv[2]) : 0);
    if (argc > 1 && !strcmp(argv[1], "user2")) return user_phase(1, 0);
    int phase2 = RegOpenKeyExA(HKEY_LOCAL_MACHINE, KEY_NAME, 0, KEY_READ, &k) == 0;
    if (phase2) RegCloseKey(k);
    if (argc > 1 && !strcmp(argv[1], "limited")) {
        if (phase2 && argc > 2) { printf("sectest limited: second boot, nothing to do\n"); return 0; }
        return limited_phase();
    }
    if (phase2) {
        /* ---- boot 2: what must have survived the restart ---- */
        HANDLE t;
        check("boot 2: alice can still log on", LogonUserW(L"alice", NULL, ALICE_PW, LOGON32_LOGON_INTERACTIVE, 0, &t), "error %lu", GetLastError());
        ImpersonateLoggedOnUser(t);
        e = read_file(FILE_DIR "\\locked.txt");
        check("boot 2: the file's ACL is still in force for alice", e == ERROR_ACCESS_DENIED, "error %lu", e);
        e = (DWORD)RegOpenKeyExA(HKEY_LOCAL_MACHINE, KEY_NAME "\\Locked", 0, KEY_READ, &k);
        check("boot 2: the registry key's ACL too", e == ERROR_ACCESS_DENIED, "error %lu", e);
        RevertToSelf();
        e = read_file(FILE_DIR "\\locked.txt");
        check("boot 2: and the administrator reads it", e == 0, "error %lu", e);
        check("boot 2: a wrong password is refused", !LogonUserW(L"alice", NULL, L"alice-pw2", LOGON32_LOGON_INTERACTIVE, 0, &t), "");
        USER_INFO_1 *ui;
        DWORD read = 0, total = 0;
        NetUserEnum(NULL, 1, 0, (BYTE **)&ui, MAX_PREFERRED_LENGTH, &read, &total, NULL);
        check("boot 2: three accounts", read == 3, "%lu", read);
        printf("RESULT sectest OK phase=2 checks=%d failed=%d\n", checks, failed);
        return failed ? 1 : 0;
    }

    /* ---- boot 1, elevated administrator ---- */
    HANDLE t, l;
    char sid[128], name[64], dom[64];
    DWORD attr = 0, cn = sizeof name, cd = sizeof dom;
    SID_NAME_USE use;
    BYTE buf[2048];
    check("OpenProcessToken", OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES | TOKEN_DUPLICATE, &t), "error %lu", GetLastError());
    sid_string(t, sid);
    check("TokenUser is the logon user S-1-5-21-...-1001", !strcmp(sid, "S-1-5-21-3623811015-3361044348-30300820-1001"), "%s", sid);
    GetTokenInformation(t, TokenUser, buf, sizeof buf, &n);
    check("LookupAccountSid", LookupAccountSidA(NULL, ((TOKEN_USER *)buf)->User.Sid, name, &cn, dom, &cd, &use) && !strcmp(name, "User") && !strcmp(dom, "PORTALS") && use == SidTypeUser,
          "%s\\%s use %d", dom, name, use);
    check("TokenElevation = 1, TokenElevationType = Full, High integrity", token_dword(t, TokenElevation) == 1 && token_dword(t, TokenElevationType) == TokenElevationTypeFull && token_il(t) == 0x3000,
          "elev=%lu type=%lu il=0x%lx", token_dword(t, TokenElevation), token_dword(t, TokenElevationType), token_il(t));
    check("TokenGroups: Administrators enabled, Users, Everyone, Authenticated Users", in_group(t, "S-1-5-32-544", &attr) && (attr & SE_GROUP_ENABLED) &&
          in_group(t, "S-1-5-32-545", NULL) && in_group(t, "S-1-1-0", NULL) && in_group(t, "S-1-5-11", NULL), "BA attr=0x%lx", attr);
    check("IsUserAnAdmin", IsUserAnAdmin(), "");
    PSID ba;
    BOOL member = FALSE;
    ConvertStringSidToSidA("BA", &ba);
    check("CheckTokenMembership(Administrators)", CheckTokenMembership(NULL, ba, &member) && member, "");
    check("TokenPrivileges: SeDebugPrivilege held but disabled, SeChangeNotify enabled, SeTcb not held",
          priv_state(t, "SeDebugPrivilege") == 0 && priv_state(t, "SeChangeNotifyPrivilege") == 1 && priv_state(t, "SeTcbPrivilege") == -1,
          "%d %d %d", priv_state(t, "SeDebugPrivilege"), priv_state(t, "SeChangeNotifyPrivilege"), priv_state(t, "SeTcbPrivilege"));
    TOKEN_PRIVILEGES tp = { 1, { { { 0, 0 }, SE_PRIVILEGE_ENABLED } } };
    LookupPrivilegeValueA(NULL, "SeDebugPrivilege", &tp.Privileges[0].Luid);
    BOOL r = AdjustTokenPrivileges(t, FALSE, &tp, 0, NULL, NULL);
    check("AdjustTokenPrivileges enables SeDebugPrivilege", r && GetLastError() == 0 && priv_state(t, "SeDebugPrivilege") == 1, "error %lu", GetLastError());
    LookupPrivilegeValueA(NULL, "SeTcbPrivilege", &tp.Privileges[0].Luid);
    r = AdjustTokenPrivileges(t, FALSE, &tp, 0, NULL, NULL);
    check("AdjustTokenPrivileges of a privilege not held: ERROR_NOT_ALL_ASSIGNED", r && GetLastError() == ERROR_NOT_ALL_ASSIGNED, "r=%d error %lu", r, GetLastError());
    check("TokenLinkedToken is the limited one", GetTokenInformation(t, TokenLinkedToken, &l, sizeof l, &n) && token_dword(l, TokenElevationType) == TokenElevationTypeLimited &&
          token_il(l) == 0x2000, "error %lu", GetLastError());

    /* SIDs and SDDL */
    PSID s1;
    char *str = NULL;
    check("ConvertStringSidToSid / ConvertSidToStringSid", ConvertStringSidToSidA("S-1-5-32-545", &s1) && ConvertSidToStringSidA(s1, &str) && !strcmp(str, "S-1-5-32-545"), "%s", str ? str : "");
    cn = sizeof name; cd = sizeof dom;
    check("LookupAccountSid(Users)", LookupAccountSidA(NULL, s1, name, &cn, dom, &cd, &use) && !strcmp(name, "Users") && !strcmp(dom, "BUILTIN"), "%s\\%s", dom, name);
    BYTE sidbuf[SECURITY_MAX_SID_SIZE];
    DWORD cb = sizeof sidbuf;
    cd = sizeof dom;
    check("LookupAccountName(SYSTEM)", LookupAccountNameA(NULL, "SYSTEM", sidbuf, &cb, dom, &cd, &use) && ConvertSidToStringSidA(sidbuf, &str) && !strcmp(str, "S-1-5-18"), "%s", str);
    PSECURITY_DESCRIPTOR sd;
    ULONG sdlen = 0;
    wchar_t *wstr = NULL;
    r = ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAG:SYD:P(A;OICI;FA;;;SY)(A;;FR;;;BU)(D;;FW;;;S-1-5-21-1-2-3-1005)", SDDL_REVISION_1, &sd, &sdlen);
    check("SDDL -> descriptor", r && IsValidSecurityDescriptor(sd) && sdlen == GetSecurityDescriptorLength(sd), "len %lu", sdlen);
    r = ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &wstr, NULL);
    check("descriptor -> SDDL", r && !wcscmp(wstr, L"O:BAG:SYD:P(A;OICI;FA;;;SY)(A;;FR;;;BU)(D;;FW;;;S-1-5-21-1-2-3-1005)"), "%ls", wstr ? wstr : L"");
    BOOL present = FALSE, def;
    PACL dacl = NULL;
    ACL_SIZE_INFORMATION asi;
    check("GetSecurityDescriptorDacl / GetAclInformation: 3 ACEs", GetSecurityDescriptorDacl(sd, &present, &dacl, &def) && present && GetAclInformation(dacl, &asi, sizeof asi, AclSizeInformation) && asi.AceCount == 3, "");
    BYTE aclbuf[256];
    PACL acl = (PACL)aclbuf;
    ACCESS_ALLOWED_ACE *ace;
    r = InitializeAcl(acl, sizeof aclbuf, ACL_REVISION) && AddAccessAllowedAceEx(acl, ACL_REVISION, CONTAINER_INHERIT_ACE, GENERIC_READ, s1) && AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, ba) && GetAce(acl, 0, (void **)&ace);
    check("InitializeAcl / AddAccessAllowedAce(Ex) / GetAce", r && ace->Mask == GENERIC_READ && ace->Header.AceFlags == CONTAINER_INHERIT_ACE && EqualSid((PSID)&ace->SidStart, s1), "");
    SECURITY_DESCRIPTOR abs;
    BYTE rel[512];
    DWORD rl = sizeof rel, granted = 0;
    BOOL status = FALSE;
    PRIVILEGE_SET ps;
    DWORD psl = sizeof ps;
    GENERIC_MAPPING fm = { FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS };
    InitializeSecurityDescriptor(&abs, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&abs, TRUE, acl, FALSE);
    SetSecurityDescriptorOwner(&abs, ba, FALSE);
    SetSecurityDescriptorGroup(&abs, ba, FALSE);
    check("MakeSelfRelativeSD", MakeSelfRelativeSD(&abs, rel, &rl), "error %lu", GetLastError());
    HANDLE imp;
    DuplicateToken(t, SecurityImpersonation, &imp);
    r = AccessCheck(&abs, imp, FILE_GENERIC_WRITE, &fm, &ps, &psl, &granted, &status);
    check("AccessCheck: the administrator may write", r && status && granted == FILE_GENERIC_WRITE, "status %d granted 0x%lx", status, granted);
    r = AccessCheck(&abs, l, FILE_GENERIC_WRITE, &fm, &ps, &psl, &granted, &status);
    check("AccessCheck: the limited token may not", r && !status, "status %d", status);
    r = AccessCheck(&abs, l, FILE_GENERIC_READ, &fm, &ps, &psl, &granted, &status);
    check("AccessCheck: but it may read (Users)", r && status, "status %d", status);

    /* accounts */
    USER_INFO_1 ua = { L"alice", ALICE_PW, 0, USER_PRIV_USER, NULL, NULL, UF_SCRIPT, NULL };
    USER_INFO_1 ub = { L"boss", L"Boss#2026", 0, USER_PRIV_ADMIN, NULL, NULL, UF_SCRIPT, NULL };
    e = NetUserAdd(NULL, 1, (BYTE *)&ua, NULL);
    check("NetUserAdd alice (standard user)", e == 0, "error %lu", e);
    e = NetUserAdd(NULL, 1, (BYTE *)&ub, NULL);
    check("NetUserAdd boss (administrator)", e == 0, "error %lu", e);
    e = NetUserAdd(NULL, 1, (BYTE *)&ua, NULL);
    check("NetUserAdd again: NERR_UserExists", e == NERR_UserExists, "error %lu", e);
    USER_INFO_1 *ui = NULL;
    DWORD read = 0, total = 0, seen = 0;
    e = NetUserEnum(NULL, 1, 0, (BYTE **)&ui, MAX_PREFERRED_LENGTH, &read, &total, NULL);
    for (DWORD i = 0; !e && i < read; i++) {
        if (!wcscmp(ui[i].usri1_name, L"User") && ui[i].usri1_priv == USER_PRIV_ADMIN) seen |= 1;
        if (!wcscmp(ui[i].usri1_name, L"alice") && ui[i].usri1_priv == USER_PRIV_USER) seen |= 2;
        if (!wcscmp(ui[i].usri1_name, L"boss") && ui[i].usri1_priv == USER_PRIV_ADMIN) seen |= 4;
    }
    check("NetUserEnum: User, alice, boss", e == 0 && read == 3 && seen == 7, "error %lu read %lu seen %lu", e, read, seen);
    NetApiBufferFree(ui);
    cb = sizeof sidbuf; cd = sizeof dom;
    check("LookupAccountName(alice)", LookupAccountNameA(NULL, "alice", sidbuf, &cb, dom, &cd, &use) && use == SidTypeUser && ConvertSidToStringSidA(sidbuf, &str) &&
          !strncmp(str, "S-1-5-21-3623811015-3361044348-30300820-", 40), "%s", str);
    char alice_sid[128];
    strcpy(alice_sid, str);

    /* a protected file, key and event */
    CreateDirectoryA(FILE_DIR, NULL);
    check("create the file", write_file(FILE_NAME, "secret\r\n") == 0 && write_file(FILE_DIR "\\locked.txt", "locked\r\n") == 0, "");
    e = set_file_sddl(FILE_NAME, "D:P(A;;FA;;;BA)(A;;FA;;;SY)");
    check("SetFileSecurity: administrators and SYSTEM only", e == 0, "error %lu", e);
    set_file_sddl(FILE_DIR "\\locked.txt", "D:P(A;;FA;;;BA)(A;;FA;;;SY)");
    DWORD need = 0;
    r = GetFileSecurityA(FILE_NAME, DACL_SECURITY_INFORMATION | OWNER_SECURITY_INFORMATION, buf, sizeof buf, &need);
    char *sstr = NULL;
    if (r) ConvertSecurityDescriptorToStringSecurityDescriptorA(buf, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sstr, NULL);
    check("GetFileSecurity returns it", r && sstr && !strcmp(sstr, "D:P(A;;FA;;;BA)(A;;FA;;;SY)"), "%s", sstr ? sstr : "?");
    r = GetFileSecurityA(FILE_DIR, DACL_SECURITY_INFORMATION, buf, sizeof buf, &need);
    sstr = NULL;
    if (r) ConvertSecurityDescriptorToStringSecurityDescriptorA(buf, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sstr, NULL);
    check("a FAT folder without a descriptor: Everyone, inherited", r && sstr && !strcmp(sstr, "D:AI(A;OICIID;FA;;;WD)"), "%s", sstr ? sstr : "?");
    /* the folder: everyone may modify what is in it, but not delete other people's files (no FILE_DELETE_CHILD) */
    e = set_file_sddl(FILE_DIR, "D:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;0x1301bf;;;WD)");
    check("SetFileSecurity on the folder (inheritable entries)", e == 0, "error %lu", e);
    r = GetFileSecurityA(FILE_DIR "\\locked.txt", DACL_SECURITY_INFORMATION, buf, sizeof buf, &need);
    sstr = NULL;
    if (r) ConvertSecurityDescriptorToStringSecurityDescriptorA(buf, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sstr, NULL);
    check("the protected file keeps its own DACL", r && sstr && !strcmp(sstr, "D:P(A;;FA;;;BA)(A;;FA;;;SY)"), "%s", sstr ? sstr : "?");
    e = (DWORD)RegCreateKeyExA(HKEY_LOCAL_MACHINE, KEY_NAME, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, NULL);
    check("RegCreateKeyEx in HKLM (administrator)", e == 0, "error %lu", e);
    DWORD v = 1;
    RegSetValueExA(k, "Value", 0, REG_DWORD, (BYTE *)&v, 4);
    HKEY lk;
    RegCreateKeyExA(k, "Locked", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &lk, NULL);
    PSECURITY_DESCRIPTOR ksd;
    ConvertStringSecurityDescriptorToSecurityDescriptorA("D:P(A;CI;KA;;;BA)(A;CI;KA;;;SY)", SDDL_REVISION_1, &ksd, NULL);
    e = (DWORD)RegSetKeySecurity(lk, DACL_SECURITY_INFORMATION, ksd);
    check("RegSetKeySecurity", e == 0, "error %lu", e);
    RegCloseKey(lk);
    PACL kdacl = NULL;
    PSECURITY_DESCRIPTOR got = NULL;
    e = GetSecurityInfo(k, SE_REGISTRY_KEY, DACL_SECURITY_INFORMATION, NULL, NULL, &kdacl, NULL, &got);
    sstr = NULL;
    if (!e) ConvertSecurityDescriptorToStringSecurityDescriptorA(got, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sstr, NULL);
    check("GetSecurityInfo(key): inherited from HKLM (SYSTEM, administrators full; users read)", !e && sstr && strstr(sstr, "(A;CIID;KA;;;BA)") && strstr(sstr, "(A;CIID;KR;;;BU)"), "%s", sstr ? sstr : "?");
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, FALSE };
    ConvertStringSecurityDescriptorToSecurityDescriptorA("D:(A;;GA;;;BA)(A;;GA;;;SY)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL);
    HANDLE ev = CreateEventA(&sa, TRUE, FALSE, EVENT_NAME);
    check("CreateEvent with a security descriptor", ev != NULL && GetLastError() == 0, "error %lu", GetLastError());
    HANDLE ev2 = CreateEventA(NULL, TRUE, FALSE, EVENT_NAME);
    check("CreateEvent again: the same object, ERROR_ALREADY_EXISTS", ev2 && GetLastError() == ERROR_ALREADY_EXISTS, "error %lu", GetLastError());
    CloseHandle(ev2);
    HANDLE self = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, GetCurrentProcessId());
    check("OpenProcess of this process", self != NULL && GetProcessId(self) == GetCurrentProcessId(), "error %lu", GetLastError());
    CloseHandle(self);

    /* alice: a standard user */
    HANDLE at = NULL;
    check("LogonUser with a wrong password: ERROR_LOGON_FAILURE", !LogonUserW(L"alice", NULL, L"wrong", LOGON32_LOGON_INTERACTIVE, 0, &at) && GetLastError() == ERROR_LOGON_FAILURE, "error %lu", GetLastError());
    check("LogonUser(alice)", LogonUserW(L"alice", L".", ALICE_PW, LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, &at), "error %lu", GetLastError());
    char asid[128];
    sid_string(at, asid);
    check("alice's token: her SID, not elevated", !strcmp(asid, alice_sid) && token_dword(at, TokenElevation) == 0, "%s", asid);
    char arg[64];
    snprintf(arg, sizeof arg, "user1 %lu", GetCurrentProcessId());
    DWORD code = run_as(at, arg);
    check("CreateProcessAsUser(alice): every protected thing was denied", code == 0, "exit code %lu", code);
    /* impersonation: this thread as alice */
    check("ImpersonateLoggedOnUser", ImpersonateLoggedOnUser(at), "error %lu", GetLastError());
    cn = sizeof name;
    GetUserNameA(name, &cn);
    e = read_file(FILE_NAME);
    check("while impersonating alice: her name, and the file is closed", !strcmp(name, "alice") && e == ERROR_ACCESS_DENIED, "%s error %lu", name, e);
    HANDLE tt;
    check("OpenThreadToken while impersonating", OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &tt), "error %lu", GetLastError());
    check("RevertToSelf", RevertToSelf() && read_file(FILE_NAME) == 0, "");
    check("OpenThreadToken afterwards: ERROR_NO_TOKEN", !OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &tt) && GetLastError() == ERROR_NO_TOKEN, "error %lu", GetLastError());
    check("ImpersonateSelf / RevertToSelf", ImpersonateSelf(SecurityImpersonation) && OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &tt) && RevertToSelf(), "error %lu", GetLastError());

    /* now let alice in: an ACE for her on the file, the key and the event */
    PSID alice;
    ConvertStringSidToSidA(alice_sid, &alice);
    EXPLICIT_ACCESSA ea;
    PACL old = NULL, nw = NULL;
    PSECURITY_DESCRIPTOR fsd = NULL;
    memset(&ea, 0, sizeof ea);
    ea.grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_WRITE;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.ptstrName = (char *)alice;
    e = GetNamedSecurityInfoA(FILE_NAME, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &old, NULL, &fsd);
    if (!e) e = SetEntriesInAclA(1, &ea, old, &nw);
    if (!e) e = SetNamedSecurityInfoA((char *)FILE_NAME, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, NULL, NULL, nw, NULL);
    check("GetNamedSecurityInfo + SetEntriesInAcl + SetNamedSecurityInfo (file)", e == 0, "error %lu", e);
    ea.grfAccessPermissions = KEY_READ | KEY_SET_VALUE;
    ea.grfInheritance = CONTAINER_INHERIT_ACE;
    old = NULL;
    e = GetSecurityInfo(k, SE_REGISTRY_KEY, DACL_SECURITY_INFORMATION, NULL, NULL, &old, NULL, &fsd);
    if (!e) e = SetEntriesInAclA(1, &ea, old, &nw);
    if (!e) e = SetSecurityInfo(k, SE_REGISTRY_KEY, DACL_SECURITY_INFORMATION, NULL, NULL, nw, NULL);
    check("GetSecurityInfo + SetSecurityInfo (registry key)", e == 0, "error %lu", e);
    PSECURITY_DESCRIPTOR esd;
    char esddl[300];
    snprintf(esddl, sizeof esddl, "D:(A;;GA;;;BA)(A;;GA;;;SY)(A;;0x100002;;;%s)", alice_sid);
    ConvertStringSecurityDescriptorToSecurityDescriptorA(esddl, SDDL_REVISION_1, &esd, NULL);
    check("SetKernelObjectSecurity (event)", SetKernelObjectSecurity(ev, DACL_SECURITY_INFORMATION, esd), "error %lu", GetLastError());
    code = run_as(at, "user2");
    check("CreateProcessAsUser(alice) after the ACL changes: allowed", code == 0, "exit code %lu", code);
    check("alice set the event", WaitForSingleObject(ev, 0) == WAIT_OBJECT_0, "");
    v = 0; n = 4;
    RegQueryValueExA(k, "ByAlice", NULL, NULL, (BYTE *)&v, &n);
    check("alice's registry value is there", v == 77, "%lu", v);
    RegCloseKey(k);
    /* an administrator who is not elevated: the filtered token cannot be used for more */
    HANDLE bt = NULL;
    check("LogonUser(boss): an administrator gets the filtered token", LogonUserW(L"boss", NULL, L"Boss#2026", LOGON32_LOGON_INTERACTIVE, 0, &bt) &&
          token_dword(bt, TokenElevationType) == TokenElevationTypeLimited, "error %lu", GetLastError());
    RegFlushKey(HKEY_LOCAL_MACHINE);
    printf("RESULT sectest %s phase=1 checks=%d failed=%d\n", failed ? "FAILED" : "OK", checks, failed);
    return failed ? 1 : 0;
}
