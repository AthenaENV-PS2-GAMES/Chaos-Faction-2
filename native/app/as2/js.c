/* Glue for compiled game code (js.h): exceptions, globals, the $new/$wo/$keys/$del helpers of game/as2rt.js. */
#include "js.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

V js_G, js_GL, js_R, js_CF2AS, js_global;
JsTry *js_try_top;
unsigned js_loop_budget = 50000000u;
static unsigned loop_count;

void js_throw(const char *msg) {
    if (!js_try_top) {
        printf("CF2_FATAL uncaught %s\n", msg);
        abort();
    }
    js_try_top->msg = msg;
    longjmp(js_try_top->jb, 1);
}

void js_loop_check(void) {
    if (++loop_count > js_loop_budget) {
        loop_count = 0;
        js_throw("script loop limit");
    }
}

void js_loop_reset(void) { loop_count = 0; }

V js_gget(Str *k) {
    Prop *p = rt_own(js_global.o, k);
    if (!p) js_throw("ReferenceError: implicit global read before assignment");
    return p->v;
}

V js_gset(Str *k, V v) {
    rt_own_set(js_global.o, k, v);
    return v;
}

/* $wo(x): `with` scope object; non-objects get an empty object that ignores writes (Object.freeze, sloppy mode). */
static int frozen_set(Obj *o, Str *k, V v) {
    (void)o; (void)k; (void)v;
    return 1;
}
static const HostHooks frozen_hooks = {NULL, frozen_set, NULL, NULL};
static V empty_obj;

V js_wo(int argc, const V *argv) {
    V x = argc > 0 ? argv[0] : UNDEF;
    if (x.tag == V_OBJ) return x;
    if (empty_obj.tag != V_OBJ) {
        Obj *o = rt_obj_new(NULL);
        o->kind = O_HOST;
        o->hooks = &frozen_hooks;
        empty_obj = vobj(o);
        rt_root(&empty_obj);
    }
    return empty_obj;
}

/* $keys(o): the for-in keys of an object, without '$' internals and _parent, in reverse order (AS2 enumeration). */
V js_keys(int argc, const V *argv) {
    V o = argc > 0 ? argv[0] : UNDEF;
    if (o.tag != V_OBJ || o.o->kind == O_FUNC) return vobj(rt_array_new(0));
    static Str *k_parent;
    if (!k_parent) k_parent = rt_atomz("_parent");
    Obj *k = rt_keys(o);
    Obj *r = rt_array_new(0);
    uint32_t n = 0;
    for (uint32_t i = k->len; i-- > 0;) {
        if (k->elems[i].s == k_parent) continue;
        rt_set_v(vobj(r), vint((int32_t)n++), k->elems[i]);
    }
    return vobj(r);
}

/* $del(o, k); MovieClip onEnterFrame is handled by the clip runtime's hooks. */
JsDelHook js_del_hook;

V js_del(int argc, const V *argv) {
    V o = argc > 0 ? argv[0] : UNDEF;
    if (is_nullish(o)) return vbool(0);
    Str *k = rt_index_key(argc > 1 ? argv[1] : UNDEF);
    if (js_del_hook && o.tag == V_OBJ && js_del_hook(o.o, k)) return vbool(1);
    return vbool(rt_delete(o, k));
}

/* $new(C, ...args): undefined for non-functions; otherwise an object inheriting C.prototype, returned unless the
   constructor returns an object. */
V js_new(int argc, const V *argv) {
    V C = argc > 0 ? argv[0] : UNDEF;
    if (C.tag != V_OBJ || C.o->kind != O_FUNC) return UNDEF;
    static Str *k_proto;
    if (!k_proto) k_proto = rt_atomz("prototype");
    V p = rt_get(C, k_proto);
    Obj *o = rt_obj_new(p.tag == V_OBJ ? p.o : rt_object_proto);
    V self = vobj(o);
    V r = js_call(C, self, argc - 1, argv + 1);
    return r.tag == V_OBJ ? r : self;
}

/* The helper identifiers used as values (never in the game, kept for completeness). */
V js_helper_new, js_helper_wo, js_helper_keys, js_helper_del;

void js_init(void) {
    js_global = vobj(rt_obj_new(rt_object_proto));
    rt_root(&js_global);
    rt_root(&js_G);
    rt_root(&js_GL);
    rt_root(&js_R);
    rt_root(&js_CF2AS);
    js_gen_init();
}

NativeFn js_lookup(const JsEntry *table, const char *key, const char *ev) {
    for (const JsEntry *e = table; e->key; e++)
        if (strcmp(e->key, key) == 0 && (!ev || (e->ev && strcmp(e->ev, ev) == 0))) return e->fn;
    return NULL;
}

Str *js_kcat_slow(KCache *c, Str *prefix, V v) {
    Str *k;
    if (v.tag == V_INT) {
        char b[96];
        if (prefix->len > sizeof(b) - 12) return rt_intern(rt_concat(prefix, rt_intstr(v.i)));
        memcpy(b, prefix->s, prefix->len);
        k = rt_atom(b, prefix->len + (size_t)rt_itoa(v.i, b + prefix->len));
        if ((uint32_t)v.i < 16) c->slot[v.i] = k;
        return k;
    }
    return rt_index_key(rt_add(vstr(prefix), v));
}
