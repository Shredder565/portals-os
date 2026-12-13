/* Tagstruct reading/writing and property lists (see pulse.h). */
#include "pulse.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------ proplist --- */

static prop *pl_find(const proplist *p, const char *key)
{
	for (unsigned i = 0; i < p->n; i++)
		if (strcmp(p->items[i].key, key) == 0)
			return &p->items[i];
	return NULL;
}

void pl_set(proplist *p, const char *key, const void *value, uint32_t len)
{
	prop *it = pl_find(p, key);
	if (!it) {
		p->items = xrealloc(p->items, (p->n + 1) * sizeof(prop));
		it = &p->items[p->n++];
		it->key = xstrdup(key);
	} else {
		free(it->value);
	}
	it->value = xmalloc(len);
	memcpy(it->value, value, len);
	it->len = len;
}

void pl_sets(proplist *p, const char *key, const char *value)
{
	if (value)
		pl_set(p, key, value, (uint32_t)strlen(value) + 1);
}

const char *pl_gets(const proplist *p, const char *key)
{
	prop *it = pl_find(p, key);
	if (!it || !it->len || it->value[it->len - 1] != 0)
		return NULL;
	return (const char *)it->value;
}

void pl_unset(proplist *p, const char *key)
{
	prop *it = pl_find(p, key);
	if (!it)
		return;
	free(it->key);
	free(it->value);
	*it = p->items[--p->n];
}

void pl_update(proplist *p, unsigned mode, const proplist *other)
{
	if (mode == PROPLIST_SET) {
		pl_free(p);
		pl_copy(p, other);
		return;
	}
	for (unsigned i = 0; i < other->n; i++) {
		if (mode == PROPLIST_MERGE && pl_find(p, other->items[i].key))
			continue;
		pl_set(p, other->items[i].key, other->items[i].value, other->items[i].len);
	}
}

void pl_copy(proplist *dst, const proplist *src)
{
	*dst = (proplist){0};
	for (unsigned i = 0; i < src->n; i++)
		pl_set(dst, src->items[i].key, src->items[i].value, src->items[i].len);
}

void pl_free(proplist *p)
{
	for (unsigned i = 0; i < p->n; i++) {
		free(p->items[i].key);
		free(p->items[i].value);
	}
	free(p->items);
	*p = (proplist){0};
}

/* -------------------------------------------------------------- writer --- */

void tw_init(tsw *t) { *t = (tsw){0}; }
void tw_free(tsw *t) { free(t->data); *t = (tsw){0}; }

static uint8_t *grow(tsw *t, size_t n)
{
	if (t->len + n > t->cap) {
		size_t cap = t->cap ? t->cap * 2 : 256;
		while (cap < t->len + n)
			cap *= 2;
		t->data = xrealloc(t->data, cap);
		t->cap = cap;
	}
	uint8_t *p = t->data + t->len;
	t->len += n;
	return p;
}

static void be32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}

static void raw_u32(tsw *t, uint32_t v) { be32(grow(t, 4), v); }
static void raw_u64(tsw *t, uint64_t v) { raw_u32(t, v >> 32); raw_u32(t, (uint32_t)v); }

void tw_u8(tsw *t, uint8_t v) { uint8_t *p = grow(t, 2); p[0] = 'B'; p[1] = v; }
void tw_u32(tsw *t, uint32_t v) { *grow(t, 1) = 'L'; raw_u32(t, v); }
void tw_u64(tsw *t, uint64_t v) { *grow(t, 1) = 'R'; raw_u64(t, v); }
void tw_s64(tsw *t, int64_t v) { *grow(t, 1) = 'r'; raw_u64(t, (uint64_t)v); }
void tw_bool(tsw *t, bool v) { *grow(t, 1) = v ? '1' : '0'; }
void tw_usec(tsw *t, uint64_t v) { *grow(t, 1) = 'U'; raw_u64(t, v); }
void tw_vol(tsw *t, uint32_t v) { *grow(t, 1) = 'V'; raw_u32(t, v); }

void tw_str(tsw *t, const char *s)
{
	if (!s) {
		*grow(t, 1) = 'N';
		return;
	}
	size_t n = strlen(s) + 1;
	uint8_t *p = grow(t, 1 + n);
	p[0] = 't';
	memcpy(p + 1, s, n);
}

void tw_tv(tsw *t, uint64_t us)
{
	*grow(t, 1) = 'T';
	raw_u32(t, (uint32_t)(us / 1000000u));
	raw_u32(t, (uint32_t)(us % 1000000u));
}

void tw_ss(tsw *t, const sample_spec *ss)
{
	uint8_t *p = grow(t, 3);
	p[0] = 'a'; p[1] = ss->format; p[2] = ss->channels;
	raw_u32(t, ss->rate);
}

void tw_map(tsw *t, const channel_map *m)
{
	uint8_t *p = grow(t, 2 + m->channels);
	p[0] = 'm'; p[1] = m->channels;
	memcpy(p + 2, m->pos, m->channels);
}

void tw_cvol(tsw *t, const cvolume *v)
{
	uint8_t *p = grow(t, 2);
	p[0] = 'v'; p[1] = v->channels;
	for (unsigned i = 0; i < v->channels; i++)
		raw_u32(t, v->values[i]);
}

void tw_arb(tsw *t, const void *data, uint32_t len)
{
	*grow(t, 1) = 'x';
	raw_u32(t, len);
	if (len)
		memcpy(grow(t, len), data, len);
}

void tw_props(tsw *t, const proplist *p)
{
	*grow(t, 1) = 'P';
	for (unsigned i = 0; p && i < p->n; i++) {
		tw_str(t, p->items[i].key);
		tw_u32(t, p->items[i].len);
		tw_arb(t, p->items[i].value, p->items[i].len);
	}
	tw_str(t, NULL);
}

void tw_format(tsw *t, uint8_t encoding, const proplist *p)
{
	*grow(t, 1) = 'f';
	tw_u8(t, encoding);
	tw_props(t, p);
}

void tw_cmd(tsw *t, uint32_t cmd, uint32_t tag)
{
	tw_u32(t, cmd);
	tw_u32(t, tag);
}

/* -------------------------------------------------------------- reader --- */

void tr_init(tsr *t, const void *data, size_t len) { *t = (tsr){data, len, 0, false}; }

static const uint8_t *take(tsr *t, size_t n)
{
	if (t->err || t->pos + n > t->len) {
		t->err = true;
		return NULL;
	}
	const uint8_t *p = t->d + t->pos;
	t->pos += n;
	return p;
}

static bool tag(tsr *t, uint8_t want)
{
	const uint8_t *p = take(t, 1);
	if (!p)
		return false;
	if (*p != want) {
		t->err = true;
		return false;
	}
	return true;
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t raw_r32(tsr *t)
{
	const uint8_t *p = take(t, 4);
	return p ? rd32(p) : 0;
}

static uint64_t raw_r64(tsr *t)
{
	uint64_t hi = raw_r32(t);
	return hi << 32 | raw_r32(t);
}

uint8_t tr_u8(tsr *t)
{
	if (!tag(t, 'B'))
		return 0;
	const uint8_t *p = take(t, 1);
	return p ? *p : 0;
}

uint32_t tr_u32(tsr *t) { return tag(t, 'L') ? raw_r32(t) : 0; }
uint64_t tr_u64(tsr *t) { return tag(t, 'R') ? raw_r64(t) : 0; }
int64_t tr_s64(tsr *t) { return tag(t, 'r') ? (int64_t)raw_r64(t) : 0; }
uint64_t tr_usec(tsr *t) { return tag(t, 'U') ? raw_r64(t) : 0; }
uint32_t tr_vol(tsr *t) { return tag(t, 'V') ? raw_r32(t) : 0; }

bool tr_bool(tsr *t)
{
	const uint8_t *p = take(t, 1);
	if (!p)
		return false;
	if (*p == '1')
		return true;
	if (*p != '0')
		t->err = true;
	return false;
}

const char *tr_str(tsr *t)
{
	const uint8_t *p = take(t, 1);
	if (!p)
		return NULL;
	if (*p == 'N')
		return NULL;
	if (*p != 't') {
		t->err = true;
		return NULL;
	}
	const uint8_t *s = t->d + t->pos;
	const uint8_t *end = memchr(s, 0, t->len - t->pos);
	if (!end) {
		t->err = true;
		return NULL;
	}
	t->pos += (size_t)(end - s) + 1;
	return (const char *)s;
}

uint64_t tr_tv(tsr *t)
{
	if (!tag(t, 'T'))
		return 0;
	uint64_t sec = raw_r32(t);
	return sec * 1000000u + raw_r32(t);
}

void tr_ss(tsr *t, sample_spec *ss)
{
	*ss = (sample_spec){0};
	if (!tag(t, 'a'))
		return;
	const uint8_t *p = take(t, 2);
	if (!p)
		return;
	ss->format = p[0];
	ss->channels = p[1];
	ss->rate = raw_r32(t);
}

void tr_map(tsr *t, channel_map *m)
{
	*m = (channel_map){0};
	if (!tag(t, 'm'))
		return;
	const uint8_t *p = take(t, 1);
	if (!p)
		return;
	if (*p > CHANNELS_MAX) {
		t->err = true;
		return;
	}
	m->channels = *p;
	const uint8_t *q = take(t, m->channels);
	if (q)
		memcpy(m->pos, q, m->channels);
}

void tr_cvol(tsr *t, cvolume *v)
{
	*v = (cvolume){0};
	if (!tag(t, 'v'))
		return;
	const uint8_t *p = take(t, 1);
	if (!p)
		return;
	if (*p > CHANNELS_MAX) {
		t->err = true;
		return;
	}
	v->channels = *p;
	for (unsigned i = 0; i < v->channels; i++)
		v->values[i] = raw_r32(t);
}

const uint8_t *tr_arb(tsr *t, uint32_t *len)
{
	*len = 0;
	if (!tag(t, 'x'))
		return NULL;
	uint32_t n = raw_r32(t);
	const uint8_t *p = take(t, n);
	if (p)
		*len = n;
	return p;
}

void tr_props(tsr *t, proplist *p)
{
	if (!tag(t, 'P'))
		return;
	for (;;) {
		const char *key = tr_str(t);
		if (!key || t->err)
			return;
		uint32_t n = tr_u32(t), got;
		const uint8_t *v = tr_arb(t, &got);
		if (t->err || got != n || !*key) {
			t->err = true;
			return;
		}
		pl_set(p, key, v, n);
	}
}

void tr_format(tsr *t, uint8_t *encoding, proplist *p)
{
	*encoding = 0;
	if (!tag(t, 'f'))
		return;
	*encoding = tr_u8(t);
	tr_props(t, p);
}

void frame_header(uint8_t out[FRAME_HEADER], uint32_t len, uint32_t channel,
		  int64_t offset, uint32_t flags)
{
	be32(out, len);
	be32(out + 4, channel);
	be32(out + 8, (uint32_t)((uint64_t)offset >> 32));
	be32(out + 12, (uint32_t)offset);
	be32(out + 16, flags);
}
