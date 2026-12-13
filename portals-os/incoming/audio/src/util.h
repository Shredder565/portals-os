/* Small helpers shared by every part of portals-audiod: logging, memory,
 * clocks and a growable byte buffer. */
#ifndef PA_UTIL_H
#define PA_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern int log_level; /* 0 errors, 1 info, 2 debug */
void log_msg(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define LOG_E(...) log_msg(0, __VA_ARGS__)
#define LOG_I(...) log_msg(1, __VA_ARGS__)
#define LOG_D(...) do { if (log_level >= 2) log_msg(2, __VA_ARGS__); } while (0)

void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t m);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);

uint64_t now_us(void);          /* CLOCK_MONOTONIC */
uint64_t wall_us(void);         /* CLOCK_REALTIME, for timevals */

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* A FIFO of bytes: data lives in buf[start, start+len). */
typedef struct {
	uint8_t *buf;
	size_t start, len, cap;
} bytebuf;

void bb_append(bytebuf *b, const void *data, size_t n);
uint8_t *bb_reserve(bytebuf *b, size_t n);   /* room for n more; caller fills, then bb_commit */
void bb_commit(bytebuf *b, size_t n);
void bb_consume(bytebuf *b, size_t n);
static inline uint8_t *bb_data(const bytebuf *b) { return b->buf + b->start; }
void bb_clear(bytebuf *b);
void bb_free(bytebuf *b);

#endif
