/*
 * Value runtime for the translated game (game/as2.js compiled to C by tools/js2c.mjs; analysis/PLANO_C.md).
 *
 * It reproduces the JavaScript semantics of the subset as2.js uses, because the fidelity reference is that same file
 * running in QuickJS/Node: ToNumber/ToString (shortest round-trip number formatting), loose and strict equality,
 * `+` concatenation, property order (integer keys ascending, then insertion order), `in`, `delete`, closures.
 *
 * Numbers: int32 when integral, otherwise single precision (`num`, float). The EE has no double-precision FPU: soft
 * double costs 1.4-7 us per operation there, which made compiled code no faster than QuickJS. AthenaEnv's QuickJS
 * (the JS build's runtime) already computes in float32 for clip properties and any operation touching one
 * (JS_CUSTOM_TAG_FLOAT32), so this is the precision the PS2 build has always had for game state.
 *
 * Builds for the EE and for the host (tests/rt/rt_test.c against Node with Math.fround).
 *
 * Memory: mark-sweep, collected only between ticks (rt_gc from the main loop), when no compiled code is on the C stack:
 * roots are the registered globals, so compiled code may keep values in plain C locals.
 */
#ifndef CF2_RT_H
#define CF2_RT_H
#include <stddef.h>
#include <math.h>
#include <string.h>
#include <stdint.h>

/* Special floats on the EE: its FPU has no Inf/NaN (exponent 255 is an ordinary number, overflow saturates to
   +-FLT_MAX, x / 0 gives +-FLT_MAX). JavaScript semantics need them (the clip setters ignore non-finite values: a
   camera division by zero must not move the world to x = 3.4e38). So the runtime keeps IEEE bit patterns for
   Inf/NaN, tests them by bits, counts a saturated FLT_MAX as infinite, and computes any operation on them in
   (soft, IEEE) double. isnan/isinf/isfinite below are these bit tests for every file using the runtime. */
static inline uint32_t rt_fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static inline int rt_fnan(float f) { uint32_t u = rt_fbits(f); return (u & 0x7f800000u) == 0x7f800000u && (u & 0x7fffffu) != 0; }
static inline int rt_finf(float f) { uint32_t u = rt_fbits(f) & 0x7fffffffu; return u == 0x7f800000u || u == 0x7f7fffffu; }
static inline int rt_ffinite(float f) { return (rt_fbits(f) & 0x7fffffffu) < 0x7f7fffffu; }
#undef isnan
#undef isinf
#undef isfinite
#define isnan(x) rt_fnan((float)(x))
#define isinf(x) rt_finf((float)(x))
#define isfinite(x) rt_ffinite((float)(x))
#include <stdint.h>

typedef enum { V_UNDEF, V_NULL, V_BOOL, V_INT, V_NUM, V_STR, V_OBJ } VTag;

typedef float num;

typedef struct Str Str;
typedef struct Obj Obj;

typedef struct {
    uint32_t tag;
    union {
        int32_t i;      /* V_INT, V_BOOL */
        num d;          /* V_NUM: never integral in int32 range (vnum canonicalizes) */
        Str *s;         /* V_STR */
        Obj *o;         /* V_OBJ */
    };
} V;

/* Strings are immutable; interned ones (atoms) compare by pointer. */
struct Str {
    uint32_t gc;        /* mark bit | interned flag */
    uint32_t hash;
    uint32_t len;
    Str *next;          /* atom table chain / heap list */
    char s[];
};

typedef struct Obj Obj;
typedef V (*NativeFn)(V self, int argc, const V *argv, Obj *fn);

/* Property: key is an atom. Integer-like keys ("0", "12") keep JS order separately (see rt_keys). */
typedef struct {
    Str *k;
    V v;
    uint32_t order;     /* insertion stamp */
} Prop;

typedef enum { O_PLAIN, O_ARRAY, O_FUNC, O_CLIP, O_HOST } OKind;

typedef struct {
    V (*get)(Obj *o, Str *k, int *found);
    int (*set)(Obj *o, Str *k, V v);        /* 1: handled */
    void (*mark)(Obj *o);                   /* values held by the host payload */
    void (*free)(Obj *o);                   /* release the host payload */
    int (*del)(Obj *o, Str *k);             /* delete o[k]: 1 handled (clip.onEnterFrame), NULL / 0: own property */
} HostHooks;

/* Builtin id of an atom (accessor names such as _x, set by the clip runtime): hooks switch on it, so ordinary
   property names cost one compare. Kept in bits 8..19 of Str.gc. */
#define STR_BID(s) (((s)->gc >> 8) & 0xfff)
static inline void rt_set_bid(Str *s, unsigned id) { s->gc = (s->gc & ~0xfff00u) | ((id & 0xfff) << 8); }

struct Obj {
    uint32_t gc;
    uint8_t kind;
    uint8_t pad[3];
    Obj *next;          /* heap list */
    Obj *proto;
    uint32_t cap, count, stamp;
    Prop *props;
    /* O_ARRAY: dense elements */
    V *elems;
    uint32_t len, ecap;
    /* O_FUNC: code, captured environment, name */
    NativeFn fn;
    V *env;
    uint32_t env_len;
    Str *name;
    /* O_CLIP / O_HOST: runtime-owned payload */
    void *host;
    const HostHooks *hooks;
};

#define UNDEF ((V){ .tag = V_UNDEF })
#define VNULL ((V){ .tag = V_NULL })
static inline V vbool(int b) { V v; v.tag = V_BOOL; v.i = b != 0; return v; }
static inline V vint(int32_t i) { V v; v.tag = V_INT; v.i = i; return v; }
V vnum(num d);                       /* canonical: integral values in int32 range become V_INT */
static inline V vstr(Str *s) { V v; v.tag = V_STR; v.s = s; return v; }
static inline V vobj(Obj *o) { V v; v.tag = V_OBJ; v.o = o; return v; }
static inline int is_nullish(V v) { return v.tag == V_UNDEF || v.tag == V_NULL; }

/* ---- strings ---- */
Str *rt_atom(const char *s, size_t n);  /* interned */
Str *rt_atomz(const char *s);
Str *rt_atom_weak(const char *s, size_t n);
Str *rt_str(const char *s, size_t n);   /* heap string (not interned) */
Str *rt_intern(Str *s);                 /* atom with the same text */
Str *rt_concat(Str *a, Str *b);
int rt_str_eq(const Str *a, const Str *b);
int rt_str_cmp(const Str *a, const Str *b);

/* ---- conversions (ECMAScript) ---- */
num rt_tonum(V v);
int32_t rt_toint32(V v);
uint32_t rt_touint32(V v);
int rt_truthy(V v);
Str *rt_tostr(V v);
Str *rt_intstr(int32_t i);              /* interned decimal text */
int rt_itoa(int32_t i, char *buf);      /* buf >= 12 bytes */
Str *rt_numstr(num d);                  /* Number.prototype.toString(): shortest digits for the float */
num rt_strnum(const Str *s);         /* ToNumber(string) */

/* ---- operators ---- */
V rt_add(V a, V b);
V rt_sub(V a, V b);
V rt_mul(V a, V b);
V rt_div(V a, V b);
V rt_mod(V a, V b);
V rt_neg(V a);
int rt_lt(V a, V b);                    /* a < b (false when undefined/NaN) */
int rt_le(V a, V b);
int rt_loose_eq(V a, V b);
int rt_strict_eq(V a, V b);
Str *rt_typeof(V v);

/* ---- objects ---- */
Obj *rt_obj_new(Obj *proto);
Obj *rt_array_new(uint32_t len);
Str *rt_array_join(Obj *a, Str *sep);
Obj *rt_func_new(NativeFn fn, Str *name, uint32_t env_len);
V rt_get(V o, Str *k);                  /* o[k]; undefined for nullish/primitives without the property */
V rt_get_v(V o, V key);
void rt_set(V o, Str *k, V v);          /* null-safe: nullish o is a no-op */
void rt_set_v(V o, V key, V v);
int rt_has(V o, Str *k);                /* k in o (own or proto) */
int rt_delete(V o, Str *k);
Obj *rt_keys(V o);                      /* array of for-in keys, JS order, runtime internals hidden */
Obj *rt_keys_all(V o);                  /* Object.keys: the same without hiding '$' names */
V rt_call(V f, V self, int argc, const V *argv);
V rt_call_method(V o, Str *k, int argc, const V *argv);  /* o?.k?.(...) */
Str *rt_index_key(V key);               /* property key of a value (ints -> "12") */

/* Own property lookup without prototypes or hooks: NULL when absent. */
Prop *rt_own(Obj *o, Str *k);
void rt_own_set(Obj *o, Str *k, V v);

/* ---- gc ---- */
void rt_root(V *slot);                  /* a global slot scanned by every collection */
void rt_pin(Obj *o);                    /* an object that lives forever (library tables) */
void rt_gc(void);                       /* only between ticks */
extern int rt_gc_requested;             /* set by the out-of-memory relief: collect at the end of this tick */
void rt_reserve_refill(void);           /* (re)allocate the emergency reserve (boot and after each GC) */
void rt_gc_mark_value(V v);             /* for host payloads */
extern void (*rt_gc_mark_hook)(void);   /* host roots (display list, queues) */
size_t rt_heap_bytes(void);

/* ---- errors ---- */
void rt_error(const char *where, const char *msg);
#endif
