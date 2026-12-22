/*
 * host.h - the kernel services (kapi.h) and operating-system layer (aml_os_*)
 * the ACPI code needs, for the host tests (gcc, Linux). Only kapi.h is
 * included: the C library is declared by hand (kapi.h's size_t would clash
 * with glibc's headers), like tests/gpu/intel/fake_hw.h.
 */
#ifndef ACPI_HOST_H
#define ACPI_HOST_H
#include "kapi.h"
#include "aml.h"

int   printf(const char *fmt, ...);
int   vprintf(const char *fmt, __builtin_va_list ap);
int   vsnprintf(char *buf, unsigned long n, const char *fmt, __builtin_va_list ap);
int   snprintf(char *buf, unsigned long n, const char *fmt, ...);
void *calloc(unsigned long n, unsigned long size);
void *malloc(unsigned long n);
void  free(void *p);
void  exit(int code);
char *strstr(const char *h, const char *n);
typedef struct _IO_FILE FILE;
FILE *fopen(const char *path, const char *mode);
unsigned long fread(void *p, unsigned long sz, unsigned long n, FILE *f);
int   fclose(FILE *f);
int   fflush(FILE *f);

/* fake hardware */
extern u64  (*host_io_read)(u32 port, int width);            /* NULL: all ones */
extern void (*host_io_write)(u32 port, int width, u64 v);
extern u8   host_pci[4][32][8][256];                         /* bus, dev, fn */
void  host_mem_put(u64 phys, const void *data, u32 len);
void  host_mem_get(u64 phys, void *data, u32 len);
extern u64 host_ms;                                          /* virtual clock */
extern int host_quiet, host_log_lines;
extern char host_last_log[256];
void  host_add_table(const void *tbl);                       /* for LoadTable / DataRegion */
u8   *host_load_file(const char *path, u32 *len);
extern int host_global_locks;
#endif
