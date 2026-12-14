/*
 * cm_abi.h - the registry system calls (kernel: src/cm.c, user mode:
 * src/user/advapi32.c, which also has ntdll's Nt*Key functions on top of
 * them). Numbers 0x1A00..0x1A3F (kapi.h extension range).
 *
 * The calls take the NT structures directly (OBJECT_ATTRIBUTES,
 * UNICODE_STRING, the KEY_*_INFORMATION classes of NtQueryKey /
 * NtEnumerateKey / NtQueryValueKey) and return an NTSTATUS, so ntdll's
 * functions are thin wrappers. Key handles are kernel objects in the
 * process handle table (NtClose / CloseHandle / DuplicateHandle work).
 *
 * Names: "\Registry\Machine\...", "\Registry\User\<SID>\..." like Windows;
 * "\Registry\ClassesRoot" is the merged HKEY_CLASSES_ROOT view (the user's
 * Software\Classes over HKLM\Software\Classes).
 */
#ifndef PORTALS_CM_ABI_H
#define PORTALS_CM_ABI_H

#define CM_SYS_OPEN         0x1A00  /* (u64 *handle, u32 access, const OBJECT_ATTRIBUTES *oa, u32 options, u32 *disposition, u32 create) */
#define CM_SYS_QUERY_VALUE  0x1A01  /* (h, const UNICODE_STRING *name, u32 class, void *buf, u32 len, u32 *retlen) */
#define CM_SYS_SET_VALUE    0x1A02  /* (h, const UNICODE_STRING *name, u32 type, const void *data, u32 size) */
#define CM_SYS_DELETE_VALUE 0x1A03  /* (h, const UNICODE_STRING *name) */
#define CM_SYS_DELETE_KEY   0x1A04  /* (h) */
#define CM_SYS_ENUM_KEY     0x1A05  /* (h, u32 index, u32 class, void *buf, u32 len, u32 *retlen) */
#define CM_SYS_ENUM_VALUE   0x1A06  /* (h, u32 index, u32 class, void *buf, u32 len, u32 *retlen) */
#define CM_SYS_QUERY_KEY    0x1A07  /* (h, u32 class, void *buf, u32 len, u32 *retlen) */
#define CM_SYS_FLUSH        0x1A08  /* (h) write the hive to its file now */
#define CM_SYS_NOTIFY       0x1A09  /* (h, event handle or 0, u32 filter, u32 subtree, u32 async) */
#define CM_SYS_INFO         0x1A0A  /* (op CMI_*, wchar *buf, u32 chars) -> length, or ~0 */

enum { CMI_USER_NAME, CMI_USER_SID, CMI_PROFILE_DIR, CMI_COMPUTER_NAME };

/* the one user of this first version (cm.c creates C:\Users\User) */
#define CM_USER_NAME "User"
#define CM_USER_SID  "S-1-5-21-3623811015-3361044348-30300820-1001"

/* NTSTATUS values the registry returns */
#define CMST_SUCCESS              0x00000000u
#define CMST_BUFFER_OVERFLOW      0x80000005u
#define CMST_NO_MORE_ENTRIES      0x8000001Au
#define CMST_NOT_IMPLEMENTED      0xC0000002u
#define CMST_INVALID_INFO_CLASS   0xC0000003u
#define CMST_ACCESS_VIOLATION     0xC0000005u
#define CMST_INVALID_HANDLE       0xC0000008u
#define CMST_INVALID_PARAMETER    0xC000000Du
#define CMST_NO_MEMORY            0xC0000017u
#define CMST_ACCESS_DENIED        0xC0000022u
#define CMST_BUFFER_TOO_SMALL     0xC0000023u
#define CMST_OBJECT_TYPE_MISMATCH 0xC0000024u
#define CMST_NAME_INVALID         0xC0000033u
#define CMST_NAME_NOT_FOUND       0xC0000034u
#define CMST_CANNOT_DELETE        0xC0000121u
#define CMST_KEY_DELETED          0xC000017Cu
#define CMST_CHILD_MUST_BE_VOLATILE 0xC0000181u
#define CMST_TOO_LATE             0xC0000189u

#endif
