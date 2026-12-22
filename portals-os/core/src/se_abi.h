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
#define SE_SYS_INFO          0x1B11  /* (op) 0: 1 if the caller's token is elevated; 1: integrity RID; 2: 1 if a member of Administrators (enabled) */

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
#define LPC_SYS_CREATE   0x1B40  /* (name utf8, u64 *port) -> 0 / 183 */
#define LPC_SYS_CONNECT  0x1B41  /* (name utf8, u64 *conn) -> 0 / 2 */
#define LPC_SYS_CALL     0x1B42  /* (conn, req, reqlen, reply, replymax, u32 *replylen): waits; 0 / 109 (port gone) / 122 */
#define LPC_SYS_SEND     0x1B43  /* (conn, req, reqlen, event h or 0, u64 *request id): returns at once; the event is set by the reply */
#define LPC_SYS_RESULT   0x1B44  /* (conn, request id, reply, replymax, u32 *replylen) -> 0 / 997 pending / 109 */
#define LPC_SYS_RECEIVE  0x1B45  /* (port, lpc_msg *hdr, buf, max, timeout ms) -> 0 / 258 timeout; the port handle is waitable */
#define LPC_SYS_REPLY    0x1B46  /* (port, request id, data, len) */
#define LPC_SYS_IMPERSONATE 0x1B47 /* (port, connection id): this thread acts with the client's token until RevertToSelf */
#define LPC_MAX_MSG 0x10000
#define LPC_REQUEST 1
#define LPC_CLOSED  2                /* a client connection went away (conn = its id) */
typedef struct { u32 type, len; u64 id, conn; u32 pid, tid; } lpc_msg;
#endif
