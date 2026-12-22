/*
 * secutil.h - the security data formats and the access check, shared by the
 * kernel (src/se.c, src/cm.c, fs hooks), portals.dll (src/user/security.c:
 * advapi32's SID/ACL/SDDL functions, AccessCheck) and the host unit tests
 * (tests/security/test_secutil.c). Pure functions on byte buffers in the
 * Windows binary layouts: no allocation, no locks.
 *
 *   SID   rev(1)=1 count(1) authority(6, big endian) sub[count](4 each)
 *   ACL   rev(1)=2 sbz(1) size(2) count(2) sbz(2), then ACEs:
 *         type(1) flags(1) size(2) mask(4) SID
 *   SD    self-relative: rev(1)=1 sbz(1) control(2) owner(4) group(4)
 *         sacl(4) dacl(4) offsets, then the parts
 *
 * Also SHA-256, HMAC-SHA256 and PBKDF2-HMAC-SHA256 for the account
 * database (the kernel's SAM; tests on the host check RFC 7914 vectors).
 */
#ifndef PORTALS_SECUTIL_H
#define PORTALS_SECUTIL_H

#ifdef SE_HOST                              /* host tests: the same types as the other host glue */
#include <stdint.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
#else
typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
#endif

#define SE_MAX_SID 68                       /* 8 + 15 * 4 */

/* ACE types and flags */
#define SE_ACE_ALLOWED 0
#define SE_ACE_DENIED  1
#define SE_ACE_AUDIT   2
#define SE_ACE_LABEL   0x11                 /* SYSTEM_MANDATORY_LABEL_ACE */
#define SE_OI 0x01                          /* OBJECT_INHERIT_ACE */
#define SE_CI 0x02                          /* CONTAINER_INHERIT_ACE */
#define SE_NP 0x04                          /* NO_PROPAGATE_INHERIT_ACE */
#define SE_IO 0x08                          /* INHERIT_ONLY_ACE */
#define SE_ID 0x10                          /* INHERITED_ACE */
/* label policy (the mask of a label ACE) */
#define SE_LABEL_NW 1
#define SE_LABEL_NR 2
#define SE_LABEL_NX 4

/* security descriptor control bits */
#define SE_OWNER_DEFAULTED 0x0001
#define SE_GROUP_DEFAULTED 0x0002
#define SE_DACL_PRESENT    0x0004
#define SE_DACL_DEFAULTED  0x0008
#define SE_SACL_PRESENT    0x0010
#define SE_DACL_AUTO_INHERITED 0x0400
#define SE_DACL_PROTECTED  0x1000
#define SE_SACL_PROTECTED  0x2000
#define SE_SELF_RELATIVE   0x8000

/* SECURITY_INFORMATION bits */
#define SE_INFO_OWNER 1
#define SE_INFO_GROUP 2
#define SE_INFO_DACL  4
#define SE_INFO_SACL  8
#define SE_INFO_LABEL 0x10

/* standard and generic rights */
#define SE_DELETE        0x00010000u
#define SE_READ_CONTROL  0x00020000u
#define SE_WRITE_DAC     0x00040000u
#define SE_WRITE_OWNER   0x00080000u
#define SE_SYNCHRONIZE   0x00100000u
#define SE_ACCESS_SYSTEM_SECURITY 0x01000000u
#define SE_MAXIMUM_ALLOWED 0x02000000u
#define SE_GENERIC_ALL   0x10000000u
#define SE_GENERIC_EXECUTE 0x20000000u
#define SE_GENERIC_WRITE 0x40000000u
#define SE_GENERIC_READ  0x80000000u

/* group attributes */
#define SE_GROUP_MANDATORY 0x1
#define SE_GROUP_ENABLED_BY_DEFAULT 0x2
#define SE_GROUP_ENABLED   0x4
#define SE_GROUP_OWNER     0x8
#define SE_GROUP_DENY_ONLY 0x10
#define SE_GROUP_INTEGRITY 0x20
#define SE_GROUP_INTEGRITY_ENABLED 0x40
#define SE_GROUP_LOGON_ID  0xC0000000u

/* privileges (LUID low part, Windows numbering) */
#define SE_PRIV_SECURITY       8
#define SE_PRIV_TAKE_OWNERSHIP 9
#define SE_PRIV_BACKUP        17
#define SE_PRIV_RESTORE       18
#define SE_PRIV_SHUTDOWN      19
#define SE_PRIV_DEBUG         20
#define SE_PRIV_CHANGE_NOTIFY 23
#define SE_PRIV_IMPERSONATE   29
#define SE_PRIV_MAX           36

/* integrity levels (RID of S-1-16-x) */
#define SE_IL_UNTRUSTED 0
#define SE_IL_LOW       0x1000
#define SE_IL_MEDIUM    0x2000
#define SE_IL_HIGH      0x3000
#define SE_IL_SYSTEM    0x4000

typedef struct { u8 rev, count, auth[6]; u32 sub[15]; } se_sid;    /* the largest SID */
typedef struct { u32 read, write, execute, all; } se_mapping;
extern const se_mapping se_map_file, se_map_key, se_map_process, se_map_thread, se_map_event,
                        se_map_mutex, se_map_sem, se_map_token, se_map_scm, se_map_service, se_map_section;

/* the caller as the access check sees it */
typedef struct { const void *sid; u32 attr; } se_group;
typedef struct {
    const void *user;                       /* the user SID */
    const se_group *groups;
    int  ngroups;
    u64  privs;                             /* enabled privileges, bit = LUID */
    u32  integrity;                         /* SE_IL_* */
} se_token_view;

/* ---- SIDs ---- */
u32  se_sid_len(const void *sid);
int  se_sid_valid(const void *sid, u32 maxlen);
int  se_sid_eq(const void *a, const void *b);
/* "S-1-5-32-544" or (with aliases) an SDDL two-letter name: SY BA BU WD AU IU LS NS CO CG OW BG AN PS SU RC
 * + the mandatory labels LW ME MH SI. *end = after the SID. Returns 0 or -1. */
int  se_sid_parse(const char *s, se_sid *out, const char **end, int aliases);
int  se_sid_format(const void *sid, char *out, u32 max);
int  se_sid_build(se_sid *out, u64 authority, int n, ...);
const char *se_sid_alias(const void *sid);  /* "BA" ... or NULL */
extern const u8 se_sid_everyone[], se_sid_system[], se_sid_admins[], se_sid_users[], se_sid_auth_users[],
                se_sid_interactive[], se_sid_local_service[], se_sid_network_service[], se_sid_creator_owner[],
                se_sid_service[];

/* ---- ACLs ---- */
int  se_acl_init(void *acl, u32 size);
int  se_acl_add(void *acl, u8 type, u8 flags, u32 mask, const void *sid);   /* append; 0 / -1 too small */
int  se_acl_valid(const void *acl, u32 maxlen);
u32  se_acl_size(const void *acl);
u32  se_acl_used(const void *acl);
int  se_acl_count(const void *acl);
const u8 *se_acl_ace(const void *acl, int i);

/* ---- security descriptors ---- */
typedef struct { const u8 *owner, *group, *sacl, *dacl; u16 control; } se_sd_view;
int  se_sd_parse(const void *sd, u32 len, se_sd_view *v);       /* self-relative; 0 or -1 */
u32  se_sd_build(void *out, u32 max, u16 control, const void *owner, const void *group,
                 const void *sacl, const void *dacl);           /* size needed (written if it fits) */
u32  se_sd_len(const void *sd, u32 maxlen);                     /* length of a valid self-relative SD, 0 if bad */
/* Replace the parts named by info (SE_INFO_*) of old with those of new (both self-relative). */
u32  se_sd_merge(const void *old, u32 oldlen, const void *nsd, u32 nlen, u32 info, void *out, u32 max);
u32  se_sd_label(const void *sd, u32 len, u32 *policy);         /* integrity RID of the label ACE (SE_IL_MEDIUM if none) */

/* ---- SDDL ---- */
/* owner: the SID that "OW" means (may be NULL). Returns 0, or -1 for bad syntax.
 * *len = the size of the self-relative SD (written when it fits). */
int  se_sddl_to_sd(const char *sddl, const void *owner, void *out, u32 max, u32 *len);
int  se_sd_to_sddl(const void *sd, u32 len, u32 info, char *out, u32 max);   /* length or -1 */

/* ---- access ---- */
u32  se_map_generic(u32 mask, const se_mapping *m);
int  se_token_has(const se_token_view *t, const void *sid, int for_deny);
/* 0 = granted (*granted), 5 = ERROR_ACCESS_DENIED, 1314 = ERROR_PRIVILEGE_NOT_HELD.
 * A NULL sd grants everything. */
u32  se_access_check(const void *sd, u32 sdlen, const se_token_view *t, u32 desired, const se_mapping *m, u32 *granted);
/* What a child of parent gets (Windows creation-time inheritance): the
 * inheritable ACEs of parent's DACL become the child's inherited ACEs, after
 * the child's own explicit ACEs (explicit may be NULL; a protected explicit
 * DACL inherits nothing). owner/group: from explicit, else parent's. */
u32  se_inherit(const void *parent, u32 plen, const void *explicit_sd, u32 elen, int is_container, void *out, u32 max);

/* ---- hashing (account passwords) ---- */
typedef struct { u32 h[8]; u64 len; u8 buf[64]; u32 n; } se_sha256;
void se_sha256_init(se_sha256 *s);
void se_sha256_update(se_sha256 *s, const void *d, u32 n);
void se_sha256_final(se_sha256 *s, u8 out[32]);
void se_hmac_sha256(const u8 *key, u32 klen, const u8 *msg, u32 mlen, u8 out[32]);
void se_pbkdf2_sha256(const u8 *pw, u32 pwlen, const u8 *salt, u32 slen, u32 iter, u8 *out, u32 outlen);
#endif
