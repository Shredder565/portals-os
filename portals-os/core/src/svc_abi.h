/*
 * svc_abi.h - the messages between advapi32's service functions
 * (src/user/svcapi.c, inside portals.dll) and the service control manager
 * (win32/services/apps/services.c, an ordinary program running as SYSTEM)
 * over the message port SCM_PORT (src/lpc.c).
 *
 * Request: scm_hdr, then 16-bit strings one after another, each ending with
 * 0; a string that is "not given" (NULL) is the single character 0xFFFF.
 * Lists of names (dependencies, start arguments) are one string with the
 * names separated by character 1. Reply: scm_rep, then what the call returns.
 */
#ifndef PORTALS_SVC_ABI_H
#define PORTALS_SVC_ABI_H
#define SCM_PORT "\\PORTALS\\scm"
typedef struct { unsigned op, h, a, b, c, d; } scm_hdr;
typedef struct { unsigned err, h, a, b; } scm_rep;
enum {
    SCM_OPEN_SCM = 1,       /* a = access -> h */
    SCM_OPEN_SERVICE,       /* h = scm, a = access, name -> h */
    SCM_CREATE,             /* h = scm, a = access, b = type, c = start, d = error control; name, display, path, account, deps -> h */
    SCM_CLOSE,              /* h */
    SCM_START,              /* h; arguments */
    SCM_CONTROL,            /* h, a = control -> SERVICE_STATUS */
    SCM_QUERY_STATUS,       /* h -> SERVICE_STATUS_PROCESS */
    SCM_DELETE,             /* h */
    SCM_CHANGE_CONFIG,      /* h, b = type, c = start, d = error control; path, account, deps, display */
    SCM_QUERY_CONFIG,       /* h -> a = type, b = start, h = error control; path, account, deps, display */
    SCM_ENUM,               /* h = scm, a = type mask, b = state mask -> a = count; per service: name, display, SERVICE_STATUS_PROCESS */
    SCM_SET_FAILURE,        /* h, a = reset period (s), b = count; then count pairs of u32 (type, delay ms) */
    SCM_GET_FAILURE,        /* h -> a = reset period, b = count; pairs */
    SVC_CONNECT = 20,       /* a service process: -> the service's name, its arguments */
    SVC_WAIT_CONTROL,       /* name -> a = control code (answered when there is one; 0xFFFFFFFF = the dispatcher may return) */
    SVC_SET_STATUS,         /* name, then SERVICE_STATUS */
    SVC_CONTROL_DONE,       /* name: the handler returned */
};
#define SCM_NULL_STR 0xFFFF
#endif
