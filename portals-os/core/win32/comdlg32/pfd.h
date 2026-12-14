/*
 * pfd.h - the Portals file dialog (win32/comdlg32/user/filedlg.c): one
 * Windows 11 style dialog behind GetOpenFileName / GetSaveFileName,
 * shell32's SHBrowseForFolder and the IFileDialog COM objects.
 */
#ifndef PORTALS_PFD_H
#define PORTALS_PFD_H

typedef struct {
    HWND owner;
    int save;                 /* Save button, overwrite prompt, default extension */
    int folders;              /* choose a folder (SHBrowseForFolder, FOS_PICKFOLDERS) */
    int multi;                /* several files (OFN_ALLOWMULTISELECT) */
    DWORD flags;              /* OFN_* */
    const wchar *title, *ok_label;
    const wchar *filters;     /* "Text files\0*.txt\0All files\0*.*\0\0" or NULL */
    int filter_index;         /* 1-based in, chosen one out */
    const wchar *initial_dir, *initial_name, *def_ext;
    wchar *result;            /* full path; multi: "dir\0name1\0name2\0\0" (one file: its full path) */
    int result_cch;
    int name_offset, ext_offset;   /* in result (nFileOffset / nFileExtension) */
} pfd_params;

/* 1 = OK, 0 = cancelled, -1 = the result buffer is too small (needed size in result_cch) */
#ifdef PFD_IMPL
int portals_file_dialog(pfd_params *p);
#else
int portals_file_dialog(pfd_params *p) __attribute__((weak));   /* comdlg32 may be left out of the build */
#endif
#endif
