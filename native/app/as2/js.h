/* Glue between the compiled game (native/app/gen/as2_gen.c, tools/js2c.mjs) and the value runtime (rt.h). */
#ifndef CF2_JS_H
#define CF2_JS_H
#include <setjmp.h>
#include <stdint.h>
#include "rt.h"

extern Obj *rt_string_proto, *rt_number_proto, *rt_array_proto, *rt_function_proto, *rt_object_proto, *rt_bool_proto;

/* $G (globals), $GL (_global), $R (_root), CF2AS (unused by compiled code) */
extern V js_G, js_GL, js_R, js_CF2AS;

/* as2.js runs as a sloppy-mode script (std.loadScript; "use strip" is QuickJS's debug-info directive). Implicit
   globals (assignment to an undeclared name) are properties of globalThis; reading one never assigned is a
   ReferenceError. A plain call's undefined `this` is globalThis. */
extern V js_global;
V js_gget(Str *k);
V js_gset(Str *k, V v);

/* Atoms of the generated file, filled by js_gen_init. */
extern Str *A[];
void js_gen_init(void);

typedef struct {
    const char *key;    /* "cid:frame" (f), "parent:frame:depth" (c), "cid" (b) */
    const char *ev;     /* clip/button event name (c, b) */
    NativeFn fn;
} JsEntry;
extern const JsEntry js_table_f[], js_table_c[], js_table_b[];

/* ---- exceptions: one handler per running action (js_try in the runtime that dispatches actions) ---- */
typedef struct JsTry {
    jmp_buf jb;
    struct JsTry *prev;
    const char *msg;
} JsTry;
extern JsTry *js_try_top;
void js_throw(const char *msg) __attribute__((noreturn));

static inline void js_need_base(V o) {
    if (is_nullish(o)) js_throw(o.tag == V_NULL ? "cannot read property of null" : "cannot read property of undefined");
}
static inline void js_need_obj(V o) {
    if (o.tag != V_OBJ) js_throw("operand is not an object");
}

/* A loop that runs away (AS2 scripts are written for Flash's 15 s script limit) */
void js_loop_check(void);

/* f(...) with JS semantics: TypeError when f is not a function. */
static inline V js_call(V f, V self, int argc, const V *argv) {
    if (f.tag != V_OBJ || f.o->kind != O_FUNC || !f.o->fn) js_throw("not a function");
    return f.o->fn(self, argc, argv, f.o);
}

static inline int js_le(V a, V b) { return rt_le(a, b); }

/* Heap cell of a captured variable. */
static inline Obj *js_cell(V init) {
    Obj *c = rt_array_new(1);
    c->elems[0] = init;
    return c;
}

/* Key of o["lit" + v] (about 600 sites in the game, mostly small integer suffixes: "p" + pID, "f" + i): each site keeps
   the interned keys it has built for suffixes 0..15. */
typedef struct { Str *slot[16]; } KCache;
Str *js_kcat_slow(KCache *c, Str *prefix, V v);
static inline Str *js_kcat(KCache *c, Str *prefix, V v) {
    if (v.tag == V_INT && (uint32_t)v.i < 16 && c->slot[v.i]) return c->slot[v.i];
    return js_kcat_slow(c, prefix, v);
}

/* Helpers of game/as2rt.js installGlobals */
V js_new(int argc, const V *argv);   /* $new(C, ...args) */
V js_wo(int argc, const V *argv);    /* $wo(x): x if object, else an empty frozen object */
V js_keys(int argc, const V *argv);  /* $keys(o): for-in keys reversed, '$' internals and _parent hidden */
V js_del(int argc, const V *argv);   /* $del(o, k) */
typedef int (*JsDelHook)(Obj *o, Str *k);   /* 1: handled (MovieClip onEnterFrame) */
extern JsDelHook js_del_hook;
extern V js_helper_new, js_helper_wo, js_helper_keys, js_helper_del;

void js_def(Obj *o, const char *name, NativeFn fn);
Obj *js_math_new(void);
extern uint32_t js_rng_state;
void js_init(void);                  /* after the prototypes exist */
void js_loop_reset(void);
NativeFn js_lookup(const JsEntry *table, const char *key, const char *ev);
#endif
