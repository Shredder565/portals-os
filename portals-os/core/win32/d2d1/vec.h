/* vec.h - a growing array of plain data, and a sort: for d2d1.dll and dwrite.dll, whose C++ has no library behind it. */
#pragma once
#include <stdlib.h>
#include <string.h>

/* a growing array of plain data; when memory runs out it stops growing and says so */
template <class T> struct vec {
    T *p = NULL; int n = 0, cap = 0; bool oom = false;
    vec() {}
    vec(const vec &) = delete;
    vec &operator=(const vec &) = delete;
    ~vec() { free(p); }
    bool room(int more)
    {
        if (more <= cap - n) return true;
        const int c = n + more > 2 * cap ? n + more + 8 : 2 * cap;
        T *q = c > n && (size_t)c < 0x7FFFFFFFu / sizeof(T) ? (T *)realloc((void *)p, sizeof(T) * (size_t)c) : NULL;
        if (!q) { oom = true; return false; }
        p = q; cap = c;
        return true;
    }
    bool add(const T &v) { const T t = v; if (!room(1)) return false; p[n++] = t; return true; }
    bool all(const vec &o) { if (!o.n) return true; if (!room(o.n)) return false; memcpy((void *)(p + n), (const void *)o.p, sizeof(T) * (size_t)o.n); n += o.n; return true; }
    T &operator[](int i) { return p[i]; }
    const T &operator[](int i) const { return p[i]; }
};
template <class T, class F> static void sort_it(T *p, int n, F less)      /* heap sort: no recursion, no bad case */
{
    for (int st = n / 2 - 1, e = n; e > 1; ) {
        if (st >= 0) { } else { e--; const T t = p[0]; p[0] = p[e]; p[e] = t; }
        int i = st >= 0 ? st-- : 0;
        for (;;) { int c = 2 * i + 1; if (c >= e) break; if (c + 1 < e && less(p[c], p[c + 1])) c++; if (!less(p[i], p[c])) break; const T t = p[i]; p[i] = p[c]; p[c] = t; i = c; }
    }
}
