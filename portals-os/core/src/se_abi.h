/*
 * se_abi.h - system calls of the security reference monitor (src/se.c), the
 * message ports (src/lpc.c) and the event log, shared with portals.dll
 * (src/user/security.c, svcapi.c, win32/ole32/user/remote.c).
 * Numbers 0x1B00..0x1BFF (kapi.h extension range). Unless noted a call
 * returns 0 or a Windows error code (5 = ERROR_ACCESS_DENIED ...).
 */
#ifndef PORTALS_SE_ABI_H
#define PORTALS_SE_ABI_H

#define SE_SYS_OPEN_TOKEN    0x1B00  /* (process or thread h, is_thread, access, u64 *token) */
#define SE_SYS_TOKEN_QUERY   0x1B01  /* (token h, TOKEN_INFORMATION_CLASS, buf, len, u32 *needed) */
#define SE_SYS_TOKEN_ADJUST  0x1B02  /* (token h, disable_all, TOKEN_PRIVILEGES *new, prev, prevlen, u32 *retlen) -> 0 / 1300 */
#define SE_SYS_TOKEN_DUP     0x1B03  /* (token h, type 1 primary 2 impersonation, level, u64 *out) */
#define SE_SYS_THREAD_TOKEN  0x1B04  /* (thread h or 0 = this thread, token h or 0 = revert) */
#define SE_SYS_LOGON         0x1B05  /* (user utf8, password utf8, logon type, u64 *token) */
#define SE_SYS_CREATE_AS     0x1B06  /* (token h, cmdline utf8, env utf16 or 0, flags, u64 out[4]) */
#define SE_SYS_ELEVATE       0x1B07  /* (cmdline utf8, env, flags, u64 out[4]): consent prompt, then an elevated process; 1223 = refused */
#define SE_SYS_GET_SECURITY  0x1B08  /* (kind SEK_*, handle or path utf8, info, buf, len, u32 *needed) */
#define SE_SYS_SET_SECURITY  0x1B09  /* (kind, handle or path, info, self-relative sd, len) */
#define SE_SYS_OPEN_PROCESS  0x1B0A  /* (pid or tid, access, is_thread, u64 *h) */
#define SE_SYS_NAMED         0x1B0B  /* (op | type << 8, name utf16, a, b, sd or access, u64 *h): named events, mutexes, semaphores */
#define SE_SYS_USER          0x1B0C  /* (op SEU_*, a, b, c, d) the account database */
#define SE_SYS_EVENTLOG      0x1B10  /* (source utf8, type, id, text utf8) */
#define SE_SYS_INFO          0x1B11  /* (op) 0: 1 if the caller's token is elevated; 1: integrity RID; 2: 1 if a member of Administrators (enabled);
                                        3: (3, sddl utf8, desired) the caller's token against a descriptor -> 0 / 5 */

#define SE_SYS_PRIV          0x1B12  /* (op SEP_*, a, b): operations gated by a privilege; 0 / 1314 ERROR_PRIVILEGE_NOT_HELD */
#define SE_SYS_CREATE_SD     0x1B13  /* (self-relative sd or 0, len): the descriptor of the object this thread creates with its NEXT
                                        create call (CreateFile, CreateDirectory, CreateFileMapping, RegCreateKeyEx, a message port);
                                        0 clears it. lpSecurityAttributes of those functions (portals.dll sets and clears it) */
#define SE_SYS_SESSION       0x1B14  /* (op SES_*, a, b, c): the interactive session */

#define SEP_CHECK         0          /* (LUID): is the privilege enabled in the caller's token? */
#define SEP_SHUTDOWN      1          /* (0 power off / 1 restart): SeShutdownPrivilege, enabled */
#define SEP_SET_TIME      2          /* (FILETIME): SeSystemtimePrivilege (held; enabled for the call like SetSystemTime does) */
#define SEP_LOAD_DRIVER   3          /* (): SeLoadDriverPrivilege, then 120 - drivers are built into the kernel */
#define SEP_HELD          4          /* (LUID): is the privilege in the token at all (enabled or not)? */

#define SES_INFO          0          /* (se_session_info *) -> 0, or 1312 when nobody is signed in */
#define SES_LOCK          1          /* LockWorkStation: for a process of the interactive session */
#define SES_LOGOFF        2          /* ExitWindowsEx(EWX_LOGOFF): signs the caller's interactive session out */
#define SES_LOAD_PROFILE  3          /* (token h, char dir[260]): LoadUserProfile - hive + folders; SYSTEM / administrators / the user */
typedef struct { char name[64]; char sid[96]; char profile[128]; u32 logon_id, locked, pad[2]; } se_session_info;

#define SEK_FILE   1                 /* a path */
#define SEK_HANDLE 2                 /* process, thread, token, event/mutex/semaphore or registry key handle */

#define SEN_CREATE 0                 /* SE_SYS_NAMED op: a = manual/owned/initial, b = initial state/max, 5th = sd (or 0), -> 0 or 183 */
#define SEN_OPEN   1                 /* 5th = desired access */
#define SEN_EVENT  1
#define SEN_MUTEX  2
#define SEN_SEM    3

#define SEU_ENUM   0                 /* (index, se_user_info *) -> 0 / 259 */
#define SEU_ADD    1                 /* (name, password, flags SEUF_*) */
#define SEU_DEL    2                 /* (name) */
#define SEU_SETPW  3                 /* (name, password) */
#define SEU_BYNAME 4                 /* (name, se_user_info *) */
#define SEU_BYSID  5                 /* (sid, se_user_info *) */
#define SEUF_ADMIN    1
#define SEUF_DISABLED 2
typedef struct { char name[64]; u32 rid, flags; u8 sid[68]; } se_user_info;

/* ---- message ports (LPC): requests with replies between processes --------------------
 * A server creates a named port and receives; clients connect and call. A
 * request is answered with LPC_SYS_REPLY by any thread of the server, at any
 * time (so a server can hold a request back: long polls). */
#define LPC_SYS_CREATE   0x1B40  /* (name utf8, u64 *port, sddl utf8 or 0: who may connect) -> 0 / 183 / 5 (a protected name) */
#define LPC_SYS_CONNECT  0x1B41  /* (name utf8, u64 *conn, required server SID or 0) -> 0 / 2 / 5 */
#define LPC_SYS_CALL     0x1B42  /* (conn, req, reqlen, reply, replymax, u32 *replylen): waits; 0 / 109 (port gone) / 122 */
#define LPC_SYS_SEND     0x1B43  /* (conn, req, reqlen, event h or 0, u64 *request id): returns at once; the event is set by the reply */
#define LPC_SYS_RESULT   0x1B44  /* (conn, request id, reply, replymax, u32 *replylen) -> 0 / 997 pending / 109 */
#define LPC_SYS_RECEIVE  0x1B45  /* (port, lpc_msg *hdr, buf, max, timeout ms) -> 0 / 258 timeout; the port handle is waitable */
#define LPC_SYS_REPLY    0x1B46  /* (port, request id, data, len) */
#define LPC_SYS_IMPERSONATE 0x1B47 /* (port, connection id): this thread acts with the client's token until RevertToSelf */
#define LPC_SYS_PEER     0x1B48  /* (conn h, 0, lpc_peer *): the server of a connection; (port h, connection id, lpc_peer *): that client */
#define LPC_SYS_CHECK    0x1B49  /* (port h, connection id): that client's token against the port's descriptor now -> 0 / 5 */
/* Names. "\\PORTALS\\...", "\\RPC Control\\..." and "\\BaseNamedObjects\\..." are the well-known names: only SYSTEM and elevated
 * administrators create them. Every other name belongs to its creator: a port made by SYSTEM or an elevated
 * administrator is machine-wide ("global"), any other one is seen only by clients of the same user. A connect looks
 * for a global port first, then for the caller's own. LPC_PORT_CONNECT is the right the port's descriptor is asked for. */
#define LPC_PORT_CONNECT 1
#define LPCF_GLOBAL  1               /* lpc_peer.flags: a machine-wide port (SYSTEM / elevated administrator) */
#define LPCF_SYSTEM  2               /* the peer is LocalSystem */
#define LPCF_ADMIN   4               /* the peer is an enabled member of Administrators */
typedef struct { u32 pid, integrity, flags, pad; u8 sid[68]; char name[64]; } lpc_peer;
#define LPC_MAX_MSG 0x10000
#define LPC_REQUEST 1
#define LPC_CLOSED  2                /* a client connection went away (conn = its id) */
typedef struct { u32 type, len; u64 id, conn; u32 pid, tid; } lpc_msg;
#endif
