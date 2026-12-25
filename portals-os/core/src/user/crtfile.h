/*
 * crtfile.h - the C runtime's files (crtfile.c): fopen/fread/fwrite/fseek
 * streams, _open/_read/_write/_lseek descriptors, _stat, _findfirst,
 * remove, rename... on the Win32 file API (files.c). msvcrt.c has the _iob
 * array that programs take the addresses of stdin/stdout/stderr from; what
 * is behind them is here too. crtfile_exports lists the names msvcrt.c does
 * not have at all.
 */
#ifndef PORTALS_USER_CRTFILE_H
#define PORTALS_USER_CRTFILE_H
#include "user.h"

void   crtf_init(void *iob);                    /* from crt_init: descriptors, stdin/stdout/stderr */
void   crtf_flush_console(void);
u32    crtf_pack(u8 *out, u32 max);             /* the descriptors a child inherits (lpReserved2) */
int    WINAPI crtf__close(int fd);
void  *crtf_fopen(const char *name, const char *mode);
int    crtf_fclose(void *f);
size_t crtf_fwrite(const void *p, size_t sz, size_t n, void *f);
int    crtf_fgetc(void *f);
int    crtf_fflush(void *f);
void   crtf_flushall(void);
int    crtf_feof(void *f);
int    crtf_ferror(void *f);
int    crtf_setvbuf(void *f, char *buf, int mode, size_t size);
int    crtf_vfprintf(void *f, const char *fmt, va_list ap, int exp3);
int    crtf_write(int fd, const void *buf, unsigned n);
int    crtf_read(int fd, void *buf, unsigned n);
void  *crtf_get_osfhandle(int fd);

/* the functions msvcrt.c does not have at all (find_export looks here after msvcrt_exports) */
extern const export_t crtfile_exports[];
#endif
