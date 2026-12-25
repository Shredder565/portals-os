/* ca.dll / ca.exe - custom actions of the test packages (mkpkg.py). */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <msi.h>
#include <msiquery.h>
#include <stdio.h>
#ifdef CA_EXE
int main(int n, char **a) { FILE *f = fopen(a[1], "ab"); if (!f) return 5; fprintf(f, "%s\n", n > 2 ? a[2] : ""); fclose(f); return n > 3 ? atoi(a[3]) : 0; }
#else
#define EX __declspec(dllexport) UINT __stdcall
EX SetIt(MSIHANDLE h)                                          /* immediate: properties, the database, a condition */
{
    char b[300], v[64] = ""; DWORD n = sizeof b; MSIHANDLE db = MsiGetActiveDatabase(h), q = 0, r = 0;
    if (MsiGetPropertyA(h, "ProductName", b, &n)) return 1603;
    if (MsiDatabaseOpenViewA(db, "SELECT `Value` FROM `Property` WHERE `Property`='ProductVersion'", &q) || MsiViewExecute(q, 0) || MsiViewFetch(q, &r)) return 1603;
    n = sizeof v; MsiRecordGetStringA(r, 1, v, &n); MsiCloseHandle(r); MsiCloseHandle(q); MsiCloseHandle(db);
    if (MsiEvaluateConditionA(h, "ProductName AND NOT Nothing") != MSICONDITION_TRUE) return 1603;
    strcat(b, "/"); strcat(b, v); MsiSetPropertyA(h, "FROMDLL", b);
    n = sizeof b; if (MsiGetTargetPathA(h, "INSTALLDIR", b, &n)) return 1603;
    strcat(b, "deferred.txt"); MsiSetPropertyA(h, "WriteIt", b); MsiSetPropertyA(h, "UndoIt", b);
    return 0;
}
EX WriteIt(MSIHANDLE h)                                        /* deferred: only CustomActionData */
{
    char b[300]; DWORD n = sizeof b; FILE *f;
    if (!MsiGetMode(h, MSIRUNMODE_SCHEDULED) || MsiGetPropertyA(h, "CustomActionData", b, &n) || !(f = fopen(b, "wb"))) return 1603;
    n = 0; char x[4] = ""; DWORD z = 4; MsiGetPropertyA(h, "FROMDLL", x, &z);
    fprintf(f, "deferred %s", x[0] ? "WRONG: sees properties" : "ok"); fclose(f);
    return 0;
}
EX UndoIt(MSIHANDLE h) { char b[300]; DWORD n = sizeof b; if (!MsiGetPropertyA(h, "CustomActionData", b, &n)) DeleteFileA(b); return 0; }
EX Fail(MSIHANDLE h) { MSIHANDLE r = MsiCreateRecord(1); MsiRecordSetStringA(r, 0, "The test action fails on purpose"); MsiProcessMessage(h, INSTALLMESSAGE_ERROR, r); MsiCloseHandle(r); return 1603; }
EX Crash(MSIHANDLE h) { (void)h; *(volatile int *)16 = 1; return 0; }
#endif
