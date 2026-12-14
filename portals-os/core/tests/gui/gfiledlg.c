/*
 * gfiledlg.c - the GUI test of the common dialogs (tests/gui/gui-test.py):
 *   1. GetSaveFileNameW starting in C:\ ; the driver clicks Documents in the
 *      navigation pane, types a name, presses Enter; the default extension
 *      is added; the program writes the file and checks it exists;
 *   2. GetSaveFileNameW again with that name: the overwrite prompt
 *      (OFN_OVERWRITEPROMPT) - the driver answers Yes with Enter;
 *   3. GetOpenFileNameA (ANSI) in Documents: the driver clicks the file and
 *      presses Enter; the program reads it back;
 *   4. TaskDialogIndirect with two custom buttons (Enter = the default);
 *   5. ChooseColor starting at a colour (Enter = OK keeps it);
 *   6. ChooseFont from a LOGFONT (Enter = OK);
 *   7. the IFileOpenDialog COM object picking a folder (Enter = the current one);
 *   8. SHBrowseForFolderW (Enter).
 * Prints "GUITEST filedlg ..." lines.
 */
#define UNICODE
#define _UNICODE
#define COBJMACROS
#include <windows.h>
#include <shobjidl.h>
#include <commdlg.h>
#include <commctrl.h>
#include <shlobj.h>
#include <stdio.h>

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("GUITEST filedlg ");
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}

static void run(HWND h)
{
    wchar_t file[MAX_PATH] = L"", docs[MAX_PATH];
    SHGetFolderPathW(NULL, CSIDL_PERSONAL, NULL, 0, docs);
    OPENFILENAMEW o = { sizeof o };
    o.hwndOwner = h;
    o.lpstrFilter = L"Text documents (*.txt)\0*.txt\0All files (*.*)\0*.*\0";
    o.nFilterIndex = 1;
    o.lpstrFile = file; o.nMaxFile = MAX_PATH;
    o.lpstrInitialDir = L"C:\\";
    o.lpstrDefExt = L"txt";
    o.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER;
    BOOL ok = GetSaveFileNameW(&o);
    if (!ok) { say("save cancelled err=%lu", CommDlgExtendedError()); PostMessageW(h, WM_CLOSE, 0, 0); return; }
    HANDLE f = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD n = 0;
    WriteFile(f, "hello from gfiledlg", 19, &n, NULL);
    CloseHandle(f);
    say("saved [%ls] title offset %d ext offset %d exists=%d", file, o.nFileOffset, o.nFileExtension, GetFileAttributesW(file) != INVALID_FILE_ATTRIBUTES);

    /* 2. the same name again: overwrite prompt */
    wchar_t again[MAX_PATH];
    wcscpy(again, file);
    o.lpstrFile = again; o.lpstrInitialDir = NULL;
    ok = GetSaveFileNameW(&o);
    say("overwrite %s [%ls]", ok ? "yes" : "no", again);

    /* 3. open it again (ANSI) */
    char afile[MAX_PATH] = "";
    OPENFILENAMEA oa = { sizeof oa };
    oa.hwndOwner = h;
    oa.lpstrFilter = "All files\0*.*\0";
    oa.lpstrFile = afile; oa.nMaxFile = MAX_PATH;
    char adocs[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, docs, -1, adocs, MAX_PATH, NULL, NULL);
    oa.lpstrInitialDir = adocs;
    oa.Flags = OFN_FILEMUSTEXIST | OFN_EXPLORER;
    ok = GetOpenFileNameA(&oa);
    char content[64] = "";
    if (ok) { FILE *fp = fopen(afile, "rb"); if (fp) { content[fread(content, 1, 63, fp)] = 0; fclose(fp); } }
    say("opened %d [%s] content=[%s]", ok, afile, content);

    /* 4. a task dialog */
    TASKDIALOG_BUTTON btns[2] = { { 101, L"Keep the file" }, { 102, L"Delete it" } };
    TASKDIALOGCONFIG tc = { sizeof tc };
    tc.hwndParent = h;
    tc.pszWindowTitle = L"Portals";
    tc.pszMainInstruction = L"The file was saved and opened again";
    tc.pszContent = L"TaskDialogIndirect with two custom buttons, a verification box and the information icon.";
    tc.pszMainIcon = TD_INFORMATION_ICON;
    tc.cButtons = 2; tc.pButtons = btns; tc.nDefaultButton = 101;
    tc.pszVerificationText = L"Do not ask again";
    tc.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    int button = 0;
    BOOL verify = FALSE;
    HRESULT r = TaskDialogIndirect(&tc, &button, NULL, &verify);
    say("taskdialog hr=0x%08lx button=%d verify=%d", (unsigned long)r, button, verify);

    /* 5. a colour */
    static COLORREF custom[16];
    CHOOSECOLORW cc = { sizeof cc };
    cc.hwndOwner = h; cc.rgbResult = RGB(232, 115, 26); cc.lpCustColors = custom; cc.Flags = CC_RGBINIT | CC_FULLOPEN;
    ok = ChooseColorW(&cc);
    say("color %d %06lx", ok, (unsigned long)cc.rgbResult);

    /* 6. a font */
    LOGFONTW lf = { 0 };
    lf.lfHeight = -16; lf.lfWeight = FW_BOLD;
    wcscpy(lf.lfFaceName, L"Consolas");
    CHOOSEFONTW cf = { sizeof cf };
    cf.hwndOwner = h; cf.lpLogFont = &lf; cf.Flags = CF_INITTOLOGFONTSTRUCT | CF_SCREENFONTS;
    ok = ChooseFontW(&cf);
    say("font %d [%ls] weight %ld points %d", ok, lf.lfFaceName, (long)lf.lfWeight, cf.iPointSize / 10);

    /* 7. the Common Item Dialog, picking a folder */
    IFileOpenDialog *fd = NULL;
    r = CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&fd);
    if (SUCCEEDED(r)) {
        IShellItem *start = NULL;
        SHCreateItemFromParsingName(docs, NULL, &IID_IShellItem, (void **)&start);
        IFileOpenDialog_SetOptions(fd, FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        IFileOpenDialog_SetFolder(fd, start);
        IFileOpenDialog_SetTitle(fd, L"Pick a folder");
        r = IFileOpenDialog_Show(fd, h);
        IShellItem *res = NULL;
        LPWSTR path = NULL;
        if (SUCCEEDED(r) && SUCCEEDED(IFileOpenDialog_GetResult(fd, &res))) { IShellItem_GetDisplayName(res, SIGDN_FILESYSPATH, &path); IShellItem_Release(res); }
        say("ifiledialog hr=0x%08lx folder [%ls]", (unsigned long)r, path ? path : L"");
        CoTaskMemFree(path);
        if (start) IShellItem_Release(start);
        IFileOpenDialog_Release(fd);
    } else say("ifiledialog create failed 0x%08lx", (unsigned long)r);

    /* 8. SHBrowseForFolder */
    wchar_t disp[MAX_PATH] = L"";
    BROWSEINFOW bi = { h };
    bi.pszDisplayName = disp; bi.lpszTitle = L"Choose a folder"; bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    wchar_t got[MAX_PATH] = L"";
    if (pidl) { SHGetPathFromIDListW(pidl, got); CoTaskMemFree(pidl); }
    say("browse [%ls] display [%ls]", got, disp);
    PostMessageW(h, WM_CLOSE, 0, 0);
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_APP: run(h); return 0;
    case WM_DESTROY: say("closed"); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev; (void)cmd;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"PortalsDialogs";
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1); wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    HWND h = CreateWindowW(L"PortalsDialogs", L"Common dialogs", WS_OVERLAPPEDWINDOW, 60, 40, 420, 200, NULL, NULL, inst, NULL);
    ShowWindow(h, show);
    UpdateWindow(h);
    PostMessageW(h, WM_APP, 0, 0);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}
