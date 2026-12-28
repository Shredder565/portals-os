/*
 * files.h - the Win32 file API of portals.dll (files.c), for kernel32.c's
 * export table and for the C runtime's file functions (crtfile.c).
 * Functions are named k32f_<Win32 name>; FILES_EXPORTS lists them under
 * their real names (kernel32.c puts it into kernel32_exports).
 */
#ifndef PORTALS_USER_FILES_H
#define PORTALS_USER_FILES_H
#include "user.h"

typedef khandle HANDLE_;
#define F_INVALID_HANDLE ((HANDLE_)~0ull)

/* the ones the C runtime uses */
HANDLE_ STDCALL k32f_CreateFileA(const char *name, u32 access, u32 share, void *sa, u32 disp, u32 flags, HANDLE_ tmpl);
int  STDCALL k32f_ReadFile(HANDLE_ h, void *buf, u32 n, u32 *got, void *ovl);
int  STDCALL k32f_WriteFile(HANDLE_ h, const void *buf, u32 n, u32 *done, void *ovl);
int  STDCALL k32f_SetFilePointerEx(HANDLE_ h, s64 dist, s64 *newpos, u32 method);
int  STDCALL k32f_SetEndOfFile(HANDLE_ h);
int  STDCALL k32f_FlushFileBuffers(HANDLE_ h);
u32  STDCALL k32f_GetFileType(HANDLE_ h);
int  STDCALL k32f_GetFileSizeEx(HANDLE_ h, s64 *size);
int  STDCALL k32f_DeleteFileA(const char *name);
int  STDCALL k32f_MoveFileExA(const char *from, const char *to, u32 flags);
int  STDCALL k32f_CreateDirectoryA(const char *name, void *sa);
int  STDCALL k32f_RemoveDirectoryA(const char *name);
int  STDCALL k32f_SetCurrentDirectoryA(const char *name);
u32  STDCALL k32f_GetCurrentDirectoryA(u32 size, char *buf);
u32  STDCALL k32f_GetFullPathNameA(const char *name, u32 size, char *buf, char **filepart);

/* Kernel-level helpers (no SetLastError): 0 or a Win32 error. */
typedef struct {
    u32 attr; u32 nlinks; u64 size, ctime, atime, mtime, index; u32 serial;
    char short_name[14]; char name[770];
} f_info;                                       /* = wf_info (fs/win32/files_abi.h) */
u32  f_stat(const char *path, f_info *out);
u32  f_fstat(HANDLE_ h, f_info *out);
u32  f_find_first(const char *pattern, f_info *out, HANDLE_ *h);
u32  f_find_next(HANDLE_ h, f_info *out);
int  f_is_console(HANDLE_ h);
void f_set_err(u32 e);

#define FILES_EXPORTS \
    { "AreFileApisANSI", (void *)k32f_AreFileApisANSI }, { "CopyFileA", (void *)k32f_CopyFileA }, \
    { "CopyFileW", (void *)k32f_CopyFileW }, { "CreateDirectoryA", (void *)k32f_CreateDirectoryA }, \
    { "CreateDirectoryW", (void *)k32f_CreateDirectoryW }, { "CreateFileA", (void *)k32f_CreateFileA }, \
    { "CreateFileW", (void *)k32f_CreateFileW }, { "DeleteFileA", (void *)k32f_DeleteFileA }, \
    { "DeleteFileW", (void *)k32f_DeleteFileW }, { "FindClose", (void *)k32f_FindClose }, \
    { "FindFirstFileA", (void *)k32f_FindFirstFileA }, { "FindFirstFileExA", (void *)k32f_FindFirstFileExA }, \
    { "FindFirstFileExW", (void *)k32f_FindFirstFileExW }, { "FindFirstFileW", (void *)k32f_FindFirstFileW }, \
    { "FindNextFileA", (void *)k32f_FindNextFileA }, { "FindNextFileW", (void *)k32f_FindNextFileW }, \
    { "FlushFileBuffers", (void *)k32f_FlushFileBuffers }, { "GetCurrentDirectoryA", (void *)k32f_GetCurrentDirectoryA }, \
    { "GetCurrentDirectoryW", (void *)k32f_GetCurrentDirectoryW }, { "GetDiskFreeSpaceA", (void *)k32f_GetDiskFreeSpaceA }, \
    { "GetDiskFreeSpaceExA", (void *)k32f_GetDiskFreeSpaceExA }, { "GetDiskFreeSpaceExW", (void *)k32f_GetDiskFreeSpaceExW }, \
    { "GetDiskFreeSpaceW", (void *)k32f_GetDiskFreeSpaceW }, { "GetDriveTypeA", (void *)k32f_GetDriveTypeA }, \
    { "GetDriveTypeW", (void *)k32f_GetDriveTypeW }, { "GetFileAttributesA", (void *)k32f_GetFileAttributesA }, \
    { "GetFileAttributesExA", (void *)k32f_GetFileAttributesExA }, { "GetFileAttributesExW", (void *)k32f_GetFileAttributesExW }, \
    { "GetFileAttributesW", (void *)k32f_GetFileAttributesW }, { "GetFileInformationByHandle", (void *)k32f_GetFileInformationByHandle }, \
    { "GetFileSize", (void *)k32f_GetFileSize }, { "GetFileSizeEx", (void *)k32f_GetFileSizeEx }, \
    { "GetFileTime", (void *)k32f_GetFileTime }, { "GetFileType", (void *)k32f_GetFileType }, \
    { "GetFinalPathNameByHandleW", (void *)k32f_GetFinalPathNameByHandleW }, { "GetFullPathNameA", (void *)k32f_GetFullPathNameA }, \
    { "GetFullPathNameW", (void *)k32f_GetFullPathNameW }, { "GetLogicalDriveStringsW", (void *)k32f_GetLogicalDriveStringsW }, \
    { "GetLogicalDrives", (void *)k32f_GetLogicalDrives }, { "GetLongPathNameW", (void *)k32f_GetLongPathNameW }, \
    { "GetShortPathNameW", (void *)k32f_GetLongPathNameW }, { "GetTempFileNameA", (void *)k32f_GetTempFileNameA }, \
    { "GetTempFileNameW", (void *)k32f_GetTempFileNameW }, { "GetTempPathA", (void *)k32f_GetTempPathA }, \
    { "GetTempPathW", (void *)k32f_GetTempPathW }, { "GetTempPath2W", (void *)k32f_GetTempPathW }, \
    { "GetVolumeInformationA", (void *)k32f_GetVolumeInformationA }, { "GetVolumeInformationW", (void *)k32f_GetVolumeInformationW }, \
    { "LockFile", (void *)k32f_LockFile }, { "LockFileEx", (void *)k32f_LockFileEx }, \
    { "MoveFileA", (void *)k32f_MoveFileA }, { "MoveFileExA", (void *)k32f_MoveFileExA }, \
    { "MoveFileExW", (void *)k32f_MoveFileExW }, { "MoveFileW", (void *)k32f_MoveFileW }, \
    { "ReadFile", (void *)k32f_ReadFile }, { "RemoveDirectoryA", (void *)k32f_RemoveDirectoryA }, \
    { "RemoveDirectoryW", (void *)k32f_RemoveDirectoryW }, { "SetCurrentDirectoryA", (void *)k32f_SetCurrentDirectoryA }, \
    { "SetCurrentDirectoryW", (void *)k32f_SetCurrentDirectoryW }, { "SetEndOfFile", (void *)k32f_SetEndOfFile }, \
    { "SetFileApisToANSI", (void *)k32f_SetFileApisToANSI }, { "SetFileApisToOEM", (void *)k32f_SetFileApisToANSI }, \
    { "SetFileAttributesA", (void *)k32f_SetFileAttributesA }, { "SetFileAttributesW", (void *)k32f_SetFileAttributesW }, \
    { "SetFilePointer", (void *)k32f_SetFilePointer }, { "SetFilePointerEx", (void *)k32f_SetFilePointerEx }, \
    { "SetFileTime", (void *)k32f_SetFileTime }, { "UnlockFile", (void *)k32f_UnlockFile }, \
    { "UnlockFileEx", (void *)k32f_UnlockFileEx }, { "WriteFile", (void *)k32f_WriteFile },

/* declarations of everything in the table */
#define F(ret, name, ...) ret STDCALL k32f_##name(__VA_ARGS__);
F(int, AreFileApisANSI, void)
F(void, SetFileApisToANSI, void)
F(int, CopyFileA, const char *, const char *, int)
F(int, CopyFileW, const wchar *, const wchar *, int)
F(int, CreateDirectoryW, const wchar *, void *)
F(HANDLE_, CreateFileW, const wchar *, u32, u32, void *, u32, u32, HANDLE_)
F(int, DeleteFileW, const wchar *)
F(int, FindClose, HANDLE_)
F(HANDLE_, FindFirstFileA, const char *, void *)
F(HANDLE_, FindFirstFileExA, const char *, int, void *, int, void *, u32)
F(HANDLE_, FindFirstFileExW, const wchar *, int, void *, int, void *, u32)
F(HANDLE_, FindFirstFileW, const wchar *, void *)
F(int, FindNextFileA, HANDLE_, void *)
F(int, FindNextFileW, HANDLE_, void *)
F(u32, GetCurrentDirectoryW, u32, wchar *)
F(int, GetDiskFreeSpaceA, const char *, u32 *, u32 *, u32 *, u32 *)
F(int, GetDiskFreeSpaceW, const wchar *, u32 *, u32 *, u32 *, u32 *)
F(int, GetDiskFreeSpaceExA, const char *, u64 *, u64 *, u64 *)
F(int, GetDiskFreeSpaceExW, const wchar *, u64 *, u64 *, u64 *)
F(u32, GetDriveTypeA, const char *)
F(u32, GetDriveTypeW, const wchar *)
F(u32, GetFileAttributesA, const char *)
F(u32, GetFileAttributesW, const wchar *)
F(int, GetFileAttributesExA, const char *, int, void *)
F(int, GetFileAttributesExW, const wchar *, int, void *)
F(int, GetFileInformationByHandle, HANDLE_, void *)
F(u32, GetFileSize, HANDLE_, u32 *)
F(int, GetFileTime, HANDLE_, u64 *, u64 *, u64 *)
F(u32, GetFinalPathNameByHandleW, HANDLE_, wchar *, u32, u32)
F(u32, GetFullPathNameW, const wchar *, u32, wchar *, wchar **)
F(u32, GetLogicalDriveStringsW, u32, wchar *)
F(u32, GetLogicalDrives, void)
F(u32, GetLongPathNameW, const wchar *, wchar *, u32)
F(u32, GetTempFileNameA, const char *, const char *, u32, char *)
F(u32, GetTempFileNameW, const wchar *, const wchar *, u32, wchar *)
F(u32, GetTempPathA, u32, char *)
F(u32, GetTempPathW, u32, wchar *)
F(int, GetVolumeInformationA, const char *, char *, u32, u32 *, u32 *, u32 *, char *, u32)
F(int, GetVolumeInformationW, const wchar *, wchar *, u32, u32 *, u32 *, u32 *, wchar *, u32)
F(int, LockFile, HANDLE_, u32, u32, u32, u32)
F(int, UnlockFile, HANDLE_, u32, u32, u32, u32)
F(int, LockFileEx, HANDLE_, u32, u32, u32, u32, void *)
F(int, UnlockFileEx, HANDLE_, u32, u32, u32, void *)
F(int, MoveFileA, const char *, const char *)
F(int, MoveFileW, const wchar *, const wchar *)
F(int, MoveFileExW, const wchar *, const wchar *, u32)
F(int, RemoveDirectoryW, const wchar *)
F(int, SetCurrentDirectoryW, const wchar *)
F(int, SetFileAttributesA, const char *, u32)
F(int, SetFileAttributesW, const wchar *, u32)
F(u32, SetFilePointer, HANDLE_, s32, s32 *, u32)
F(int, SetFileTime, HANDLE_, const u64 *, const u64 *, const u64 *)
#undef F
#endif
