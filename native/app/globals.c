/* $G of the translated scripts: game/as2rt.js makeGlobals/installGlobals (Color, Sound, Point, Rectangle, Matrix,
   SharedObject, Key, Mouse, intervals, the AS1 global functions) plus the built-in methods the game calls on arrays,
   strings and numbers (Array.prototype.push..., String.prototype.split...), with QuickJS's semantics. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "audio.h"
#include "clip.h"
#include "input.h"
#include "save.h"

#define ARG(i) ((i) < argc ? argv[i] : UNDEF)
#define NATIVE(name) static V name(V self, int argc, const V *argv, Obj *F)
#define UNUSED (void)self; (void)argc; (void)argv; (void)F

extern V movieclip_class, bitmapdata_class;
float player_clock;   /* ms, advanced by the main loop (getTimer) */

static Str *A_(const char *s) { return rt_atomz(s); }
static void set(Obj *o, const char *k, V v) { rt_set(vobj(o), A_(k), v); }
static V get(V o, const char *k) { return rt_get(o, A_(k)); }
static Obj *new_obj(void) { return rt_obj_new(rt_object_proto); }

static V class_new(const char *name, NativeFn ctor, Obj **proto_out) {
    Obj *proto = new_obj();
    Obj *cls = rt_func_new(ctor, A_(name), 0);
    rt_own_set(cls, A_("prototype"), vobj(proto));
    rt_own_set(proto, A_("constructor"), vobj(cls));
    if (proto_out) *proto_out = proto;
    return vobj(cls);
}

/* ================= Array.prototype ================= */
static Obj *self_array(V self) { return self.tag == V_OBJ && self.o->kind == O_ARRAY ? self.o : NULL; }

NATIVE(a_push) {
    (void)F;
    Obj *a = self_array(self);
    if (!a) return UNDEF;
    for (int i = 0; i < argc; i++) rt_set_v(self, vint((int32_t)a->len), argv[i]);
    return vint((int32_t)a->len);
}
NATIVE(a_pop) {
    UNUSED;
    Obj *a = self_array(self);
    if (!a || !a->len) return UNDEF;
    V v = a->elems[a->len - 1];
    rt_set(self, A_("length"), vint((int32_t)a->len - 1));
    return v;
}
NATIVE(a_shift) {
    UNUSED;
    Obj *a = self_array(self);
    if (!a || !a->len) return UNDEF;
    V v = a->elems[0];
    memmove(a->elems, a->elems + 1, sizeof(V) * (a->len - 1));
    rt_set(self, A_("length"), vint((int32_t)a->len - 1));
    return v;
}
NATIVE(a_unshift) {
    (void)F;
    Obj *a = self_array(self);
    if (!a) return UNDEF;
    uint32_t n = a->len;
    rt_set(self, A_("length"), vint((int32_t)(n + (uint32_t)argc)));
    memmove(a->elems + argc, a->elems, sizeof(V) * n);
    for (int i = 0; i < argc; i++) a->elems[i] = argv[i];
    return vint((int32_t)a->len);
}
NATIVE(a_join) {
    (void)F;
    Obj *a = self_array(self);
    if (!a) return UNDEF;
    return vstr(rt_array_join(a, ARG(0).tag == V_UNDEF ? A_(",") : rt_tostr(ARG(0))));
}
NATIVE(a_to_string) { UNUSED; Obj *a = self_array(self); return a ? vstr(rt_array_join(a, A_(","))) : UNDEF; }
NATIVE(a_index_of) {
    (void)F;
    Obj *a = self_array(self);
    if (!a) return vint(-1);
    int32_t from = argc > 1 ? rt_toint32(argv[1]) : 0;
    if (from < 0) from += (int32_t)a->len;
    if (from < 0) from = 0;
    for (uint32_t i = (uint32_t)from; i < a->len; i++) if (rt_strict_eq(a->elems[i], ARG(0))) return vint((int32_t)i);
    return vint(-1);
}
NATIVE(a_reverse) {
    UNUSED;
    Obj *a = self_array(self);
    if (!a) return self;
    for (uint32_t i = 0, j = a->len ? a->len - 1 : 0; i < j; i++, j--) {
        V t = a->elems[i];
        a->elems[i] = a->elems[j];
        a->elems[j] = t;
    }
    return self;
}
static int32_t rel_index(V v, uint32_t len, int32_t dflt) {
    if (v.tag == V_UNDEF) return dflt;
    float f = rt_tonum(v);
    int32_t i = isnan(f) ? 0 : f < -2147483647.0f ? -2147483647 : f > 2147483647.0f ? 2147483647 : (int32_t)f;
    if (i < 0) i += (int32_t)len;
    if (i < 0) i = 0;
    if (i > (int32_t)len) i = (int32_t)len;
    return i;
}
NATIVE(a_slice) {
    (void)F;
    Obj *a = self_array(self);
    if (!a) return UNDEF;
    int32_t s = rel_index(ARG(0), a->len, 0), e = rel_index(ARG(1), a->len, (int32_t)a->len);
    Obj *r = rt_array_new(0);
    for (int32_t i = s; i < e; i++) rt_set_v(vobj(r), vint(i - s), a->elems[i]);
    return vobj(r);
}
NATIVE(a_splice) {
    (void)F;
    Obj *a = self_array(self);
    if (!a) return UNDEF;
    uint32_t len = a->len;
    int32_t s = rel_index(ARG(0), len, 0);
    int32_t del = argc < 2 ? (int32_t)len - s : rt_toint32(ARG(1));
    if (del < 0) del = 0;
    if (del > (int32_t)len - s) del = (int32_t)len - s;
    Obj *removed = rt_array_new(0);
    for (int32_t i = 0; i < del; i++) rt_set_v(vobj(removed), vint(i), a->elems[s + i]);
    int32_t ins = argc > 2 ? argc - 2 : 0;
    uint32_t nlen = len - (uint32_t)del + (uint32_t)ins;
    V *tail = malloc(sizeof(V) * (len - (uint32_t)s - (uint32_t)del + 1));
    uint32_t nt = len - (uint32_t)s - (uint32_t)del;
    memcpy(tail, a->elems + s + del, sizeof(V) * nt);
    rt_set(self, A_("length"), vint((int32_t)nlen));
    for (int32_t i = 0; i < ins; i++) a->elems[s + i] = argv[2 + i];
    memcpy(a->elems + s + ins, tail, sizeof(V) * nt);
    free(tail);
    return vobj(removed);
}
NATIVE(a_concat) {
    (void)F;
    Obj *a = self_array(self);
    if (!a) return UNDEF;
    Obj *r = rt_array_new(0);
    int32_t n = 0;
    for (uint32_t i = 0; i < a->len; i++) rt_set_v(vobj(r), vint(n++), a->elems[i]);
    for (int k = 0; k < argc; k++) {
        if (argv[k].tag == V_OBJ && argv[k].o->kind == O_ARRAY)
            for (uint32_t i = 0; i < argv[k].o->len; i++) rt_set_v(vobj(r), vint(n++), argv[k].o->elems[i]);
        else rt_set_v(vobj(r), vint(n++), argv[k]);
    }
    return vobj(r);
}

/* sort / sortOn (AS2 sortOn is Flash's; QuickJS has none, so the JS build skipped it: see DIVERGENCES.md) */
enum { SO_CASEINSENSITIVE = 1, SO_DESCENDING = 2, SO_UNIQUESORT = 4, SO_RETURNINDEXEDARRAY = 8, SO_NUMERIC = 16 };
typedef struct { Str **fields; int *opts; int nf; V cmp_fn; int plain_opts; } SortCtx;
static SortCtx *sctx;

static int cmp_values(V a, V b, int opts) {
    int r;
    if (opts & SO_NUMERIC) {
        float x = rt_tonum(a), y = rt_tonum(b);
        r = x < y ? -1 : x > y ? 1 : 0;
    } else {
        Str *x = rt_tostr(a), *y = rt_tostr(b);
        if (opts & SO_CASEINSENSITIVE) {
            uint32_t n = x->len < y->len ? x->len : y->len;
            r = 0;
            for (uint32_t i = 0; i < n && !r; i++) {
                int cx = (uint8_t)x->s[i], cy = (uint8_t)y->s[i];
                if (cx >= 'A' && cx <= 'Z') cx += 32;
                if (cy >= 'A' && cy <= 'Z') cy += 32;
                r = cx - cy;
            }
            if (!r) r = x->len < y->len ? -1 : x->len > y->len;
        } else r = rt_str_cmp(x, y);
    }
    return opts & SO_DESCENDING ? -r : r;
}

/* JS Array.prototype.sort: undefined last; default compares strings; with a comparator, its sign. Stable merge sort. */
static int sort_cmp(V a, V b) {
    if (a.tag == V_UNDEF) return b.tag == V_UNDEF ? 0 : 1;
    if (b.tag == V_UNDEF) return -1;
    if (sctx->nf) {
        for (int i = 0; i < sctx->nf; i++) {
            int r = cmp_values(rt_get(a, sctx->fields[i]), rt_get(b, sctx->fields[i]), sctx->opts[i]);
            if (r) return r;
        }
        return 0;
    }
    if (sctx->cmp_fn.tag == V_OBJ) {
        V args[2] = {a, b};
        float r = rt_tonum(js_call(sctx->cmp_fn, UNDEF, 2, args));
        return r < 0 ? -1 : r > 0 ? 1 : 0;
    }
    return cmp_values(a, b, sctx->plain_opts);
}

static void merge_sort(V *v, V *tmp, uint32_t n) {
    if (n < 2) return;
    uint32_t h = n / 2;
    merge_sort(v, tmp, h);
    merge_sort(v + h, tmp, n - h);
    uint32_t i = 0, j = h, k = 0;
    while (i < h && j < n) tmp[k++] = sort_cmp(v[j], v[i]) < 0 ? v[j++] : v[i++];
    while (i < h) tmp[k++] = v[i++];
    while (j < n) tmp[k++] = v[j++];
    memcpy(v, tmp, sizeof(V) * n);
}

static V do_sort(V self, SortCtx *c) {
    Obj *a = self_array(self);
    if (!a) return self;
    SortCtx *saved = sctx;
    sctx = c;
    V *tmp = malloc(sizeof(V) * (a->len ? a->len : 1));
    merge_sort(a->elems, tmp, a->len);
    free(tmp);
    sctx = saved;
    return self;
}

NATIVE(a_sort) {
    (void)F;
    SortCtx c = {0};
    if (ARG(0).tag == V_OBJ && ARG(0).o->kind == O_FUNC) c.cmp_fn = ARG(0);
    else if (ARG(0).tag == V_INT) c.plain_opts = ARG(0).i;
    return do_sort(self, &c);
}

NATIVE(a_sort_on) {
    (void)F;
    SortCtx c = {0};
    Str *fields[16];
    int opts[16];
    V f = ARG(0), o = ARG(1);
    if (f.tag == V_OBJ && f.o->kind == O_ARRAY) {
        for (uint32_t i = 0; i < f.o->len && i < 16; i++) {
            fields[c.nf] = rt_intern(rt_tostr(f.o->elems[i]));
            V oi = o.tag == V_OBJ && o.o->kind == O_ARRAY ? rt_get_v(o, vint((int32_t)i)) : o;
            opts[c.nf++] = oi.tag == V_UNDEF ? 0 : rt_toint32(oi);
        }
    } else {
        fields[0] = rt_intern(rt_tostr(f));
        opts[0] = o.tag == V_UNDEF ? 0 : rt_toint32(o);
        c.nf = 1;
    }
    c.fields = fields;
    c.opts = opts;
    return do_sort(self, &c);
}

/* ================= String.prototype ================= */
static Str *self_str(V self) { return self.tag == V_STR ? self.s : rt_tostr(self); }

NATIVE(s_char_at) {
    (void)F;
    Str *s = self_str(self);
    float f = rt_tonum(ARG(0));
    int32_t i = isnan(f) ? 0 : (int32_t)f;
    return vstr(i >= 0 && (uint32_t)i < s->len ? rt_atom(s->s + i, 1) : A_(""));
}
NATIVE(s_char_code_at) {
    (void)F;
    Str *s = self_str(self);
    float f = rt_tonum(ARG(0));
    int32_t i = isnan(f) ? 0 : (int32_t)f;
    return i >= 0 && (uint32_t)i < s->len ? vint((uint8_t)s->s[i]) : vnum(NAN);
}
NATIVE(s_substr) {
    (void)F;
    Str *s = self_str(self);
    int32_t st = rel_index(ARG(0), s->len, 0);
    float lf = ARG(1).tag == V_UNDEF ? (float)s->len : rt_tonum(ARG(1));
    int32_t n = isnan(lf) || lf < 0 ? 0 : lf > (float)(s->len - (uint32_t)st) ? (int32_t)(s->len - (uint32_t)st) : (int32_t)lf;
    return vstr(rt_str(s->s + st, (size_t)n));
}
static int32_t clamp_index(V v, uint32_t len, int32_t dflt) {
    if (v.tag == V_UNDEF) return dflt;
    float f = rt_tonum(v);
    if (isnan(f) || f < 0) return 0;
    return f > (float)len ? (int32_t)len : (int32_t)f;
}
NATIVE(s_substring) {
    (void)F;
    Str *s = self_str(self);
    int32_t a = clamp_index(ARG(0), s->len, 0), b = clamp_index(ARG(1), s->len, (int32_t)s->len);
    if (a > b) { int32_t t = a; a = b; b = t; }
    return vstr(rt_str(s->s + a, (size_t)(b - a)));
}
NATIVE(s_slice) {
    (void)F;
    Str *s = self_str(self);
    int32_t a = rel_index(ARG(0), s->len, 0), b = rel_index(ARG(1), s->len, (int32_t)s->len);
    return vstr(b > a ? rt_str(s->s + a, (size_t)(b - a)) : A_(""));
}
static V change_case(V self, int up) {
    Str *s = self_str(self);
    char *b = malloc(s->len + 1);
    for (uint32_t i = 0; i < s->len; i++) {
        int c = (uint8_t)s->s[i];
        if (up && ((c >= 'a' && c <= 'z') || (c >= 0xe0 && c <= 0xfe && c != 0xf7))) c -= 32;
        else if (!up && ((c >= 'A' && c <= 'Z') || (c >= 0xc0 && c <= 0xde && c != 0xd7))) c += 32;
        b[i] = (char)c;
    }
    Str *r = rt_str(b, s->len);
    free(b);
    return vstr(r);
}
NATIVE(s_upper) { UNUSED; return change_case(self, 1); }
NATIVE(s_lower) { UNUSED; return change_case(self, 0); }
static int32_t str_find(Str *s, Str *t, int32_t from, int last) {
    if (last) {
        for (int32_t i = from; i >= 0; i--)
            if ((uint32_t)i + t->len <= s->len && memcmp(s->s + i, t->s, t->len) == 0) return i;
        return -1;
    }
    for (int32_t i = from; (uint32_t)i + t->len <= s->len; i++) if (memcmp(s->s + i, t->s, t->len) == 0) return i;
    return -1;
}
NATIVE(s_index_of) {
    (void)F;
    Str *s = self_str(self), *t = rt_tostr(ARG(0));
    int32_t from = clamp_index(ARG(1), s->len, 0);
    return vint(str_find(s, t, from, 0));
}
NATIVE(s_last_index_of) {
    (void)F;
    Str *s = self_str(self), *t = rt_tostr(ARG(0));
    int32_t from = (int32_t)s->len;
    if (ARG(1).tag != V_UNDEF) { float f = rt_tonum(ARG(1)); if (!isnan(f)) from = f < 0 ? 0 : (int32_t)fminf(f, (float)s->len); }
    return vint(str_find(s, t, from, 1));
}
NATIVE(s_split) {
    (void)F;
    Str *s = self_str(self);
    Obj *r = rt_array_new(0);
    int32_t n = 0;
    if (ARG(0).tag == V_UNDEF) { rt_set_v(vobj(r), vint(0), vstr(s)); return vobj(r); }
    Str *sep = rt_tostr(ARG(0));
    uint32_t limit = ARG(1).tag == V_UNDEF ? 0xffffffffu : rt_touint32(ARG(1));
    if (!sep->len) {
        for (uint32_t i = 0; i < s->len && (uint32_t)n < limit; i++) rt_set_v(vobj(r), vint(n++), vstr(rt_atom(s->s + i, 1)));
        return vobj(r);
    }
    uint32_t p = 0;
    for (;;) {
        if ((uint32_t)n >= limit) break;
        int32_t q = str_find(s, sep, (int32_t)p, 0);
        if (q < 0) { rt_set_v(vobj(r), vint(n++), vstr(rt_str(s->s + p, s->len - p))); break; }
        rt_set_v(vobj(r), vint(n++), vstr(rt_str(s->s + p, (size_t)q - p)));
        p = (uint32_t)q + sep->len;
    }
    return vobj(r);
}
NATIVE(s_to_string) { UNUSED; return vstr(self_str(self)); }
NATIVE(s_concat) {
    (void)F;
    Str *s = self_str(self);
    for (int i = 0; i < argc; i++) s = rt_concat(s, rt_tostr(argv[i]));
    return vstr(s);
}

/* ================= Number / Object prototypes ================= */
NATIVE(n_to_string) {
    (void)F;
    if (ARG(0).tag != V_UNDEF && rt_toint32(ARG(0)) != 10 && self.tag == V_INT) {
        int radix = rt_toint32(ARG(0));
        if (radix < 2 || radix > 36) return vstr(rt_tostr(self));
        char b[40], *p = b + 39;
        *p = 0;
        uint32_t u = self.i < 0 ? 0u - (uint32_t)self.i : (uint32_t)self.i;
        do { int d = (int)(u % (uint32_t)radix); *--p = (char)(d < 10 ? '0' + d : 'a' + d - 10); u /= (uint32_t)radix; } while (u);
        if (self.i < 0) *--p = '-';
        return vstr(rt_atomz(p));
    }
    return vstr(rt_tostr(self));
}
NATIVE(o_to_string) { UNUSED; return vstr(A_("[object Object]")); }
NATIVE(o_has_own) {
    (void)F;
    if (self.tag != V_OBJ) return vbool(0);
    Str *k = rt_index_key(ARG(0));
    if (self.o->kind == O_ARRAY) {
        float f = rt_strnum(k);
        if (f >= 0 && f < (float)self.o->len && f == (int32_t)f) return vbool(self.o->elems[(int32_t)f].tag != V_UNDEF);
    }
    return vbool(rt_own(self.o, k) != NULL);
}
NATIVE(f_call) {
    (void)F;
    return js_call(self, ARG(0), argc > 0 ? argc - 1 : 0, argv + (argc > 0 ? 1 : 0));
}
NATIVE(f_apply) {
    (void)F;
    V args = ARG(1);
    if (args.tag == V_OBJ && args.o->kind == O_ARRAY) return js_call(self, ARG(0), (int)args.o->len, args.o->elems);
    return js_call(self, ARG(0), 0, NULL);
}

/* ================= constructors and conversions ================= */
NATIVE(g_array) {
    (void)F;
    /* $new(Array, n) -> length n; otherwise the elements. Called as a function, the same. */
    Obj *a;
    if (argc == 1 && (argv[0].tag == V_INT || argv[0].tag == V_NUM)) {
        float f = rt_tonum(argv[0]);
        if (f < 0 || f != (uint32_t)f) js_throw("RangeError: invalid array length");
        a = rt_array_new((uint32_t)f);
    } else {
        a = rt_array_new((uint32_t)argc);
        for (int i = 0; i < argc; i++) a->elems[i] = argv[i];
    }
    (void)self;
    return vobj(a);   /* an object result replaces $new's fresh object */
}
NATIVE(g_object) { UNUSED; return ARG(0).tag == V_OBJ ? ARG(0) : vobj(new_obj()); }
NATIVE(g_number) { UNUSED; return argc ? vnum(rt_tonum(argv[0])) : vint(0); }
NATIVE(g_string) { UNUSED; return argc ? vstr(rt_tostr(argv[0])) : vstr(A_("")); }
NATIVE(g_boolean) { UNUSED; return vbool(rt_truthy(ARG(0))); }
NATIVE(g_parse_int) {
    (void)self; (void)F;
    Str *s = rt_tostr(ARG(0));
    int radix = ARG(1).tag == V_UNDEF ? 0 : rt_toint32(ARG(1));
    const char *p = s->s, *e = s->s + s->len;
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    int neg = 0;
    if (p < e && (*p == '+' || *p == '-')) neg = *p++ == '-';
    if ((radix == 0 || radix == 16) && e - p > 1 && p[0] == '0' && (p[1] | 32) == 'x') { p += 2; radix = 16; }
    if (!radix) radix = 10;
    if (radix < 2 || radix > 36) return vnum(NAN);
    double v = 0;
    int any = 0;
    for (; p < e; p++) {
        int c = (uint8_t)*p, d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'z' ? (c | 32) - 'a' + 10 : 99;
        if (d >= radix) break;
        v = v * radix + d;
        any = 1;
    }
    if (!any) return vnum(NAN);
    return vnum((num)(neg ? -v : v));
}
NATIVE(g_parse_float) {
    (void)self; (void)F;
    Str *s = rt_tostr(ARG(0));
    const char *p = s->s, *e = s->s + s->len;
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    const char *q = p;
    if (q < e && (*q == '+' || *q == '-')) q++;
    if ((size_t)(e - q) >= 8 && !memcmp(q, "Infinity", 8)) return vnum(*p == '-' ? -INFINITY : INFINITY);
    int digits = 0;
    while (q < e && *q >= '0' && *q <= '9') { q++; digits++; }
    if (q < e && *q == '.') { q++; while (q < e && *q >= '0' && *q <= '9') { q++; digits++; } }
    if (!digits) return vnum(NAN);
    if (q < e && (*q | 32) == 'e') {
        const char *r = q + 1;
        if (r < e && (*r == '+' || *r == '-')) r++;
        if (r < e && *r >= '0' && *r <= '9') { while (r < e && *r >= '0' && *r <= '9') r++; q = r; }
    }
    return vnum(rt_strnum(rt_atom(p, (size_t)(q - p))));
}
NATIVE(g_is_nan) { UNUSED; return vbool(isnan(rt_tonum(ARG(0)))); }
NATIVE(g_is_finite) { UNUSED; return vbool(isfinite(rt_tonum(ARG(0)))); }

/* escape/unescape (JS: A-Z a-z 0-9 @*_+-./ kept) */
NATIVE(g_escape) {
    UNUSED;
    Str *s = rt_tostr(ARG(0));
    char *b = malloc(s->len * 3 + 1);
    size_t n = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        int c = (uint8_t)s->s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || strchr("@*_+-./", c)) b[n++] = (char)c;
        else n += (size_t)sprintf(b + n, "%%%02X", c);
    }
    Str *r = rt_str(b, n);
    free(b);
    return vstr(r);
}
static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }
NATIVE(g_unescape) {
    UNUSED;
    Str *s = rt_tostr(ARG(0));
    char *b = malloc(s->len + 1);
    size_t n = 0;
    for (uint32_t i = 0; i < s->len; i++) {
        if (s->s[i] == '%' && i + 2 < s->len && hexv((uint8_t)s->s[i + 1]) >= 0 && hexv((uint8_t)s->s[i + 2]) >= 0) {
            b[n++] = (char)(hexv((uint8_t)s->s[i + 1]) * 16 + hexv((uint8_t)s->s[i + 2]));
            i += 2;
        } else b[n++] = s->s[i];
    }
    Str *r = rt_str(b, n);
    free(b);
    return vstr(r);
}

/* AS1 globals */
NATIVE(g_random) {
    UNUSED;
    float n = floorf(rt_tonum(ARG(0)));
    if (!(n > 0)) return vint(0);
    extern V js_math_random(void);
    return vnum(floorf(rt_tonum(js_math_random()) * n));
}
NATIVE(g_int) { UNUSED; float x = rt_tonum(ARG(0)); return isfinite(x) ? vnum(truncf(x)) : vint(0); }
NATIVE(g_trace) { UNUSED; Str *s = rt_tostr(ARG(0)); printf("trace: %.*s\n", (int)s->len, s->s); return UNDEF; }
NATIVE(g_get_timer) { UNUSED; return vnum(floorf(player_clock)); }
NATIVE(g_nop) { UNUSED; return UNDEF; }
NATIVE(g_true) { UNUSED; return vbool(1); }
NATIVE(g_false) { UNUSED; return vbool(0); }
NATIVE(g_null) { UNUSED; return VNULL; }
NATIVE(g_zero) { UNUSED; return vint(0); }
NATIVE(g_chr) {
    UNUSED;
    int32_t c = rt_toint32(ARG(0)) & 0xffff;
    char ch = (char)(c <= 0xff ? c : '?');
    return vstr(rt_atom(&ch, 1));
}
NATIVE(g_ord) { UNUSED; Str *s = rt_tostr(ARG(0)); return s->len ? vint((uint8_t)s->s[0]) : vnum(NAN); }
NATIVE(g_length) { UNUSED; return vint((int32_t)rt_tostr(ARG(0))->len); }
NATIVE(g_substring) {
    UNUSED;
    /* String(s).substr(Number(i) - 1, Number(n)) */
    V a[2] = {vnum(rt_tonum(ARG(1)) - 1), vnum(rt_tonum(ARG(2)))};
    return s_substr(vstr(rt_tostr(ARG(0))), 2, a, NULL);
}
NATIVE(g_get_version) { UNUSED; return vstr(A_("PS2 8,0,0,0")); }
NATIVE(g_stop_all) { UNUSED; audio_stop_all(); return UNDEF; }

V js_eval_path(V base, Str *path) {
    V cur = base;
    uint32_t i = 0;
    int first = 1;
    while (i <= path->len) {
        uint32_t j = i;
        while (j < path->len && path->s[j] != '.' && path->s[j] != ':' && path->s[j] != '/') j++;
        Str *p = rt_atom(path->s + i, j - i);
        if (!p->len) {
            if (first) cur = vobj(player.root);
            first = 0;
        } else {
            if (!strcmp(p->s, "_root") || !strcmp(p->s, "_level0")) cur = vobj(player.root);
            else if (!strcmp(p->s, "_parent") || !strcmp(p->s, "..")) cur = is_nullish(cur) ? cur : (is_clip(cur) ? (CL(cur.o)->parent ? vobj(CL(cur.o)->parent) : UNDEF) : rt_get(cur, A_("$parent")));
            else if (!strcmp(p->s, "this")) {}
            else cur = is_nullish(cur) ? UNDEF : rt_get(cur, p);
            first = 0;
        }
        i = j + 1;
    }
    return cur;
}
static V to_target(V t) { return t.tag == V_STR ? js_eval_path(vobj(player.root), t.s) : t; }
NATIVE(g_eval) { UNUSED; return js_eval_path(vobj(player.root), rt_tostr(ARG(0))); }
NATIVE(g_dollar_eval) { UNUSED; return js_eval_path(ARG(0), rt_tostr(ARG(1))); }
NATIVE(g_set) { UNUSED; rt_set(vobj(player.root), rt_intern(rt_tostr(ARG(0))), ARG(1)); return UNDEF; }
NATIVE(g_remove_movie) {
    UNUSED;
    V t = to_target(ARG(0));
    if (is_clip(t)) rt_call_method(t, A_("removeMovieClip"), 0, NULL);
    return UNDEF;
}
NATIVE(g_unload_movie) {
    UNUSED;
    V t = to_target(ARG(0));
    if (is_clip(t)) rt_call_method(t, A_("unloadMovie"), 0, NULL);
    return UNDEF;
}
NATIVE(g_duplicate) {
    UNUSED;
    V t = to_target(ARG(0));
    return is_clip(t) ? rt_call_method(t, A_("duplicateMovieClip"), argc > 1 ? argc - 1 : 0, argv + 1) : UNDEF;
}
NATIVE(g_start_drag) {
    UNUSED;
    V t = to_target(ARG(0));
    if (is_clip(t)) rt_call_method(t, A_("startDrag"), argc > 1 ? argc - 1 : 0, argv + 1);
    return UNDEF;
}
extern V player_drag;
NATIVE(g_stop_drag) { UNUSED; player_drag = UNDEF; return UNDEF; }
NATIVE(g_get_property) { UNUSED; return rt_truthy(ARG(0)) ? rt_get(ARG(0), rt_index_key(ARG(1))) : UNDEF; }
NATIVE(g_set_property) { UNUSED; if (rt_truthy(ARG(0))) rt_set(ARG(0), rt_index_key(ARG(1)), ARG(2)); return UNDEF; }
NATIVE(g_target_path) { UNUSED; return is_clip(ARG(0)) ? rt_get(ARG(0), A_("_target")) : UNDEF; }
NATIVE(g_number_to_string) { UNUSED; return vstr(rt_tostr(ARG(0))); }

/* ================= Key / Mouse / Selection ================= */
NATIVE(k_is_down) {
    UNUSED;
    unsigned code = (unsigned)rt_toint32(ARG(0));
    return vbool(code < CF2_INPUT_KEYS && key_state[code] != 0);
}
NATIVE(k_player_code) { UNUSED; return vint(player_key_code(rt_toint32(ARG(0)), rt_toint32(ARG(1)))); }
NATIVE(k_multitap_players) { UNUSED; return vint((int)multitap_players); }
NATIVE(k_get_code) { UNUSED; return vint(last_key); }
NATIVE(k_get_ascii) { UNUSED; return vint(last_ascii); }
static V listener_add(V list, V l) {
    Obj *a = list.o;
    if (!rt_truthy(l)) return UNDEF;
    for (uint32_t i = 0; i < a->len; i++) if (rt_strict_eq(a->elems[i], l)) return UNDEF;
    rt_set_v(list, vint((int32_t)a->len), l);
    return UNDEF;
}
static V listener_remove(V list, V l) {
    Obj *a = list.o;
    for (uint32_t i = 0; i < a->len; i++)
        if (rt_strict_eq(a->elems[i], l)) {
            memmove(a->elems + i, a->elems + i + 1, sizeof(V) * (a->len - i - 1));
            a->len--;
            break;
        }
    return UNDEF;
}
NATIVE(k_add) { UNUSED; return listener_add(key_listeners, ARG(0)); }
NATIVE(k_remove) { UNUSED; return listener_remove(key_listeners, ARG(0)); }
NATIVE(m_add) { UNUSED; return listener_add(mouse_listeners, ARG(0)); }
NATIVE(m_remove) { UNUSED; return listener_remove(mouse_listeners, ARG(0)); }
int cursor_hidden;
NATIVE(m_hide) { UNUSED; cursor_hidden = 1; return UNDEF; }
NATIVE(m_show) { UNUSED; cursor_hidden = 0; return UNDEF; }

/* ================= Color ================= */
NATIVE(c_ctor) { (void)F; rt_set(self, A_("target"), is_clip(ARG(0)) ? ARG(0) : VNULL); return UNDEF; }
static Clip *color_target(V self) {
    V t = rt_get(self, A_("target"));
    return is_clip(t) ? CL(t.o) : NULL;
}
NATIVE(c_set_rgb) {
    (void)F;
    Clip *t = color_target(self);
    if (!t) return UNDEF;
    int32_t rgb = rt_toint32(ARG(0));
    float *f = NF + t->n * NODE_WORDS;
    f[14] = f[15] = f[16] = 0;
    f[18] = (float)((rgb >> 16) & 255);
    f[19] = (float)((rgb >> 8) & 255);
    f[20] = (float)(rgb & 255);
    NI[t->n * NODE_WORDS + 5] |= F_HASCX;
    t->scripted = 1;
    return UNDEF;
}
NATIVE(c_get_rgb) {
    UNUSED;
    Clip *t = color_target(self);
    if (!t) return vint(0);
    float *f = NF + t->n * NODE_WORDS;
    return vint(((int32_t)f[18] << 16) | ((int32_t)f[19] << 8) | (int32_t)f[20]);
}
static const char *const cx_keys[8] = {"ra", "ga", "ba", "aa", "rb", "gb", "bb", "ab"};
NATIVE(c_get_transform) {
    UNUSED;
    Clip *t = color_target(self);
    Obj *o = new_obj();
    for (int k = 0; k < 8; k++) {
        float v = t ? NF[t->n * NODE_WORDS + 14 + k] * (k < 4 ? 100 : 1) : (k < 4 ? 100 : 0);
        set(o, cx_keys[k], vnum(v));
    }
    return vobj(o);
}
NATIVE(c_set_transform) {
    (void)F;
    Clip *t = color_target(self);
    V c = ARG(0);
    if (!t || !rt_truthy(c)) return UNDEF;
    V cur = c_get_transform(self, 0, NULL, NULL);
    float *f = NF + t->n * NODE_WORDS;
    for (int k = 0; k < 8; k++) {
        V v = get(c, cx_keys[k]);
        float x = v.tag != V_UNDEF ? rt_tonum(v) : rt_tonum(get(cur, cx_keys[k]));
        f[14 + k] = k < 4 ? x / 100 : x;
    }
    t->alpha = f[17] * 100;
    NI[t->n * NODE_WORDS + 5] |= F_HASCX;
    return UNDEF;
}

/* ================= Sound (game/audio.js does the work: audio.c) ================= */
NATIVE(snd_ctor) {
    (void)F;
    rt_set(self, A_("target"), is_clip(ARG(0)) ? ARG(0) : VNULL);
    rt_set(self, A_("id"), VNULL);
    rt_set(self, A_("cid"), UNDEF);
    rt_set(self, A_("duration"), UNDEF);
    rt_set(self, A_("onSoundComplete"), UNDEF);
    return UNDEF;
}
NATIVE(snd_attach) {
    (void)F;
    Str *id = rt_intern(rt_tostr(ARG(0)));
    rt_set(self, A_("id"), vstr(id));
    Prop *p = rt_own(lib.export_map, id);
    rt_set(self, A_("cid"), p ? p->v : UNDEF);
    rt_set(self, A_("duration"), p ? audio_sound_duration(p->v.i) : UNDEF);
    return UNDEF;
}
NATIVE(snd_start) {
    (void)F;
    if (get(self, "cid").tag != V_UNDEF) {
        float off = rt_tonum(ARG(0)), loops = rt_tonum(ARG(1));
        audio_sound_start(self, isnan(off) ? 0 : off, isnan(loops) ? 0 : loops);
    }
    return UNDEF;
}
NATIVE(snd_stop) { (void)F; audio_sound_stop(self, ARG(0)); return UNDEF; }
NATIVE(snd_set_volume) {
    (void)F;
    float v = rt_tonum(ARG(0));
    if (!isnan(v)) rt_set(audio_transform(self), A_("vol"), vnum(v));
    return UNDEF;
}
NATIVE(snd_get_volume) { UNUSED; return get(audio_transform(self), "vol"); }
NATIVE(snd_set_pan) {
    (void)F;
    float v = rt_tonum(ARG(0));
    if (!isnan(v)) rt_set(audio_transform(self), A_("pan"), vnum(v));
    return UNDEF;
}
NATIVE(snd_get_pan) { UNUSED; return get(audio_transform(self), "pan"); }
NATIVE(snd_get_transform) {
    UNUSED;
    Obj *o = new_obj();
    set(o, "ll", vint(100)); set(o, "lr", vint(0)); set(o, "rr", vint(100)); set(o, "rl", vint(0));
    return vobj(o);
}
NATIVE(snd_one) { UNUSED; return vint(1); }
static Str *k_position;
static V snd_get_hook(Obj *o, Str *k, int *found) {
    if (k != k_position) return UNDEF;
    *found = 1;
    return audio_sound_position(vobj(o));
}
static const HostHooks sound_hooks = {snd_get_hook, NULL, NULL, NULL};
NATIVE(snd_ctor_hooked) {
    if (self.tag == V_OBJ) self.o->hooks = &sound_hooks;
    return snd_ctor(self, argc, argv, F);
}

/* ================= Point / Rectangle / Matrix ================= */
static V num_or0(V v) { return rt_truthy(v) ? v : vint(0); }
NATIVE(p_ctor) { (void)F; rt_set(self, A_("x"), num_or0(ARG(0))); rt_set(self, A_("y"), num_or0(ARG(1))); return UNDEF; }
NATIVE(r_ctor) {
    (void)F;
    rt_set(self, A_("x"), num_or0(ARG(0)));
    rt_set(self, A_("y"), num_or0(ARG(1)));
    rt_set(self, A_("width"), num_or0(ARG(2)));
    rt_set(self, A_("height"), num_or0(ARG(3)));
    return UNDEF;
}
static V rectangle_class;
V js_rectangle_new(float x, float y, float w, float h) {
    V a[5] = {rectangle_class, vnum(x), vnum(y), vnum(w), vnum(h)};
    return js_new(5, a);
}
static float plus0(V v) { float f = rt_tonum(v); return isnan(f) ? 0 : f; }
static const char *const mkeys[6] = {"a", "b", "c", "d", "tx", "ty"};
static void m_load(V self, float m[6]) { for (int k = 0; k < 6; k++) m[k] = rt_tonum(get(self, mkeys[k])); }
static void m_store(V self, const float m[6]) { for (int k = 0; k < 6; k++) rt_set(self, A_(mkeys[k]), vnum(m[k])); }
NATIVE(mx_ctor) {
    (void)F;
    float m[6] = {ARG(0).tag == V_UNDEF ? 1 : rt_tonum(ARG(0)), plus0(ARG(1)), plus0(ARG(2)),
                  ARG(3).tag == V_UNDEF ? 1 : rt_tonum(ARG(3)), plus0(ARG(4)), plus0(ARG(5))};
    m_store(self, m);
    return UNDEF;
}
NATIVE(mx_identity) { UNUSED; float m[6] = {1, 0, 0, 1, 0, 0}; m_store(self, m); return UNDEF; }
NATIVE(mx_translate) {
    (void)F;
    rt_set(self, A_("tx"), vnum(rt_tonum(get(self, "tx")) + plus0(ARG(0))));
    rt_set(self, A_("ty"), vnum(rt_tonum(get(self, "ty")) + plus0(ARG(1))));
    return UNDEF;
}
NATIVE(mx_scale) {
    (void)F;
    float m[6], sx = rt_tonum(ARG(0)), sy = rt_tonum(ARG(1));
    m_load(self, m);
    m[0] *= sx; m[1] *= sy; m[2] *= sx; m[3] *= sy; m[4] *= sx; m[5] *= sy;
    m_store(self, m);
    return UNDEF;
}
NATIVE(mx_rotate) {
    (void)F;
    float m[6], q = rt_tonum(ARG(0)), c = cosf(q), s = sinf(q);
    m_load(self, m);
    float a = m[0], b = m[1], cc = m[2], d = m[3], tx = m[4], ty = m[5];
    m[0] = a * c - b * s; m[1] = a * s + b * c;
    m[2] = cc * c - d * s; m[3] = cc * s + d * c;
    m[4] = tx * c - ty * s; m[5] = tx * s + ty * c;
    m_store(self, m);
    return UNDEF;
}
NATIVE(mx_concat) {
    (void)F;
    float m[6], n[6];
    m_load(self, m);
    m_load(ARG(0), n);
    float a = m[0], b = m[1], c = m[2], d = m[3], tx = m[4], ty = m[5];
    m[0] = a * n[0] + b * n[2]; m[1] = a * n[1] + b * n[3];
    m[2] = c * n[0] + d * n[2]; m[3] = c * n[1] + d * n[3];
    m[4] = tx * n[0] + ty * n[2] + n[4]; m[5] = tx * n[1] + ty * n[3] + n[5];
    m_store(self, m);
    return UNDEF;
}
NATIVE(mx_create_box) {
    (void)F;
    mx_identity(self, 0, NULL, NULL);
    V s[2] = {ARG(0), ARG(1)};
    mx_scale(self, 2, s, NULL);
    V q = vnum(plus0(ARG(2)));
    mx_rotate(self, 1, &q, NULL);
    V t[2] = {ARG(3), ARG(4)};
    mx_translate(self, 2, t, NULL);
    return UNDEF;
}
static V matrix_class;
NATIVE(mx_clone) {
    UNUSED;
    V a[7] = {matrix_class};
    for (int k = 0; k < 6; k++) a[k + 1] = get(self, mkeys[k]);
    return js_new(7, a);
}

/* Stub: a class whose instances keep their arguments ($new(GlowFilter, ...)) */
NATIVE(stub_ctor) {
    (void)F;
    Obj *a = rt_array_new((uint32_t)argc);
    for (int i = 0; i < argc; i++) a->elems[i] = argv[i];
    rt_set(self, A_("args"), vobj(a));
    return UNDEF;
}

/* ================= SharedObject ================= */
static Obj *shared_objects;   /* name -> object */
NATIVE(so_flush) { UNUSED; save_write(self); return vbool(1); }
NATIVE(so_clear) { UNUSED; rt_set(self, A_("data"), vobj(new_obj())); save_write(self); return UNDEF; }
NATIVE(so_get_size) { UNUSED; return vint(1); }
static Obj *so_proto;
NATIVE(so_get_local) {
    UNUSED;
    Str *name = rt_intern(rt_tostr(ARG(0)));
    Prop *p = rt_own(shared_objects, name);
    if (p) return p->v;
    Obj *so = rt_obj_new(so_proto);
    rt_set(vobj(so), A_("data"), vobj(new_obj()));
    rt_set(vobj(so), A_("$name"), vstr(name));
    save_load(vobj(so));
    rt_own_set(shared_objects, name, vobj(so));
    return vobj(so);
}

/* ================= intervals ================= */
typedef struct { int id; V fn, self, args; float ms, next; int once; } Interval;
static Interval *ivs;
static int n_ivs, cap_ivs, next_iv = 1;
static void iv_mark(void) {
    for (int i = 0; i < n_ivs; i++) { rt_gc_mark_value(ivs[i].fn); rt_gc_mark_value(ivs[i].self); rt_gc_mark_value(ivs[i].args); }
}
static int iv_add(V fn, V self, float ms, int argc, const V *argv, int once) {
    if (n_ivs == cap_ivs) { cap_ivs = cap_ivs ? cap_ivs * 2 : 16; ivs = realloc(ivs, sizeof(Interval) * (size_t)cap_ivs); }
    Obj *args = rt_array_new((uint32_t)(argc > 0 ? argc : 0));
    for (int i = 0; i < argc; i++) args->elems[i] = argv[i];
    float now = floorf(player_clock);
    ivs[n_ivs] = (Interval){next_iv, fn, self, vobj(args), once ? (isnan(ms) || ms == 0 ? 1 : ms) : fmaxf(1, isnan(ms) || ms == 0 ? 1 : ms), now + ms, once};
    n_ivs++;
    return next_iv++;
}
static int is_fn(V v) { return v.tag == V_OBJ && v.o->kind == O_FUNC; }
NATIVE(g_set_interval) {
    (void)self; (void)F;
    V a = ARG(0), b = ARG(1);
    if (is_fn(a)) return vint(iv_add(a, VNULL, rt_tonum(b), argc - 2, argv + 2, 0));
    if (rt_truthy(a)) {
        V f = rt_get(a, rt_index_key(b));
        if (is_fn(f)) return vint(iv_add(f, a, rt_tonum(ARG(2)), argc - 3, argv + 3, 0));
    }
    return vint(0);
}
NATIVE(g_set_timeout) {
    (void)self; (void)F;
    if (!is_fn(ARG(0))) return vint(0);
    return vint(iv_add(ARG(0), VNULL, rt_tonum(ARG(1)), argc - 2, argv + 2, 1));
}
NATIVE(g_clear_interval) {
    UNUSED;
    float id = rt_tonum(ARG(0));
    for (int i = 0; i < n_ivs; i++)
        if ((float)ivs[i].id == id) {
            memmove(ivs + i, ivs + i + 1, sizeof(Interval) * (size_t)(n_ivs - i - 1));
            n_ivs--;
            return vbool(1);
        }
    return vbool(0);
}

/* $tickIntervals: a snapshot of the intervals, each run in its own try like the JS */
void intervals_tick(void) {
    if (!n_ivs) return;
    float now = floorf(player_clock);
    int n = n_ivs;
    Interval *snap = malloc(sizeof(Interval) * (size_t)n);
    memcpy(snap, ivs, sizeof(Interval) * (size_t)n);
    for (int i = 0; i < n; i++) {
        int live = -1;
        for (int j = 0; j < n_ivs; j++) if (ivs[j].id == snap[i].id) live = j;
        if (live < 0) continue;   /* cleared by an earlier callback */
        Interval *iv = &ivs[live];
        if (now >= iv->next) {
            iv->next = now + iv->ms;
            Interval run = *iv;
            if (iv->once) {
                memmove(ivs + live, ivs + live + 1, sizeof(Interval) * (size_t)(n_ivs - live - 1));
                n_ivs--;
            }
            JsTry t;
            t.prev = js_try_top;
            js_try_top = &t;
            js_loop_reset();
            if (!setjmp(t.jb)) js_call(run.fn, run.self, (int)run.args.o->len, run.args.o->elems);
            else report_error("interval", -1, 0, t.msg);
            js_try_top = t.prev;
        }
    }
    free(snap);
}

/* ================= com / mx: any property is the same object ================= */
static V com_v;
static V com_get(Obj *o, Str *k, int *found) { (void)o; (void)k; *found = 1; return com_v; }
static const HostHooks com_hooks = {com_get, NULL, NULL, NULL};

/* ================= setup ================= */
static void def(Obj *o, const char *name, NativeFn fn) { js_def(o, name, fn); }

/* ================= Date (the game reads the clock for its save statistics) ================= */
typedef struct { double ms; } DateBox;
static void date_free(Obj *o) { free(o->host); o->host = NULL; }
static const HostHooks date_hooks = {NULL, NULL, NULL, date_free};
__attribute__((weak)) double cf2_wall_ms(void) { return (double)time(NULL) * 1000.0; }
static double date_ms(V self) { return self.tag == V_OBJ && self.o->hooks == &date_hooks ? ((DateBox *)self.o->host)->ms : NAN; }
NATIVE(d_ctor) {
    UNUSED;
    if (self.tag != V_OBJ) return UNDEF;
    DateBox *b = malloc(sizeof *b);
    b->ms = cf2_wall_ms();
    self.o->host = b;
    self.o->hooks = &date_hooks;
    return UNDEF;
}
static struct tm date_tm(V self) {
    time_t t = (time_t)(date_ms(self) / 1000.0);
    struct tm r;
    localtime_r(&t, &r);
    return r;
}
NATIVE(d_get_time) { UNUSED; return vnum((num)date_ms(self)); }
NATIVE(d_full_year) { UNUSED; return vint(date_tm(self).tm_year + 1900); }
NATIVE(d_month) { UNUSED; return vint(date_tm(self).tm_mon); }
NATIVE(d_date) { UNUSED; return vint(date_tm(self).tm_mday); }
NATIVE(d_day) { UNUSED; return vint(date_tm(self).tm_wday); }
NATIVE(d_hours) { UNUSED; return vint(date_tm(self).tm_hour); }
NATIVE(d_minutes) { UNUSED; return vint(date_tm(self).tm_min); }
NATIVE(d_seconds) { UNUSED; return vint(date_tm(self).tm_sec); }
NATIVE(d_ms) { UNUSED; return vint((int32_t)fmod(date_ms(self), 1000.0)); }
NATIVE(d_to_json) {
    UNUSED;
    struct tm t;
    time_t s = (time_t)(date_ms(self) / 1000.0);
    gmtime_r(&s, &t);
    char b[40];
    snprintf(b, sizeof b, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min,
             t.tm_sec, (int)fmod(date_ms(self), 1000.0));
    return vstr(rt_atomz(b));
}
static Obj *date_class_new(void) {
    Obj *p;
    V c = class_new("Date", d_ctor, &p);
    def(p, "getTime", d_get_time); def(p, "valueOf", d_get_time); def(p, "getFullYear", d_full_year);
    def(p, "getMonth", d_month); def(p, "getDate", d_date); def(p, "getDay", d_day); def(p, "getHours", d_hours);
    def(p, "getMinutes", d_minutes); def(p, "getSeconds", d_seconds); def(p, "getMilliseconds", d_ms);
    def(p, "toJSON", d_to_json);
    return c.o;
}
static V G_v, GL_v;

static Obj *obj_with(const char *const *names, const NativeFn *fns, int n) {
    Obj *o = new_obj();
    for (int i = 0; i < n; i++) def(o, names[i], fns[i]);
    return o;
}

void globals_init(void) {
    /* built-in prototypes */
    Obj *ap = rt_array_proto, *sp = rt_string_proto, *np = rt_number_proto, *op = rt_object_proto, *fp = rt_function_proto;
    def(ap, "push", a_push); def(ap, "pop", a_pop); def(ap, "shift", a_shift); def(ap, "unshift", a_unshift);
    def(ap, "join", a_join); def(ap, "toString", a_to_string); def(ap, "indexOf", a_index_of); def(ap, "reverse", a_reverse);
    def(ap, "slice", a_slice); def(ap, "splice", a_splice); def(ap, "concat", a_concat); def(ap, "sort", a_sort);
    def(ap, "sortOn", a_sort_on);
    def(sp, "charAt", s_char_at); def(sp, "charCodeAt", s_char_code_at); def(sp, "substr", s_substr);
    def(sp, "substring", s_substring); def(sp, "slice", s_slice); def(sp, "toUpperCase", s_upper);
    def(sp, "toLowerCase", s_lower); def(sp, "indexOf", s_index_of); def(sp, "lastIndexOf", s_last_index_of);
    def(sp, "split", s_split); def(sp, "toString", s_to_string); def(sp, "valueOf", s_to_string); def(sp, "concat", s_concat);
    def(np, "toString", n_to_string);
    def(op, "toString", o_to_string); def(op, "hasOwnProperty", o_has_own);
    def(fp, "call", f_call); def(fp, "apply", f_apply);

    Obj *G = new_obj();
    G_v = vobj(G);
    rt_root(&G_v);
    Obj *GL = new_obj();
    GL_v = vobj(GL);
    rt_root(&GL_v);
    set(G, "$global", GL_v);
    set(G, "Math", vobj(js_math_new()));
    V arr = class_new("Array", g_array, NULL);
    rt_own_set(arr.o, A_("prototype"), vobj(ap));
    set(arr.o, "CASEINSENSITIVE", vint(SO_CASEINSENSITIVE));
    set(arr.o, "DESCENDING", vint(SO_DESCENDING));
    set(arr.o, "UNIQUESORT", vint(SO_UNIQUESORT));
    set(arr.o, "RETURNINDEXEDARRAY", vint(SO_RETURNINDEXEDARRAY));
    set(arr.o, "NUMERIC", vint(SO_NUMERIC));
    set(G, "Array", arr);
    V objc = class_new("Object", g_object, NULL);
    rt_own_set(objc.o, A_("prototype"), vobj(op));
    set(G, "Object", objc);
    V numc = class_new("Number", g_number, NULL);
    rt_own_set(numc.o, A_("prototype"), vobj(np));
    set(G, "Number", numc);
    V strc = class_new("String", g_string, NULL);
    rt_own_set(strc.o, A_("prototype"), vobj(sp));
    set(G, "String", strc);
    set(G, "Boolean", class_new("Boolean", g_boolean, NULL));
    set(G, "Date", vobj(date_class_new()));
    set(G, "Function", class_new("Function", g_nop, NULL));
    set(G, "Error", class_new("Error", stub_ctor, NULL));
    def(G, "parseInt", g_parse_int); def(G, "parseFloat", g_parse_float); def(G, "isNaN", g_is_nan);
    def(G, "isFinite", g_is_finite); def(G, "escape", g_escape); def(G, "unescape", g_unescape);
    def(G, "random", g_random); def(G, "int", g_int); def(G, "trace", g_trace); def(G, "getTimer", g_get_timer);

    Obj *key = new_obj();
    static const char *const kn[] = {"BACKSPACE", "CAPSLOCK", "CONTROL", "DELETEKEY", "DOWN", "END", "ENTER", "ESCAPE", "HOME", "INSERT",
                                     "LEFT", "PGDN", "PGUP", "RIGHT", "SHIFT", "SPACE", "TAB", "UP"};
    static const int kc[] = {8, 20, 17, 46, 40, 35, 13, 27, 36, 45, 37, 34, 33, 39, 16, 32, 9, 38};
    for (int i = 0; i < 18; i++) set(key, kn[i], vint(kc[i]));
    def(key, "isDown", k_is_down); def(key, "getCode", k_get_code); def(key, "getAscii", k_get_ascii);
    def(key, "playerCode", k_player_code); def(key, "multitapPlayers", k_multitap_players);
    def(key, "isToggled", g_false); def(key, "addListener", k_add); def(key, "removeListener", k_remove);
    set(G, "Key", vobj(key));
    static const char *const mn[] = {"hide", "show", "addListener", "removeListener"};
    static const NativeFn mf[] = {m_hide, m_show, m_add, m_remove};
    set(G, "Mouse", vobj(obj_with(mn, mf, 4)));
    Obj *stage = new_obj();
    set(stage, "width", vint(800)); set(stage, "height", vint(600)); set(stage, "scaleMode", vstr(A_("noScale")));
    set(stage, "align", vstr(A_(""))); set(stage, "showMenu", vbool(0));
    def(stage, "addListener", g_nop); def(stage, "removeListener", g_nop);
    set(G, "Stage", vobj(stage));

    Obj *sndp;
    V snd = class_new("Sound", snd_ctor_hooked, &sndp);
    k_position = A_("position");
    def(sndp, "attachSound", snd_attach); def(sndp, "start", snd_start); def(sndp, "stop", snd_stop);
    def(sndp, "setVolume", snd_set_volume); def(sndp, "getVolume", snd_get_volume); def(sndp, "setPan", snd_set_pan);
    def(sndp, "getPan", snd_get_pan); def(sndp, "setTransform", g_nop); def(sndp, "getTransform", snd_get_transform);
    def(sndp, "loadSound", g_nop); def(sndp, "getBytesLoaded", snd_one); def(sndp, "getBytesTotal", snd_one);
    set(G, "Sound", snd);
    Obj *colp;
    V col = class_new("Color", c_ctor, &colp);
    def(colp, "setRGB", c_set_rgb); def(colp, "getRGB", c_get_rgb); def(colp, "setTransform", c_set_transform);
    def(colp, "getTransform", c_get_transform);
    set(G, "Color", col);

    shared_objects = new_obj();
    rt_pin(shared_objects);
    so_proto = new_obj();
    rt_pin(so_proto);
    def(so_proto, "flush", so_flush); def(so_proto, "clear", so_clear); def(so_proto, "getSize", so_get_size);
    def(so_proto, "setFps", g_nop);
    Obj *so = new_obj();
    def(so, "getLocal", so_get_local);
    set(G, "SharedObject", vobj(so));

    Obj *sys = new_obj(), *caps = new_obj(), *sec = new_obj();
    set(caps, "version", vstr(A_("PS2 8,0,0,0"))); set(caps, "os", vstr(A_("PlayStation 2")));
    set(caps, "playerType", vstr(A_("StandAlone"))); set(caps, "screenResolutionX", vint(640)); set(caps, "screenResolutionY", vint(448));
    def(sec, "allowDomain", g_nop); def(sec, "allowInsecureDomain", g_nop);
    set(sys, "capabilities", vobj(caps)); set(sys, "security", vobj(sec)); set(sys, "useCodepage", vbool(0));
    def(sys, "showSettings", g_nop);
    set(G, "System", vobj(sys));
    static const char *const seln[] = {"setFocus", "getFocus", "setSelection", "getBeginIndex", "getEndIndex", "addListener"};
    static const NativeFn self_[] = {g_true, g_null, g_nop, g_zero, g_zero, g_nop};
    set(G, "Selection", vobj(obj_with(seln, self_, 6)));
    V stub = class_new("Stub", stub_ctor, NULL);
    set(G, "TextField", stub); set(G, "TextFormat", stub); set(G, "XML", stub); set(G, "ContextMenuItem", stub);
    set(G, "MovieClip", movieclip_class); set(G, "Button", movieclip_class);
    Obj *lvp;
    V lv = class_new("LoadVars", g_nop, &lvp);
    def(lvp, "load", g_false); def(lvp, "send", g_nop); def(lvp, "sendAndLoad", g_nop); def(lvp, "decode", g_nop);
    set(G, "LoadVars", lv);
    Obj *cmp;
    V cm = class_new("ContextMenu", g_nop, &cmp);
    def(cmp, "hideBuiltInItems", g_nop);
    set(G, "ContextMenu", cm);

    Obj *flash = new_obj(), *filters = new_obj(), *display = new_obj(), *geom = new_obj(), *ext = new_obj(), *net = new_obj(), *ei = new_obj();
    static const char *const fn_[] = {"GlowFilter", "BlurFilter", "DropShadowFilter", "BevelFilter", "ColorMatrixFilter",
                                      "DisplacementMapFilter", "ConvolutionFilter", "GradientGlowFilter", "GradientBevelFilter"};
    for (int i = 0; i < 9; i++) set(filters, fn_[i], stub);
    set(display, "BitmapData", bitmapdata_class);
    set(geom, "Point", class_new("Point", p_ctor, NULL));
    rectangle_class = class_new("Rectangle", r_ctor, NULL);
    rt_root(&rectangle_class);
    set(geom, "Rectangle", rectangle_class);
    Obj *mxp;
    matrix_class = class_new("Matrix", mx_ctor, &mxp);
    rt_root(&matrix_class);
    def(mxp, "identity", mx_identity); def(mxp, "translate", mx_translate); def(mxp, "scale", mx_scale);
    def(mxp, "rotate", mx_rotate); def(mxp, "concat", mx_concat); def(mxp, "createBox", mx_create_box); def(mxp, "clone", mx_clone);
    set(geom, "Matrix", matrix_class);
    set(geom, "ColorTransform", stub); set(geom, "Transform", stub);
    filters_init(filters, geom);   /* Glow/Blur/DropShadow/DisplacementMap filters, ColorTransform, Transform */
    set(ei, "available", vbool(0)); def(ei, "call", g_nop); def(ei, "addCallback", g_nop);
    set(ext, "ExternalInterface", vobj(ei));
    set(net, "FileReference", stub);
    set(flash, "filters", vobj(filters)); set(flash, "display", vobj(display)); set(flash, "geom", vobj(geom));
    set(flash, "external", vobj(ext)); set(flash, "net", vobj(net));
    set(G, "flash", vobj(flash));
    Obj *com = new_obj();
    com->kind = O_HOST;
    com->hooks = &com_hooks;
    com_v = vobj(com);
    rt_root(&com_v);
    set(G, "com", com_v); set(G, "mx", com_v);

    def(G, "setInterval", g_set_interval); def(G, "setTimeout", g_set_timeout);
    def(G, "clearInterval", g_clear_interval); def(G, "clearTimeout", g_clear_interval);
    gc_add_mark(iv_mark);
    static const char *const nops[] = {"getURL", "fscommand", "loadMovie", "loadMovieNum", "unloadMovieNum", "updateAfterEvent",
                                       "toggleHighQuality", "ASSetPropFlags", "call", "nextScene", "prevScene", "print"};
    for (int i = 0; i < 12; i++) def(G, nops[i], g_nop);
    def(G, "stopAllSounds", g_stop_all); def(G, "removeMovieClip", g_remove_movie); def(G, "unloadMovie", g_unload_movie);
    def(G, "duplicateMovieClip", g_duplicate); def(G, "startDrag", g_start_drag); def(G, "stopDrag", g_stop_drag);
    def(G, "getProperty", g_get_property); def(G, "setProperty", g_set_property); def(G, "targetPath", g_target_path);
    def(G, "chr", g_chr); def(G, "mbchr", g_chr); def(G, "ord", g_ord); def(G, "mbord", g_ord); def(G, "length", g_length);
    def(G, "substring", g_substring); def(G, "mbsubstring", g_substring); def(G, "getVersion", g_get_version);
    def(G, "$eval", g_dollar_eval); def(G, "eval", g_eval); def(G, "set", g_set); def(G, "numberToString", g_number_to_string);

    js_G = G_v;
    js_GL = GL_v;
    player.G = G_v;
}
