/* Built-in objects for compiled game code ($G.Math, ...): JavaScript semantics, as in QuickJS. */
#include <math.h>
#include "js.h"

static num arg(int argc, const V *argv, int i) { return i < argc ? rt_tonum(argv[i]) : (num)NAN; }

#define M1(name, expr) static V m_##name(V self, int argc, const V *argv, Obj *F) { (void)self; (void)F; num x = arg(argc, argv, 0); return vnum(expr); }
M1(abs, fabsf(x))
M1(ceil, ceilf(x))
M1(floor, floorf(x))
M1(sin, sinf(x))
M1(cos, cosf(x))
M1(tan, tanf(x))
M1(sqrt, sqrtf(x))
M1(asin, asinf(x))
M1(acos, acosf(x))
M1(atan, atanf(x))
M1(exp, expf(x))
M1(log, logf(x))

/* Math.round: floor(x + 0.5), keeping -0 for -0.5 <= x < 0 */
static V m_round(V self, int argc, const V *argv, Obj *F) {
    (void)self; (void)F;
    num x = arg(argc, argv, 0);
    if (!isfinite(x) || x == truncf(x)) return vnum(x);
    if (x < 0 && x >= -0.5f) return vnum(-0.0f);
    return vnum(floorf(x + 0.5f));
}
static V m_atan2(V self, int argc, const V *argv, Obj *F) { (void)self; (void)F; return vnum(atan2f(arg(argc, argv, 0), arg(argc, argv, 1))); }
static V m_pow(V self, int argc, const V *argv, Obj *F) {
    (void)self; (void)F;
    num b = arg(argc, argv, 0), e = arg(argc, argv, 1);
    if (isnan(e) || ((b == 1 || b == -1) && isinf(e))) return vnum(NAN);
    return vnum(powf(b, e));
}
static V minmax(int argc, const V *argv, int is_max) {
    num r = is_max ? -INFINITY : INFINITY;
    for (int i = 0; i < argc; i++) {
        num x = rt_tonum(argv[i]);
        if (isnan(x)) return vnum(NAN);
        if (is_max ? (x > r || (x == 0 && r == 0 && !signbit(x))) : (x < r || (x == 0 && r == 0 && signbit(x)))) r = x;
    }
    return vnum(r);
}
static V m_min(V self, int argc, const V *argv, Obj *F) { (void)self; (void)F; return minmax(argc, argv, 0); }
static V m_max(V self, int argc, const V *argv, Obj *F) { (void)self; (void)F; return minmax(argc, argv, 1); }

/* Lehmer 16807, the generator the test harnesses install (tests/flow_plan.js) so runs are reproducible. */
uint32_t js_rng_state = 12345;
static V m_random(V self, int argc, const V *argv, Obj *F) {
    (void)self; (void)argc; (void)argv; (void)F;
    js_rng_state = (uint32_t)(((uint64_t)js_rng_state * 16807u) % 2147483647u);
    /* state / (2^31 - 1) rounded to float can reach 1.0f: keep it below 1 so floor(random() * n) < n */
    num r = (num)js_rng_state * (1.0f / 2147483647.0f);
    return vnum(r < 1.0f ? r : 0.99999994f);
}

V js_math_random(void) { return m_random(UNDEF, 0, NULL, NULL); }

void js_def(Obj *o, const char *name, NativeFn fn) {
    Str *k = rt_atomz(name);
    rt_own_set(o, k, vobj(rt_func_new(fn, k, 0)));
}

Obj *js_math_new(void) {
    Obj *m = rt_obj_new(rt_object_proto);
    js_def(m, "abs", m_abs); js_def(m, "ceil", m_ceil); js_def(m, "floor", m_floor); js_def(m, "round", m_round);
    js_def(m, "sin", m_sin); js_def(m, "cos", m_cos); js_def(m, "tan", m_tan); js_def(m, "sqrt", m_sqrt);
    js_def(m, "asin", m_asin); js_def(m, "acos", m_acos); js_def(m, "atan", m_atan); js_def(m, "atan2", m_atan2);
    js_def(m, "exp", m_exp); js_def(m, "log", m_log); js_def(m, "pow", m_pow); js_def(m, "min", m_min);
    js_def(m, "max", m_max); js_def(m, "random", m_random);
    rt_own_set(m, rt_atomz("PI"), vnum((num)M_PI));
    rt_own_set(m, rt_atomz("E"), vnum((num)M_E));
    rt_own_set(m, rt_atomz("SQRT2"), vnum((num)M_SQRT2));
    rt_own_set(m, rt_atomz("LN2"), vnum((num)M_LN2));
    rt_own_set(m, rt_atomz("LN10"), vnum((num)M_LN10));
    return m;
}
