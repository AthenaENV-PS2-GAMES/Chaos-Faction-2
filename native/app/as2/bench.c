/* Driver of tests/bench_phys.js compiled by tools/js2c.mjs (native/app/gen/bench_gen.c): same globals as the
   QuickJS run (tests/bench_phys_qjs.js). Returns 0 when the linked program is not the benchmark. */
#include <stdio.h>
#include "js.h"

void js_runtime_init(void) {
    static int done;
    if (done) return;
    done = 1;
    rt_object_proto = rt_obj_new(NULL);
    rt_array_proto = rt_obj_new(rt_object_proto);
    rt_function_proto = rt_obj_new(rt_object_proto);
    rt_string_proto = rt_obj_new(rt_object_proto);
    rt_number_proto = rt_obj_new(rt_object_proto);
    rt_bool_proto = rt_obj_new(rt_object_proto);
    js_init();
}

int js_bench_phys_setup(V *T) {
    NativeFn f = js_lookup(js_table_f, "bench:1", NULL);
    if (!f) return 0;
    js_runtime_init();
    Obj *G = rt_obj_new(rt_object_proto);
    rt_own_set(G, rt_atomz("Math"), vobj(js_math_new()));
    js_G = vobj(G);
    js_R = vobj(rt_obj_new(rt_object_proto));
    *T = vobj(rt_obj_new(rt_object_proto));
    rt_root(T);
    f(UNDEF, 1, T, NULL);
    rt_call_method(*T, rt_atomz("world"), 0, NULL);
    return 1;
}

V js_bench_phys_run(V T, int n) {
    V a = vint(n);
    return rt_call_method(T, rt_atomz("run"), 1, &a);
}

/* Cost of runtime primitives on the target (ns per operation), to see where compiled code spends its time. */
#include <stdlib.h>
#include <time.h>
static volatile V sink;
static double now_us(void) { return (double)clock() * 1e6 / CLOCKS_PER_SEC; }
#define PRIM(label, n, body) do { double t0_ = now_us(); for (int i_ = 0; i_ < (n); i_++) { body; } \
    printf("CF2_PRIM %-26s %8.0f ns\n", label, (now_us() - t0_) * 1000.0 / (n)); } while (0)

static V nop_fn(V self, int argc, const V *argv, Obj *F) { (void)self; (void)argc; (void)argv; (void)F; return UNDEF; }

void js_bench_prims(void) {
    js_runtime_init();
    Obj *o = rt_obj_new(rt_object_proto);
    V ov = vobj(o);
    Str *kx = rt_atomz("x"), *kvx = rt_atomz("vx"), *kf = rt_atomz("f");
    for (int i = 0; i < 12; i++) { char b[8]; snprintf(b, sizeof b, "p%d", i); rt_own_set(o, rt_atomz(b), vint(i)); }
    rt_set(ov, kx, vint(0));
    rt_set(ov, kvx, vnum(3.5));
    V fn = vobj(rt_func_new(nop_fn, NULL, 0));
    const int N = 20000;
    PRIM("empty loop", N, sink = vint(i_));
    PRIM("rt_get own (int)", N, sink = rt_get(ov, kx));
    PRIM("rt_set own", N, rt_set(ov, kx, vint(i_)));
    PRIM("rt_get miss (proto walk)", N, sink = rt_get(ov, kf));
    PRIM("vnum(float)", N, sink = vnum(i_ * 0.5f));
    PRIM("rt_add int", N, sink = rt_add(vint(i_), vint(1)));
    PRIM("rt_mul float", N, sink = rt_mul(vnum(3.5f), vnum(0.99f)));
    PRIM("rt_tonum(int)", N, { num d = rt_tonum(vint(i_)); sink.d = d; });
    PRIM("rt_loose_eq undef", N, sink = vbool(rt_loose_eq(UNDEF, vint(i_))));
    PRIM("rt_lt int", N, sink = vbool(rt_lt(vint(i_), vint(5))));
    PRIM("js_call native", N, sink = js_call(fn, UNDEF, 0, NULL));
    PRIM("concat \"f\"+i", N / 4, sink = rt_add(vstr(kf), vint(i_ & 15)));
    PRIM("concat+intern+get", N / 4, sink = rt_get(ov, rt_index_key(rt_add(vstr(kf), vint(i_ & 15)))));
    PRIM("calloc(48)+free", N / 4, free(calloc(1, 48)));
    PRIM("double mul raw", N, { volatile double d = i_ * 0.99; (void)d; });
    PRIM("float mul raw", N, { volatile float d = i_ * 0.99f; (void)d; });
    PRIM("double cmp raw", N, { volatile int c = (i_ * 0.5) >= 3.0; (void)c; });
    rt_gc();
}
