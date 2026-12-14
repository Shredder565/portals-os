/*
 * crtfile.h - the C runtime's files (crtfile.c): fopen/fread/fwrite/fseek
 * streams, _open/_read/_write/_lseek descriptors, _stat, _findfirst,
 * remove, rename... on the Win32 file API (files.c). msvcrt.c keeps
 * stdin/stdout/stderr (its _iob) and hands every other FILE * and every
 * descriptor >= 3 to the functions here; crtfile_exports lists the names
 * msvcrt.c does not have at all.
 */
#ifndef PORTALS_USER_CRTFILE_H
#define PORTALS_USER_CRTFILE_H
#include "user.h"

void   crtf_init(void);                         /* from crt_init: flush the streams at exit */
int    crtf_is(void *f);                        /* one of our streams? */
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
