/* inirich.c - what setup programs use besides files and the registry: INI files (GetPrivateProfileString and its family), wsprintf's
 * %Id, a program whose name does not end in .exe, the EDIT control's word wrap, the rich edit control's streams, tree view state
 * pictures, icons out of a program, dialog pages (DS_CONTROL). */
#include <windows.h>
#include <commctrl.h>
#include <richedit.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include "t.h"

static const char *stream; static size_t at;
static DWORD CALLBACK feed(DWORD_PTR c, LPBYTE b, LONG n, LONG *got) { (void)c; size_t k = strlen(stream) - at; if (k > 7) k = 7; if (k > (size_t)n) k = (size_t)n; memcpy(b, stream + at, k); at += k; *got = (LONG)k; return 0; }        /* in small pieces */
static DWORD CALLBACK take(DWORD_PTR c, LPBYTE b, LONG n, LONG *got) { strncat((char *)c, (char *)b, (size_t)n); *got = n; return 0; }
static char *file(const char *f, char *b, size_t n) { FILE *h = fopen(f, "rb"); b[0] = 0; if (h) { b[fread(b, 1, n - 1, h)] = 0; fclose(h); } return b; }
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }
static INT_PTR CALLBACK page(HWND h, UINT m, WPARAM w, LPARAM l) { (void)h; (void)m; (void)w; (void)l; return 0; }

#ifdef _WIN64
#define NEG_ -5000000000ll
#define NEGS L"-5000000000"
#define HEX_ 0x123456789ll
#define HEXS L"123456789"
#else
#define NEG_ -500000000
#define NEGS L"-500000000"
#define HEX_ 0x12345678
#define HEXS L"12345678"
#endif
int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "sub")) return 42;
    char b[600], w[300]; WCHAR wb[300]; const char *f = "C:\\INIT.INI"; FILE *h = fopen(f, "wb");
    /* ---- INI files ---- */
    fputs("; a comment\r\n[One]\r\nkey = value \r\nQuoted=\" with blanks \"\r\n;x=1\r\nnum=0x1F\r\nneg=-7abc\r\n\r\n[ two ]\r\nb=2\r\nno equals sign\r\nc=\r\n", h); fclose(h);
    CHECK(GetPrivateProfileStringA("one", "KEY", "def", b, 600, f) == 5 && !strcmp(b, "value"));
    CHECK(GetPrivateProfileStringA("One", "quoted", "", b, 600, f) == 13 && !strcmp(b, " with blanks "));
    CHECK(GetPrivateProfileStringA("One", "gone", "def  ", b, 600, f) == 3 && !strcmp(b, "def"));
    CHECK(GetPrivateProfileStringA("two", "c", "def", b, 600, f) == 0 && !b[0]);
    CHECK(GetPrivateProfileIntA("One", "num", 5, f) == 31 && (int)GetPrivateProfileIntA("One", "neg", 5, f) == -7 && GetPrivateProfileIntA("One", "nix", 5, f) == 5);
    CHECK(GetPrivateProfileStringA("One", "key", "", b, 4, f) == 3 && !strcmp(b, "val"));                                             /* cut short */
    CHECK(GetPrivateProfileSectionNamesA(b, 600, f) == 8 && !memcmp(b, "One\0two\0", 9));
    CHECK(GetPrivateProfileStringA("One", NULL, "", b, 600, f) == 19 && !memcmp(b, "key\0Quoted\0num\0neg\0", 20));
    CHECK(GetPrivateProfileSectionA("two", b, 600, f) == 22 && !memcmp(b, "b=2\0no equals sign\0c=\0", 23));
    CHECK(WritePrivateProfileStringA("One", "Key", "new", f) && WritePrivateProfileStringA("One", "added", "x y", f) && WritePrivateProfileStringA("two", "b", NULL, f) && WritePrivateProfileStringA("three", "z", "26", f));
    CHECK(!strcmp(file(f, b, 600), "; a comment\r\n[One]\r\nkey = new\r\nQuoted=\" with blanks \"\r\n;x=1\r\nnum=0x1F\r\nneg=-7abc\r\nadded=x y\r\n\r\n[ two ]\r\nno equals sign\r\nc=\r\n[three]\r\nz=26\r\n"));
    CHECK(WritePrivateProfileStringA("One", NULL, NULL, f) && !strcmp(file(f, b, 600), "; a comment\r\n[ two ]\r\nno equals sign\r\nc=\r\n[three]\r\nz=26\r\n"));
    CHECK(WritePrivateProfileSectionA("three", "a=1\0b=2\0", f) && GetPrivateProfileIntA("three", "b", 0, f) == 2 && GetPrivateProfileIntA("three", "z", 0, f) == 0);
    struct { int x; char y[5]; } s1 = { 1234567, "abcd" }, s2 = { 0 };
    CHECK(WritePrivateProfileStructA("S", "s", &s1, sizeof s1, f) && GetPrivateProfileStructA("S", "s", &s2, sizeof s2, f) && !memcmp(&s1, &s2, sizeof s1));
    HANDLE u = CreateFileA("C:\\INIU.INI", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); DWORD n; WriteFile(u, L"\xFEFF", 2, &n, NULL); CloseHandle(u);
    CHECK(WritePrivateProfileStringW(L"\x65E5", L"k", L"\x672C\x263A", L"C:\\INIU.INI") && GetPrivateProfileStringW(L"\x65E5", L"k", L"", wb, 300, L"C:\\INIU.INI") == 2 && !wcscmp(wb, L"\x672C\x263A"));        /* a UTF-16 file stays one */
    CHECK(GetPrivateProfileStringA("a", "b", "none", b, 600, "C:\\no such.ini") == 4 && !strcmp(b, "none"));
    DeleteFileA(f); DeleteFileA("C:\\INIU.INI");
    /* ---- names, formats ---- */
    wsprintfW(wb, L"%Id %Ix %I64d %I32u %5d|%-4s|%S", (INT_PTR)NEG_, (INT_PTR)HEX_, 1ll << 40, 7u, 42, L"ab", "narrow"); CHECK(!wcscmp(wb, NEGS L" " HEXS L" 1099511627776 7    42|ab  |narrow"));
    GetModuleFileNameA(NULL, w, 300); CHECK(CopyFileA(w, "C:\\INIR.TMP", FALSE));
    STARTUPINFOA si = { .cb = sizeof si }; PROCESS_INFORMATION pi; DWORD code = 0; strcpy(b, "\"C:\\INIR.TMP\" sub");
    CHECK(CreateProcessA(NULL, b, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)); WaitForSingleObject(pi.hProcess, INFINITE); GetExitCodeProcess(pi.hProcess, &code); CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CHECK(code == 42); DeleteFileA("C:\\INIR.TMP");
    void *(WINAPI *clone)(HWND, int, BOOL) = (void *)GetProcAddress(LoadLibraryA("shell32.dll"), (LPCSTR)89); void *l = clone ? clone(NULL, CSIDL_PROGRAMS, TRUE) : NULL; CHECK(l && SHGetPathFromIDListA(l, b) && strstr(b, "Start Menu")); CoTaskMemFree(l);
    /* ---- EDIT: words go to the next line where the box ends ---- */
    WNDCLASSW wc = { .lpfnWndProc = proc, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"inirich" }; RegisterClassW(&wc);
    HWND top = CreateWindowExW(0, L"inirich", L"", WS_POPUP, 0, 0, 300, 200, NULL, NULL, wc.hInstance, NULL), e = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE, 0, 0, 200, 100, top, NULL, wc.hInstance, NULL), e2 = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_AUTOHSCROLL, 0, 0, 200, 100, top, NULL, wc.hInstance, NULL);
    const char *text = "one two three four five six seven eight nine ten eleven twelve thirteen fourteen\r\nlast"; SetWindowTextA(e, text); SetWindowTextA(e2, text);
    const int lines = (int)SendMessageA(e, EM_GETLINECOUNT, 0, 0); CHECK(lines > 3 && lines < 12 && SendMessageA(e2, EM_GETLINECOUNT, 0, 0) == 2);
    int ok = 1, second = (int)SendMessageA(e, EM_LINEINDEX, 1, 0); for (int i = 1; i < lines - 1; i++) { const int p = (int)SendMessageA(e, EM_LINEINDEX, (WPARAM)i, 0); if (p <= 0 || text[p - 1] != ' ' || SendMessageA(e, EM_LINEFROMCHAR, (WPARAM)p, 0) != i || SendMessageA(e, EM_LINEFROMCHAR, (WPARAM)p - 1, 0) != i - 1) ok = 0; } CHECK(ok);
    GetWindowTextA(e, b, 600); CHECK(!strcmp(b, text));                                                                                 /* the text itself is as it was */
    MoveWindow(e, 0, 0, 120, 100, FALSE); CHECK(SendMessageA(e, EM_GETLINECOUNT, 0, 0) > lines && SendMessageA(e, EM_LINEINDEX, 1, 0) < second);
    /* ---- rich edit ---- */
    LoadLibraryA("riched20.dll"); HWND r = CreateWindowExW(0, L"RichEdit20W", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY, 0, 0, 280, 100, top, NULL, wc.hInstance, NULL); CHECK(r != NULL);
    stream = "{\\rtf1\\ansi{\\fonttbl{\\f0 Arial;}}{\\*\\generator x;}\\f0\\fs20 Licence\\par \\b bold\\b0  \\'e4\\u8364?\\{x\\}\\par}"; at = 0; EDITSTREAM es = { 0, 0, feed };
    SendMessageW(r, EM_STREAMIN, SF_RTF, (LPARAM)&es); GetWindowTextW(r, wb, 300); CHECK(!wcscmp(wb, L"Licence\r\nbold \xE4\x20AC{x}\r\n"));
    stream = "plain\ntext\r\nhere"; at = 0; SendMessageW(r, EM_STREAMIN, SF_TEXT, (LPARAM)&es); GetWindowTextA(r, b, 600); CHECK(!strcmp(b, "plain\r\ntext\r\nhere"));
    CHARRANGE cr = { 6, 10 }; SendMessageW(r, EM_EXSETSEL, 0, (LPARAM)&cr); SendMessageW(r, EM_GETSELTEXT, 0, (LPARAM)wb); CHECK(!wcscmp(wb, L"text")); cr.cpMin = 0; SendMessageW(r, EM_EXGETSEL, 0, (LPARAM)&cr); CHECK(cr.cpMin == 6 && cr.cpMax == 10);       /* a line end counts as one character */
    FINDTEXTEXW ft = { { 0, -1 }, L"HERE", { 0, 0 } }; CHECK(SendMessageW(r, EM_FINDTEXTEXW, FR_DOWN, (LPARAM)&ft) == 11 && ft.chrgText.cpMax == 15);
    b[0] = 0; EDITSTREAM eo = { (DWORD_PTR)b, 0, take }; SendMessageW(r, EM_STREAMOUT, SF_TEXT, (LPARAM)&eo); CHECK(!strcmp(b, "plain\r\ntext\r\nhere"));
    b[0] = 0; SendMessageW(r, EM_STREAMOUT, SF_RTF, (LPARAM)&eo); CHECK(strstr(b, "plain\\par") && b[strlen(b) - 1] == '}');
    /* ---- tree view: a state picture is a place of its own ---- */
    INITCOMMONCONTROLSEX ic = { sizeof ic, ICC_TREEVIEW_CLASSES }; InitCommonControlsEx(&ic); HWND t = CreateWindowExW(0, WC_TREEVIEWW, L"", WS_CHILD | WS_VISIBLE | TVS_CHECKBOXES, 0, 0, 200, 100, top, NULL, wc.hInstance, NULL);
    TVINSERTSTRUCTW ti = { .hInsertAfter = TVI_LAST, .item = { .mask = TVIF_TEXT, .pszText = L"item" } }; HTREEITEM it = (HTREEITEM)SendMessageW(t, TVM_INSERTITEMW, 0, (LPARAM)&ti); CHECK(it && TreeView_GetCheckState(t, it) == 0); TreeView_SetCheckState(t, it, TRUE); CHECK(TreeView_GetCheckState(t, it) == 1);
    TVHITTESTINFO hi = { { 10, 8 }, 0, NULL }; CHECK(SendMessageW(t, TVM_HITTEST, 0, (LPARAM)&hi) == (LRESULT)it && hi.flags == TVHT_ONITEMSTATEICON);
    /* ---- a page in a dialog has no frame whatever its template says ---- */
    struct { DLGTEMPLATE t; WORD m, c, x; } d = { { WS_CHILD | WS_CAPTION | DS_CONTROL, 0, 0, 0, 0, 100, 50 }, 0, 0, 0 }; HWND pg = CreateDialogIndirectParamW(wc.hInstance, &d.t, top, page, 0); RECT ra, rb; CHECK(pg != NULL); GetWindowRect(pg, &ra); GetClientRect(pg, &rb); CHECK(ra.right - ra.left == rb.right && !(GetWindowLongW(pg, GWL_STYLE) & WS_CAPTION) && (GetWindowLongW(pg, GWL_EXSTYLE) & WS_EX_CONTROLPARENT));
    DestroyWindow(top);
    DONE("inirich");
}
