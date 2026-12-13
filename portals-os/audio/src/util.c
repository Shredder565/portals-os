#include "util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int log_level = 1;

void log_msg(int level, const char *fmt, ...)
{
	if (level > log_level)
		return;
	va_list ap;
	va_start(ap, fmt);
	/* journald adds time and name; keep lines plain. <3>/<6>/<7> = priority */
	fprintf(stderr, "<%d>", level == 0 ? 3 : level == 1 ? 6 : 7);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

static void oom(void)
{
	fputs("<2>portals-audiod: out of memory\n", stderr);
	abort();
}

void *xmalloc(size_t n)
{
	void *p = malloc(n ? n : 1);
	if (!p)
		oom();
	return p;
}

void *xcalloc(size_t n, size_t m)
{
	void *p = calloc(n ? n : 1, m ? m : 1);
	if (!p)
		oom();
	return p;
}

void *xrealloc(void *p, size_t n)
{
	p = realloc(p, n ? n : 1);
	if (!p)
		oom();
	return p;
}

char *xstrdup(const char *s)
{
	char *d = strdup(s ? s : "");
	if (!d)
		oom();
	return d;
}

static uint64_t clock_us(clockid_t id)
{
	struct timespec ts;
	clock_gettime(id, &ts);
	return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

uint64_t now_us(void) { return clock_us(CLOCK_MONOTONIC); }
uint64_t wall_us(void) { return clock_us(CLOCK_REALTIME); }

uint8_t *bb_reserve(bytebuf *b, size_t n)
{
	if (b->start + b->len + n > b->cap) {
		if (b->start) {   /* slide the data to the front first */
			memmove(b->buf, b->buf + b->start, b->len);
			b->start = 0;
		}
		if (b->len + n > b->cap) {
			size_t cap = b->cap ? b->cap : 4096;
			while (cap < b->len + n)
				cap *= 2;
			b->buf = xrealloc(b->buf, cap);
			b->cap = cap;
		}
	}
	return b->buf + b->start + b->len;
}

void bb_commit(bytebuf *b, size_t n) { b->len += n; }

void bb_append(bytebuf *b, const void *data, size_t n)
{
	if (!n)
		return;
	memcpy(bb_reserve(b, n), data, n);
	b->len += n;
}

void bb_consume(bytebuf *b, size_t n)
{
	if (n >= b->len) {
		b->start = b->len = 0;
		return;
	}
	b->start += n;
	b->len -= n;
}

void bb_clear(bytebuf *b) { b->start = b->len = 0; }

void bb_free(bytebuf *b)
{
	free(b->buf);
	*b = (bytebuf){0};
}
