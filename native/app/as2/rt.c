/* Value runtime (see rt.h). */
#include "rt.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GC_MARK 1u
#define STR_ATOM 2u
#define STR_WEAK 4u   /* atom the GC may free when nothing marks it (auto instance names) */

/* Prototypes the host installs (String.prototype, Number.prototype, Array.prototype, Function.prototype). */
Obj *rt_string_proto, *rt_number_proto, *rt_array_proto, *rt_function_proto, *rt_object_proto, *rt_bool_proto;

static Obj *heap_objs;
static Str *heap_strs;
static size_t heap_bytes;
void (*rt_gc_mark_hook)(void);

size_t rt_heap_bytes(void) { return heap_bytes; }

void rt_error(const char *where, const char *msg) {
    printf("CF2_SCRIPT_ERROR %s: %s\n", where, msg);
}

/* Size-class allocator (no lock): newlib malloc takes a semaphore per call on the EE (~20 us) and its heap,
   shared with the 256 KB page buffers, fragmented until a page no longer fit with 12 MB free. Blocks up to
   POOL_MAX bytes come from per-class free lists carved out of 256 KB arenas; larger ones go to malloc.
   Header: [u32 size class (0 = large)][u32 pad], payload 8-byte aligned. */
#define POOL_GRAN 8
#define POOL_MAX 1024
#define POOL_NCLASS (POOL_MAX / POOL_GRAN)
#define POOL_HDR 8
#define POOL_ARENA (256 * 1024)
typedef struct PoolFree { struct PoolFree *next; } PoolFree;
static PoolFree *pool_lists[POOL_NCLASS + 1];
static char *pool_cur, *pool_end;
static size_t pool_arena_bytes;

/* Out-of-memory relief (mid-tick, where no GC may run): first the emergency reserve, then the host's caches
   (pages.c drops the packed page cache). Either way a GC is requested for the end of the tick
   (rt_gc_requested; the main loop refills the reserve after it). */
#define RESERVE_BYTES (512 * 1024)
static void *reserve_blk;
int rt_gc_requested;
__attribute__((weak)) size_t rt_low_memory_hook(void) { return 0; }
__attribute__((weak)) int rt_test_fail_alloc(void) { return 0; }   /* host OOM test (tests/host OOMAT/OOMN) */
static int low_memory_relief(void) {
    rt_gc_requested = 1;
    if (reserve_blk) {
        free(reserve_blk);
        reserve_blk = NULL;
        printf("CF2_LOWMEM reserve released\n");
        return 1;
    }
    size_t got = rt_low_memory_hook();
    if (got) printf("CF2_LOWMEM caches released %u\n", (unsigned)got);
    return got != 0;
}
void rt_reserve_refill(void) {
    if (!reserve_blk) reserve_blk = malloc(RESERVE_BYTES);
}

static void *pool_alloc(size_t n) {
    if (n <= POOL_MAX) {
        unsigned cls = (unsigned)((n + POOL_GRAN - 1) / POOL_GRAN);
        if (!cls) cls = 1;
        PoolFree *f = pool_lists[cls];
        char *p;
        if (f) {
            pool_lists[cls] = f->next;
            p = (char *)f;
        } else {
            size_t bs = POOL_HDR + (size_t)cls * POOL_GRAN;
            if (pool_cur + bs > pool_end) {
                /* EE heap fragments: fall back to smaller arenas, then free the emergency reserve / caches */
                size_t sz = POOL_ARENA;
                char *a;
                for (;;) {
                    a = rt_test_fail_alloc() ? NULL : malloc(sz);
                    if (a) break;
                    if (sz > 16 * 1024) { sz >>= 2; continue; }
                    if (!low_memory_relief()) return NULL;
                    sz = POOL_ARENA;
                }
                pool_cur = a;
                pool_end = pool_cur + sz;
                pool_arena_bytes += sz;
            }
            p = pool_cur;
            pool_cur += bs;
        }
        ((uint32_t *)p)[0] = cls;
        memset(p + POOL_HDR, 0, (size_t)cls * POOL_GRAN);
        return p + POOL_HDR;
    }
    char *p;
    while (!(p = rt_test_fail_alloc() ? NULL : calloc(1, n + POOL_HDR)))
        if (!low_memory_relief()) return NULL;
    ((uint32_t *)p)[0] = 0;
    return p + POOL_HDR;
}

void rt_pool_free(void *q) {
    if (!q) return;
    char *p = (char *)q - POOL_HDR;
    uint32_t cls = ((uint32_t *)p)[0];
    if (!cls) { free(p); return; }
    PoolFree *f = (PoolFree *)p;
    f->next = pool_lists[cls];
    pool_lists[cls] = f;
}

size_t rt_pool_arena_bytes(void) { return pool_arena_bytes; }

static void *xalloc(size_t n) {
    void *p = pool_alloc(n);
    if (!p) {
        printf("CF2_FATAL out of memory (%u bytes, heap %u)\n", (unsigned)n, (unsigned)heap_bytes);
        abort();
    }
    heap_bytes += n;
    return p;
}

/* ================= strings ================= */

#define ATOM_BUCKETS 8192
static Str *atom_table[ATOM_BUCKETS];

static uint32_t hash_bytes(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

uint32_t rt_atom_count, rt_atom_bytes;
Str *rt_atom_recent[16];
Str *rt_atom(const char *s, size_t n) {
    uint32_t h = hash_bytes(s, n);
    Str **b = &atom_table[h & (ATOM_BUCKETS - 1)];
    for (Str *a = *b; a; a = a->next)
        if (a->hash == h && a->len == n && memcmp(a->s, s, n) == 0) {
            a->gc &= ~STR_WEAK;   /* asked for as a plain atom: it may be cached by C code, keep it for good */
            return a;
        }
    Str *a = xalloc(sizeof(Str) + n + 1);
    a->gc = STR_ATOM;
    a->hash = h;
    a->len = (uint32_t)n;
    memcpy(a->s, s, n);
    a->next = *b;
    *b = a;
    rt_atom_recent[rt_atom_count & 15] = a;
    rt_atom_count++;
    rt_atom_bytes += (uint32_t)(sizeof(Str) + n + 1);
    return a;
}

Str *rt_atomz(const char *s) { return rt_atom(s, strlen(s)); }

/* An atom for a generated name ("instance123"): unique per clip, so a permanent atom per clip leaked ~5000 atoms
   (~190 KB) a match and lengthened every atom lookup; a weak one is freed by the GC once unreferenced. */
Str *rt_atom_weak(const char *s, size_t n) {
    uint32_t h = hash_bytes(s, n);
    for (Str *a = atom_table[h & (ATOM_BUCKETS - 1)]; a; a = a->next)
        if (a->hash == h && a->len == n && memcmp(a->s, s, n) == 0) return a;
    Str *a = rt_atom(s, n);
    a->gc |= STR_WEAK;
    return a;
}

Str *rt_str(const char *s, size_t n) {
    Str *a = xalloc(sizeof(Str) + n + 1);
    a->hash = hash_bytes(s, n);
    a->len = (uint32_t)n;
    memcpy(a->s, s, n);
    a->next = heap_strs;
    heap_strs = a;
    return a;
}

Str *rt_intern(Str *s) { return (s->gc & STR_ATOM) ? s : rt_atom(s->s, s->len); }

Str *rt_concat(Str *a, Str *b) {
    if (!a->len) return b;
    if (!b->len) return a;
    size_t n = (size_t)a->len + b->len;
    Str *r = xalloc(sizeof(Str) + n + 1);
    memcpy(r->s, a->s, a->len);
    memcpy(r->s + a->len, b->s, b->len);
    r->len = (uint32_t)n;
    r->hash = hash_bytes(r->s, n);
    r->next = heap_strs;
    heap_strs = r;
    return r;
}

int rt_str_eq(const Str *a, const Str *b) {
    return a == b || (a->len == b->len && a->hash == b->hash && memcmp(a->s, b->s, a->len) == 0);
}

/* Code-unit order; the game's strings are ASCII/Latin-1 bytes. */
int rt_str_cmp(const Str *a, const Str *b) {
    uint32_t n = a->len < b->len ? a->len : b->len;
    int c = memcmp(a->s, b->s, n);
    if (c) return c;
    return a->len < b->len ? -1 : a->len > b->len;
}

/* ================= numbers ================= */

V vnum(num d) {
    if (d >= -2147483648.0f && d < 2147483648.0f) {
        int32_t i = (int32_t)d;
        if ((num)i == d && !(i == 0 && signbit(d))) return vint(i);
    }
    V v;
    v.tag = V_NUM;
    v.d = d;
    return v;
}

/* Number::toString(10): shortest digits that read back to the same float, laid out by the spec's rules. */
Str *rt_numstr(num d) {
    char out[40];
    if (isnan(d)) return rt_atomz("NaN");
    if (d == 0) return rt_atomz("0");
    if (isinf(d)) return rt_atomz(d < 0 ? "-Infinity" : "Infinity");
    if (d >= -2147483648.0f && d < 2147483648.0f && (num)(int32_t)d == d) return rt_intstr((int32_t)d);
    char buf[40];
    int prec;
    for (prec = 1; prec <= 9; prec++) {
        snprintf(buf, sizeof(buf), "%.*e", prec - 1, (double)d);
        if (strtof(buf, NULL) == d) break;
    }
    /* buf: [-]d.ddde[+-]xx -> sign, digits, exponent */
    const char *p = buf;
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    char digits[24];
    int k = 0;
    for (; *p && *p != 'e'; p++)
        if (*p >= '0' && *p <= '9') digits[k++] = *p;
    while (k > 1 && digits[k - 1] == '0') k--;
    int e10 = atoi(p + 1);
    int n = e10 + 1;   /* value = 0.digits * 10^n */
    char *o = out;
    if (neg) *o++ = '-';
    if (k <= n && n <= 21) {
        memcpy(o, digits, (size_t)k); o += k;
        for (int i = 0; i < n - k; i++) *o++ = '0';
    } else if (0 < n && n <= 21) {
        memcpy(o, digits, (size_t)n); o += n;
        *o++ = '.';
        memcpy(o, digits + n, (size_t)(k - n)); o += k - n;
    } else if (-6 < n && n <= 0) {
        *o++ = '0'; *o++ = '.';
        for (int i = 0; i < -n; i++) *o++ = '0';
        memcpy(o, digits, (size_t)k); o += k;
    } else {
        *o++ = digits[0];
        if (k > 1) { *o++ = '.'; memcpy(o, digits + 1, (size_t)(k - 1)); o += k - 1; }
        o += sprintf(o, "e%c%d", n - 1 >= 0 ? '+' : '-', abs(n - 1));
    }
    return rt_str(out, (size_t)(o - out));
}

static int is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

/* StringToNumber: trimmed decimal / 0x hex / Infinity; "" -> 0; anything else NaN. */
num rt_strnum(const Str *s) {
    const char *a = s->s, *b = s->s + s->len;
    while (a < b && is_ws(*a)) a++;
    while (b > a && is_ws(b[-1])) b--;
    if (a == b) return 0;
    size_t n = (size_t)(b - a);
    char tmp[64];
    if (n >= sizeof(tmp)) return NAN;
    memcpy(tmp, a, n);
    tmp[n] = 0;
    if (n > 2 && tmp[0] == '0' && strchr("xXoObB", tmp[1])) {
        int base = tmp[1] == 'x' || tmp[1] == 'X' ? 16 : tmp[1] == 'o' || tmp[1] == 'O' ? 8 : 2;
        num v = 0;
        for (size_t i = 2; i < n; i++) {
            int c = tmp[i], d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0 || d >= base) return NAN;
            v = v * base + d;
        }
        return v;
    }
    const char *t = tmp;
    int sign = 1;
    if (*t == '+' || *t == '-') { if (*t == '-') sign = -1; t++; }
    if (strcmp(t, "Infinity") == 0) return sign * (num)INFINITY;
    /* decimal literal only: digits, one '.', optional exponent */
    const char *q = t;
    int digits = 0;
    while (*q >= '0' && *q <= '9') { q++; digits++; }
    if (*q == '.') { q++; while (*q >= '0' && *q <= '9') { q++; digits++; } }
    if (!digits) return NAN;
    if (*q == 'e' || *q == 'E') {
        q++;
        if (*q == '+' || *q == '-') q++;
        if (!(*q >= '0' && *q <= '9')) return NAN;
        while (*q >= '0' && *q <= '9') q++;
    }
    if (*q) return NAN;
    return strtof(tmp, NULL);
}

static V to_primitive(V v, int hint_string);

num rt_tonum(V v) {
    switch (v.tag) {
    case V_INT: return v.i;
    case V_NUM: return v.d;
    case V_BOOL: return v.i;
    case V_NULL: return 0;
    case V_UNDEF: return NAN;
    case V_STR: return rt_strnum(v.s);
    default: {
        V p = to_primitive(v, 0);
        return p.tag == V_OBJ ? NAN : rt_tonum(p);
    }
    }
}

int32_t rt_toint32(V v) {
    if (v.tag == V_INT) return v.i;
    num f = rt_tonum(v);
    if (!isfinite(f) || f == 0) return 0;
    if (f > -2147483648.0f && f < 2147483648.0f) return (int32_t)f;
    /* |f| >= 2^31: a float that large is an integer; reduce modulo 2^32 (rare, so double is fine here) */
    double d = fmod((double)f, 4294967296.0);
    if (d < 0) d += 4294967296.0;
    return (int32_t)(uint32_t)d;
}

uint32_t rt_touint32(V v) { return (uint32_t)rt_toint32(v); }

int rt_truthy(V v) {
    switch (v.tag) {
    case V_INT: case V_BOOL: return v.i != 0;
    case V_NUM: return !(v.d == 0 || isnan(v.d));
    case V_STR: return v.s->len != 0;
    case V_OBJ: return 1;
    default: return 0;
    }
}

static Str *array_join(Obj *a, Str *sep);

/* Decimal text of an int32 into buf (no newlib printf: ~5 us on the EE); returns the length. */
int rt_itoa(int32_t i, char *buf) {
    char t[12];
    int n = 0, k = 0;
    uint32_t u = i < 0 ? 0u - (uint32_t)i : (uint32_t)i;
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (i < 0) buf[k++] = '-';
    while (n) buf[k++] = t[--n];
    buf[k] = 0;
    return k;
}

Str *rt_intstr(int32_t i) {
    static Str *small[256];
    if (i >= 0 && i < 256 && small[i]) return small[i];
    char b[12];
    Str *s = rt_atom(b, (size_t)rt_itoa(i, b));
    if (i >= 0 && i < 256) small[i] = s;
    return s;
}

Str *rt_tostr(V v) {
    switch (v.tag) {
    case V_STR: return v.s;
    case V_INT: return rt_intstr(v.i);
    case V_NUM: return rt_numstr(v.d);
    case V_BOOL: return rt_atomz(v.i ? "true" : "false");
    case V_NULL: return rt_atomz("null");
    case V_UNDEF: return rt_atomz("undefined");
    default: {
        V p = to_primitive(v, 1);
        return p.tag == V_OBJ ? rt_atomz("[object Object]") : rt_tostr(p);
    }
    }
}

/* ToPrimitive: arrays join, functions their source (never compared by the game), objects with a toString method
   call it (MovieClip.toString through its prototype), others "[object Object]". */
static V to_primitive(V v, int hint_string) {
    (void)hint_string;
    if (v.tag != V_OBJ) return v;
    Obj *o = v.o;
    if (o->kind == O_ARRAY) return vstr(array_join(o, rt_atomz(",")));
    if (o->kind == O_FUNC) return vstr(rt_atomz("[type Function]"));
    static Str *k_to_string, *k_value_of;
    if (!k_to_string) { k_to_string = rt_atomz("toString"); k_value_of = rt_atomz("valueOf"); }
    V f = rt_get(v, k_value_of);
    if (f.tag == V_OBJ && f.o->kind == O_FUNC && f.o->fn) {
        V r = rt_call(f, v, 0, NULL);
        if (r.tag != V_OBJ) return r;
    }
    f = rt_get(v, k_to_string);
    if (f.tag == V_OBJ && f.o->kind == O_FUNC && f.o->fn) {
        V r = rt_call(f, v, 0, NULL);
        if (r.tag != V_OBJ) return r;
    }
    return vstr(rt_atomz("[object Object]"));
}

/* ================= operators ================= */

/* Inf/NaN operands, or a result that saturated: redo the operation in IEEE double (soft on the EE). */
static num special(num x, num y, num r, int op) {
    if (rt_ffinite(x) && rt_ffinite(y) && rt_ffinite(r) && !(op == 3 && y == 0) && !(op == 4 && y == 0)) return r;
    double dx = rt_fnan(x) ? (double)NAN : rt_finf(x) ? (x < 0 ? -(double)INFINITY : (double)INFINITY) : (double)x;
    double dy = rt_fnan(y) ? (double)NAN : rt_finf(y) ? (y < 0 ? -(double)INFINITY : (double)INFINITY) : (double)y;
    double d;
    switch (op) {
    case 0: d = dx + dy; break;
    case 1: d = dx - dy; break;
    case 2: d = dx * dy; break;
    case 3: d = dx / dy; break;
    default: d = fmod(dx, dy); break;
    }
    if (d != d) return (num)NAN;
    if (d > 3.4028234e38 || d < -3.4028234e38) return d < 0 ? -(num)INFINITY : (num)INFINITY;
    return (num)d;
}

V rt_add(V a, V b) {
    if (a.tag == V_INT && b.tag == V_INT) {
        int64_t r = (int64_t)a.i + b.i;
        if (r == (int32_t)r) return vint((int32_t)r);
        return vnum((num)r);
    }
    if (a.tag == V_OBJ) a = to_primitive(a, 0);
    if (b.tag == V_OBJ) b = to_primitive(b, 0);
    if (a.tag == V_STR || b.tag == V_STR) return vstr(rt_concat(rt_tostr(a), rt_tostr(b)));
    num x = rt_tonum(a), y = rt_tonum(b);
    return vnum(special(x, y, x + y, 0));
}

V rt_sub(V a, V b) {
    if (a.tag == V_INT && b.tag == V_INT) {
        int64_t r = (int64_t)a.i - b.i;
        if (r == (int32_t)r) return vint((int32_t)r);
    }
    num x = rt_tonum(a), y = rt_tonum(b);
    return vnum(special(x, y, x - y, 1));
}

V rt_mul(V a, V b) {
    if (a.tag == V_INT && b.tag == V_INT) {
        int64_t r = (int64_t)a.i * b.i;
        if (r == (int32_t)r && !(r == 0 && (a.i < 0 || b.i < 0))) return vint((int32_t)r);
    }
    num x = rt_tonum(a), y = rt_tonum(b);
    return vnum(special(x, y, x * y, 2));
}

V rt_div(V a, V b) {
    /* exact integer quotients stay exact (a float of a large int would round) */
    if (a.tag == V_INT && b.tag == V_INT && b.i != 0 && !(a.i == INT32_MIN && b.i == -1) && a.i % b.i == 0 && !(a.i == 0 && b.i < 0))
        return vint(a.i / b.i);
    num x = rt_tonum(a), y = rt_tonum(b);
    return vnum(special(x, y, y == 0 ? 0 : x / y, 3));
}

V rt_mod(V a, V b) {
    if (a.tag == V_INT && b.tag == V_INT && b.i > 0 && a.i >= 0) return vint(a.i % b.i);
    num x = rt_tonum(a), y = rt_tonum(b);
    return vnum(special(x, y, y == 0 || !rt_ffinite(x) || !rt_ffinite(y) ? 0 : fmodf(x, y), 4));
}

V rt_neg(V a) {
    if (a.tag == V_INT && a.i != 0 && a.i != INT32_MIN) return vint(-a.i);
    return vnum(-rt_tonum(a));
}

static int compare(V a, V b, int or_equal) {
    if (a.tag == V_INT && b.tag == V_INT) return or_equal ? a.i <= b.i : a.i < b.i;
    if (a.tag == V_OBJ) a = to_primitive(a, 0);
    if (b.tag == V_OBJ) b = to_primitive(b, 0);
    if (a.tag == V_STR && b.tag == V_STR) {
        int c = rt_str_cmp(a.s, b.s);
        return or_equal ? c <= 0 : c < 0;
    }
    num x = rt_tonum(a), y = rt_tonum(b);
    if (isnan(x) || isnan(y)) return 0;
    return or_equal ? x <= y : x < y;
}

int rt_lt(V a, V b) { return compare(a, b, 0); }
int rt_le(V a, V b) { return compare(a, b, 1); }

int rt_strict_eq(V a, V b) {
    int an = a.tag == V_INT || a.tag == V_NUM, bn = b.tag == V_INT || b.tag == V_NUM;
    if (an && bn) {
        if (a.tag == V_INT && b.tag == V_INT) return a.i == b.i;
        num x = rt_tonum(a), y = rt_tonum(b);
        if (isnan(x) || isnan(y)) return 0;
        if (isinf(x) || isinf(y)) return isinf(x) && isinf(y) && (x < 0) == (y < 0);
        return x == y;
    }
    if (a.tag != b.tag) return 0;
    switch (a.tag) {
    case V_UNDEF: case V_NULL: return 1;
    case V_BOOL: return a.i == b.i;
    case V_STR: return rt_str_eq(a.s, b.s);
    default: return a.o == b.o;
    }
}

int rt_loose_eq(V a, V b) {
    if (is_nullish(a) || is_nullish(b)) return is_nullish(a) && is_nullish(b);
    int an = a.tag == V_INT || a.tag == V_NUM, bn = b.tag == V_INT || b.tag == V_NUM;
    if (a.tag == b.tag || (an && bn)) return rt_strict_eq(a, b);
    if (a.tag == V_BOOL) return rt_loose_eq(vint(a.i), b);
    if (b.tag == V_BOOL) return rt_loose_eq(a, vint(b.i));
    if (an && b.tag == V_STR) return rt_strict_eq(a, vnum(rt_strnum(b.s)));
    if (a.tag == V_STR && bn) return rt_strict_eq(vnum(rt_strnum(a.s)), b);
    if (a.tag == V_OBJ && b.tag != V_OBJ) return rt_loose_eq(to_primitive(a, 0), b);
    if (b.tag == V_OBJ && a.tag != V_OBJ) return rt_loose_eq(a, to_primitive(b, 0));
    return 0;
}

Str *rt_typeof(V v) {
    switch (v.tag) {
    case V_UNDEF: return rt_atomz("undefined");
    case V_NULL: return rt_atomz("object");
    case V_BOOL: return rt_atomz("boolean");
    case V_INT: case V_NUM: return rt_atomz("number");
    case V_STR: return rt_atomz("string");
    default: return rt_atomz(v.o->kind == O_FUNC ? "function" : "object");
    }
}

/* ================= objects ================= */

static void heap_link(Obj *o) {
    o->next = heap_objs;
    heap_objs = o;
}

Obj *rt_obj_new(Obj *proto) {
    Obj *o = xalloc(sizeof(Obj));
    o->kind = O_PLAIN;
    o->proto = proto;
    heap_link(o);
    return o;
}

Obj *rt_array_new(uint32_t len) {
    Obj *o = rt_obj_new(rt_array_proto);
    o->kind = O_ARRAY;
    if (len) {
        o->ecap = len;
        o->elems = xalloc(sizeof(V) * len);
        heap_bytes -= 0;
        o->len = len;   /* elements start undefined (calloc: tag 0) */
    }
    return o;
}

Obj *rt_func_new(NativeFn fn, Str *name, uint32_t env_len) {
    Obj *o = rt_obj_new(rt_function_proto);
    o->kind = O_FUNC;
    o->fn = fn;
    o->name = name;
    if (env_len) {
        o->env = xalloc(sizeof(V) * env_len);
        o->env_len = env_len;
    }
    return o;
}

Prop *rt_own(Obj *o, Str *k) {
    if (!o->cap) return NULL;
    uint32_t m = o->cap - 1, i = k->hash & m;
    for (;;) {
        Prop *p = &o->props[i];
        if (p->k == k) return p;
        if (!p->k) return NULL;
        i = (i + 1) & m;
    }
}

static void grow(Obj *o) {
    Prop *old = o->props;
    uint32_t oc = o->cap;
    o->cap = oc ? oc * 2 : 8;
    o->props = xalloc(sizeof(Prop) * o->cap);
    for (uint32_t i = 0; i < oc; i++)
        if (old[i].k && old[i].k != (Str *)1) {
            uint32_t m = o->cap - 1, j = old[i].k->hash & m;
            while (o->props[j].k) j = (j + 1) & m;
            o->props[j] = old[i];
        }
    if (old) {
        heap_bytes -= sizeof(Prop) * oc;
        rt_pool_free(old);
    }
}

void rt_own_set(Obj *o, Str *k, V v) {
    Prop *p = rt_own(o, k);
    if (p) { p->v = v; return; }
    if ((o->count + 1) * 4 > o->cap * 3) grow(o);
    uint32_t m = o->cap - 1, i = k->hash & m;
    while (o->props[i].k) i = (i + 1) & m;
    o->props[i].k = k;
    o->props[i].v = v;
    o->props[i].order = o->stamp++;
    o->count++;
}

/* Deletion leaves a tombstone-free table: re-insert the cluster after the hole. */
static int own_delete(Obj *o, Str *k) {
    if (!o->cap) return 0;
    uint32_t m = o->cap - 1, i = k->hash & m;
    for (;;) {
        Prop *p = &o->props[i];
        if (!p->k) return 0;
        if (p->k == k) break;
        i = (i + 1) & m;
    }
    o->props[i].k = NULL;
    o->count--;
    for (uint32_t j = (i + 1) & m; o->props[j].k; j = (j + 1) & m) {
        Prop moved = o->props[j];
        o->props[j].k = NULL;
        uint32_t h = moved.k->hash & m;
        while (o->props[h].k) h = (h + 1) & m;
        o->props[h] = moved;
    }
    return 1;
}

/* "12" -> 12 when the key is a canonical array index. */
static int index_of(const Str *k, uint32_t *out) {
    if (!k->len || k->len > 10) return 0;
    if (k->len > 1 && k->s[0] == '0') return 0;
    uint64_t v = 0;
    for (uint32_t i = 0; i < k->len; i++) {
        if (k->s[i] < '0' || k->s[i] > '9') return 0;
        v = v * 10 + (uint32_t)(k->s[i] - '0');
    }
    if (v >= 4294967295u) return 0;
    *out = (uint32_t)v;
    return 1;
}

static Str *k_length;

static void array_set_len(Obj *a, uint32_t n) {
    if (n > a->ecap) {
        uint32_t c = a->ecap ? a->ecap : 4;
        while (c < n) c *= 2;
        V *e = xalloc(sizeof(V) * c);
        if (a->len) memcpy(e, a->elems, sizeof(V) * a->len);
        if (a->elems) { heap_bytes -= sizeof(V) * a->ecap; rt_pool_free(a->elems); }
        a->elems = e;
        a->ecap = c;
    }
    for (uint32_t i = n; i < a->len; i++) a->elems[i] = UNDEF;
    if (n > a->len) for (uint32_t i = a->len; i < n; i++) a->elems[i] = UNDEF;
    a->len = n;
}

static V proto_get(Obj *proto, Str *k, V self) {
    for (Obj *p = proto; p; p = p->proto) {
        if (p->hooks && p->hooks->get) {
            int found = 0;
            V r = p->hooks->get(p, k, &found);
            if (found) return r;
        }
        Prop *q = rt_own(p, k);
        if (q) return q->v;
    }
    (void)self;
    return UNDEF;
}

V rt_get(V ov, Str *k) {
    if (!k_length) k_length = rt_atomz("length");
    switch (ov.tag) {
    case V_OBJ: {
        Obj *o = ov.o;
        if (o->kind == O_ARRAY) {
            uint32_t i;
            if (k == k_length) return vint((int32_t)o->len);
            if (index_of(k, &i)) return i < o->len ? o->elems[i] : UNDEF;
        }
        if (o->hooks && o->hooks->get) {
            int found = 0;
            V r = o->hooks->get(o, k, &found);
            if (found) return r;
        }
        Prop *p = rt_own(o, k);
        if (p) return p->v;
        return proto_get(o->proto, k, ov);
    }
    case V_STR: {
        uint32_t i;
        if (k == k_length) return vint((int32_t)ov.s->len);
        if (index_of(k, &i)) return i < ov.s->len ? vstr(rt_atom(ov.s->s + i, 1)) : UNDEF;
        return proto_get(rt_string_proto, k, ov);
    }
    case V_INT: case V_NUM: return proto_get(rt_number_proto, k, ov);
    case V_BOOL: return proto_get(rt_bool_proto, k, ov);
    default: return UNDEF;
    }
}

Str *rt_index_key(V key) {
    if (key.tag == V_STR) return rt_intern(key.s);
    if (key.tag == V_INT) return rt_intstr(key.i);
    return rt_intern(rt_tostr(key));
}

V rt_get_v(V o, V key) {
    if (o.tag == V_OBJ && o.o->kind == O_ARRAY && key.tag == V_INT && key.i >= 0)
        return (uint32_t)key.i < o.o->len ? o.o->elems[key.i] : UNDEF;
    if (is_nullish(o)) return UNDEF;
    return rt_get(o, rt_index_key(key));
}

void rt_set(V ov, Str *k, V v) {
    if (ov.tag != V_OBJ) return;   /* primitives: assignment has no effect */
    if (!k_length) k_length = rt_atomz("length");
    Obj *o = ov.o;
    if (o->kind == O_ARRAY) {
        uint32_t i;
        if (k == k_length) {
            if (v.tag == V_INT && v.i >= 0) array_set_len(o, (uint32_t)v.i);
            return;
        }
        if (index_of(k, &i)) {
            if (i >= o->len) array_set_len(o, i + 1);
            o->elems[i] = v;
            return;
        }
    }
    if (o->hooks && o->hooks->set && o->hooks->set(o, k, v)) return;
    /* An accessor on the prototype chain (MovieClip properties) takes the write. */
    for (Obj *p = o->proto; p; p = p->proto)
        if (p->hooks && p->hooks->set && p->hooks->set(o, k, v)) return;
    rt_own_set(o, k, v);
}

void rt_set_v(V o, V key, V v) {
    if (o.tag == V_OBJ && o.o->kind == O_ARRAY && key.tag == V_INT && key.i >= 0) {
        Obj *a = o.o;
        if ((uint32_t)key.i >= a->len) array_set_len(a, (uint32_t)key.i + 1);
        a->elems[key.i] = v;
        return;
    }
    if (o.tag != V_OBJ) return;
    rt_set(o, rt_index_key(key), v);
}

int rt_has(V ov, Str *k) {
    if (ov.tag != V_OBJ) return 0;
    if (!k_length) k_length = rt_atomz("length");
    Obj *o = ov.o;
    if (o->kind == O_ARRAY) {
        uint32_t i;
        if (k == k_length) return 1;
        if (index_of(k, &i)) return i < o->len && o->elems[i].tag != V_UNDEF;
    }
    for (Obj *p = o; p; p = p->proto) {
        if (p->hooks && p->hooks->get) {
            int found = 0;
            p->hooks->get(p == o ? o : p, k, &found);
            if (found) return 1;
        }
        if (rt_own(p, k)) return 1;
    }
    return 0;
}

int rt_delete(V ov, Str *k) {
    if (ov.tag != V_OBJ) return 1;
    Obj *o = ov.o;
    uint32_t i;
    if (o->kind == O_ARRAY && index_of(k, &i)) {
        if (i < o->len) o->elems[i] = UNDEF;
        return 1;
    }
    if (o->hooks && o->hooks->del && o->hooks->del(o, k)) return 1;
    own_delete(o, k);
    return 1;
}

/* for-in order: integer keys ascending, then the others in insertion order. Names starting with '$' are runtime
   internals (as in game/as2rt.js $keys) and never listed. */
typedef struct { Str *k; uint32_t idx; uint32_t order; int is_index; } KeyRec;

static int key_cmp(const void *pa, const void *pb) {
    const KeyRec *a = pa, *b = pb;
    if (a->is_index != b->is_index) return b->is_index - a->is_index;
    if (a->is_index) return a->idx < b->idx ? -1 : a->idx > b->idx;
    return a->order < b->order ? -1 : a->order > b->order;
}

static Obj *keys_ex(V ov, int hide);
Obj *rt_keys(V ov) { return keys_ex(ov, 1); }
Obj *rt_keys_all(V ov) { return keys_ex(ov, 0); }

static Obj *keys_ex(V ov, int hide) {
    Obj *out = rt_array_new(0);
    if (ov.tag != V_OBJ) return out;
    Obj *o = ov.o;
    uint32_t n = 0;
    if (o->kind == O_ARRAY)
        for (uint32_t i = 0; i < o->len; i++)
            if (o->elems[i].tag != V_UNDEF) rt_set_v(vobj(out), vint((int32_t)n++), vstr(rt_tostr(vint((int32_t)i))));
    KeyRec *recs = o->count ? malloc(sizeof(KeyRec) * o->count) : NULL;
    uint32_t m = 0;
    for (uint32_t i = 0; i < o->cap; i++) {
        Prop *p = &o->props[i];
        if (!p->k || (hide && p->k->len && p->k->s[0] == '$')) continue;
        recs[m].k = p->k;
        recs[m].order = p->order;
        recs[m].is_index = index_of(p->k, &recs[m].idx);
        m++;
    }
    qsort(recs, m, sizeof(KeyRec), key_cmp);
    for (uint32_t i = 0; i < m; i++) rt_set_v(vobj(out), vint((int32_t)n++), vstr(recs[i].k));
    free(recs);
    return out;
}

V rt_call(V f, V self, int argc, const V *argv) {
    if (f.tag != V_OBJ || f.o->kind != O_FUNC || !f.o->fn) return UNDEF;
    return f.o->fn(self, argc, argv, f.o);
}

V rt_call_method(V o, Str *k, int argc, const V *argv) {
    if (is_nullish(o)) return UNDEF;
    V f = rt_get(o, k);
    return rt_call(f, o, argc, argv);
}

static Str *array_join(Obj *a, Str *sep) {
    if (!a->len) return rt_atomz("");
    Str *r = NULL;
    for (uint32_t i = 0; i < a->len; i++) {
        V e = a->elems[i];
        Str *s = is_nullish(e) ? rt_atomz("") : rt_tostr(e);
        r = r ? rt_concat(rt_concat(r, sep), s) : s;
    }
    return r;
}

Str *rt_array_join(Obj *a, Str *sep) { return array_join(a, sep); }

/* ================= gc ================= */

#define MAX_ROOTS 4096
static V *roots[MAX_ROOTS];
static int nroots;

void rt_root(V *slot) {
    if (nroots < MAX_ROOTS) roots[nroots++] = slot;
    else printf("CF2_FATAL rt_root: too many roots\n");
}

static Obj **pinned;
static uint32_t npinned, cpinned;

void rt_pin(Obj *o) {
    if (npinned == cpinned) {
        cpinned = cpinned ? cpinned * 2 : 256;
        pinned = realloc(pinned, sizeof(Obj *) * cpinned);
    }
    pinned[npinned++] = o;
}

static Obj **mark_stack;
static size_t mark_sp, mark_cap;

static void push_obj(Obj *o) {
    if (o->gc & GC_MARK) return;
    o->gc |= GC_MARK;
    if (mark_sp == mark_cap) {
        mark_cap = mark_cap ? mark_cap * 2 : 1024;
        mark_stack = realloc(mark_stack, sizeof(Obj *) * mark_cap);
    }
    mark_stack[mark_sp++] = o;
}

void rt_gc_mark_value(V v) {
    if (v.tag == V_OBJ) push_obj(v.o);
    else if (v.tag == V_STR) v.s->gc |= GC_MARK;
}

static void mark_children(Obj *o) {
    if (o->proto) push_obj(o->proto);
    if (o->name) o->name->gc |= GC_MARK;
    if (o->hooks && o->hooks->mark) o->hooks->mark(o);
    for (uint32_t i = 0; i < o->cap; i++)
        if (o->props[i].k) {
            o->props[i].k->gc |= GC_MARK;
            rt_gc_mark_value(o->props[i].v);
        }
    for (uint32_t i = 0; i < o->len; i++) rt_gc_mark_value(o->elems[i]);
    for (uint32_t i = 0; i < o->env_len; i++) rt_gc_mark_value(o->env[i]);
}

static void free_obj(Obj *o) {
    if (o->hooks && o->hooks->free && o->host) o->hooks->free(o);
    heap_bytes -= sizeof(Obj) + sizeof(Prop) * o->cap + sizeof(V) * (o->ecap + o->env_len);
    rt_pool_free(o->props);
    rt_pool_free(o->elems);
    rt_pool_free(o->env);
    rt_pool_free(o);
}

void rt_each_str(void (*f)(Str *)) { for (Str *t = heap_strs; t; t = t->next) f(t); }
void rt_each_obj(void (*f)(Obj *)) { for (Obj *o = heap_objs; o; o = o->next) f(o); }

void rt_gc(void) {
    for (int i = 0; i < nroots; i++) rt_gc_mark_value(*roots[i]);
    for (uint32_t i = 0; i < npinned; i++) push_obj(pinned[i]);
    Obj *protos[] = { rt_string_proto, rt_number_proto, rt_array_proto, rt_function_proto, rt_object_proto, rt_bool_proto };
    for (unsigned i = 0; i < sizeof(protos) / sizeof(protos[0]); i++) if (protos[i]) push_obj(protos[i]);
    if (rt_gc_mark_hook) rt_gc_mark_hook();
    while (mark_sp) mark_children(mark_stack[--mark_sp]);
    Obj **po = &heap_objs;
    while (*po) {
        Obj *o = *po;
        if (o->gc & GC_MARK) { o->gc &= ~GC_MARK; po = &o->next; }
        else { *po = o->next; free_obj(o); }
    }
    Str **ps = &heap_strs;
    while (*ps) {
        Str *s = *ps;
        if (s->gc & GC_MARK) { s->gc &= ~GC_MARK; ps = &s->next; }
        else { *ps = s->next; heap_bytes -= sizeof(Str) + s->len + 1; rt_pool_free(s); }
    }
    for (int b = 0; b < ATOM_BUCKETS; b++) {
        Str **pa = &atom_table[b];
        while (*pa) {
            Str *a = *pa;
            if ((a->gc & (STR_WEAK | GC_MARK)) == STR_WEAK) {
                *pa = a->next;
                heap_bytes -= sizeof(Str) + a->len + 1;
                rt_atom_count--;
                rt_atom_bytes -= (uint32_t)(sizeof(Str) + a->len + 1);
                for (int r = 0; r < 16; r++) if (rt_atom_recent[r] == a) rt_atom_recent[r] = NULL;
                rt_pool_free(a);
                continue;
            }
            a->gc &= ~GC_MARK;
            pa = &a->next;
        }
    }
}
