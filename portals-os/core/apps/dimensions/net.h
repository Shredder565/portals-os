/* net.h - Dimensions' requests: worker threads over winhttp, cookies, a cache in memory, the list of trackers */
#ifndef DIMENSIONS_NET_H
#define DIMENSIONS_NET_H
#include <windows.h>
#include "../../web/web.h"

enum { NE_NONE, NE_FAILED, NE_NAME, NE_CONNECT, NE_TIMEOUT, NE_CERT, NE_INSECURE, NE_TOOBIG, NE_LOOP, NE_FILE, NE_SCHEME, NE_STOPPED };
typedef struct Job {
    struct Job *next;
    LONG serial;                              /* of the page that asked (0: a download) */
    int id, kind, cred, fresh, allow_http, upgraded;    /* fresh: not from the cache; allow_http: the person agreed to an unencrypted connection; upgraded: https was our idea */
    char *url, *method, *headers, *ctype, *referrer, *page_url;
    void *body; int body_len;
    WCHAR *save;                              /* write it to this file instead */
    /* the answer */
    int status, err, secure_flags, winerr, download, http2, cached;
    char *final_url, *type, *rhead, *data;
    int len;
} Job;
void  net_start(HWND notify, UINT msg);       /* finished jobs arrive as msg with lParam = Job */
Job  *net_job(int kind, const char *url);
void  net_send(Job *j);                       /* from now on it belongs to the workers */
void  net_free(Job *j);
void  net_cancel(LONG serial);                /* what is still waiting is dropped, what runs is stopped soon */
char *net_cookies(const char *url, const char *page_url, int for_script);       /* "a=1; b=2" or NULL (free) */
void  net_set_cookie(const char *url, const char *page_url, const char *line, int from_script);
int   net_is_tracker(const char *url, const char *page_url);
int   net_same_site(const char *a, const char *b);
int   net_is_local(const char *url);          /* this computer or an address in numbers: no question about encryption */
#endif
