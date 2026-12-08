/* Script filters and flash.geom.Transform (AS2 flash.filters.* / flash.geom.ColorTransform / Transform).
 *
 * Assigning clip.filters compiles the array into a filter set of the renderer (fs_core: filter_sets/filter_recs,
 * the same records tools/build_library.py writes for timeline filters) and points the node's EXTRA word at it.
 * Each clip owns one dynamic slot (reused when its filters are reassigned, freed when the clip goes), so a live
 * clip never sees another clip's filters. As in Flash, the assignment replaces the timeline filters; [] removes all.
 *
 * Record types: 0 drop shadow, 1 blur, 2 glow (lib layout), 8 displacement map (this file):
 *   [8, mapPoint.x, mapPoint.y, scaleX, scaleY, componentX, componentY, map id, ...] - see fs_core displacement.
 * A script BlurFilter gets flag 8 (fs_core draws it as an average of offset copies). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clip.h"
#include "fs.h"

#define NATIVE(name) static V name(V self, int argc, const V *argv, Obj *F)
#define ARG(i) ((i) < argc ? argv[i] : UNDEF)
#define A_(s) rt_atomz(s)

enum { FT_GLOW = 1, FT_BLUR, FT_DROPSHADOW, FT_DISPLACE };

static V class_new(const char *name, NativeFn ctor) {
    Obj *proto = rt_obj_new(rt_object_proto);
    Obj *cls = rt_func_new(ctor, A_(name), 0);
    rt_own_set(cls, A_("prototype"), vobj(proto));
    rt_own_set(proto, A_("constructor"), vobj(cls));
    return vobj(cls);
}

static float numd(V v, float d) {
    if (v.tag == V_UNDEF) return d;
    float x = rt_tonum(v);
    return isnan(x) ? d : x;
}
static V get(V o, const char *k) { return rt_get(o, A_(k)); }
static void put(V o, const char *k, V v) { rt_set(o, A_(k), v); }

/* ---------- constructors (fields keep the Flash names, so scripts can read and change them) ---------- */
NATIVE(glow_ctor) {
    (void)F;
    put(self, "$ftype", vint(FT_GLOW));
    put(self, "color", vnum(numd(ARG(0), 0xFF0000)));
    put(self, "alpha", vnum(numd(ARG(1), 1)));
    put(self, "blurX", vnum(numd(ARG(2), 6)));
    put(self, "blurY", vnum(numd(ARG(3), 6)));
    put(self, "strength", vnum(numd(ARG(4), 2)));
    put(self, "quality", vnum(numd(ARG(5), 1)));
    put(self, "inner", vbool(rt_truthy(ARG(6))));
    put(self, "knockout", vbool(rt_truthy(ARG(7))));
    return UNDEF;
}
NATIVE(blur_ctor) {
    (void)F;
    put(self, "$ftype", vint(FT_BLUR));
    put(self, "blurX", vnum(numd(ARG(0), 4)));
    put(self, "blurY", vnum(numd(ARG(1), 4)));
    put(self, "quality", vnum(numd(ARG(2), 1)));
    return UNDEF;
}
NATIVE(shadow_ctor) {
    (void)F;
    put(self, "$ftype", vint(FT_DROPSHADOW));
    put(self, "distance", vnum(numd(ARG(0), 4)));
    put(self, "angle", vnum(numd(ARG(1), 45)));
    put(self, "color", vnum(numd(ARG(2), 0)));
    put(self, "alpha", vnum(numd(ARG(3), 1)));
    put(self, "blurX", vnum(numd(ARG(4), 4)));
    put(self, "blurY", vnum(numd(ARG(5), 4)));
    put(self, "strength", vnum(numd(ARG(6), 1)));
    put(self, "quality", vnum(numd(ARG(7), 1)));
    put(self, "inner", vbool(rt_truthy(ARG(8))));
    put(self, "knockout", vbool(rt_truthy(ARG(9))));
    put(self, "hideObject", vbool(rt_truthy(ARG(10))));
    return UNDEF;
}
NATIVE(displace_ctor) {
    (void)F;
    put(self, "$ftype", vint(FT_DISPLACE));
    put(self, "mapBitmap", ARG(0));
    put(self, "mapPoint", ARG(1));
    put(self, "componentX", vnum(numd(ARG(2), 0)));
    put(self, "componentY", vnum(numd(ARG(3), 0)));
    put(self, "scaleX", vnum(numd(ARG(4), 0)));
    put(self, "scaleY", vnum(numd(ARG(5), 0)));
    put(self, "mode", ARG(6).tag == V_UNDEF ? vstr(A_("wrap")) : ARG(6));
    put(self, "color", vnum(numd(ARG(7), 0)));
    put(self, "alpha", vnum(numd(ARG(8), 0)));
    return UNDEF;
}

/* ---------- ColorTransform / Transform ---------- */
static const char *const ct_keys[8] = {"redMultiplier", "greenMultiplier", "blueMultiplier", "alphaMultiplier",
                                       "redOffset", "greenOffset", "blueOffset", "alphaOffset"};
NATIVE(ct_ctor) {
    (void)F;
    for (int k = 0; k < 8; k++) put(self, ct_keys[k], vnum(numd(ARG(k), k < 4 ? 1 : 0)));
    return UNDEF;
}
static V ct_class;

typedef struct { V target; } TransformHost;
static V tr_get(Obj *o, Str *k, int *found) {
    TransformHost *t = o->host;
    if (t && rt_str_eq(k, A_("colorTransform")) && is_clip(t->target)) {
        *found = 1;
        V ct = vobj(rt_obj_new(rt_object_proto));
        const float *f = NF + CL(t->target.o)->n * NODE_WORDS;
        int has = NI[CL(t->target.o)->n * NODE_WORDS + 5] & F_HASCX;
        for (int i = 0; i < 8; i++) put(ct, ct_keys[i], vnum(has ? f[14 + i] : (i < 4 ? 1 : 0)));
        return ct;
    }
    *found = 0;
    return UNDEF;
}
static int tr_set(Obj *o, Str *k, V v) {
    TransformHost *t = o->host;
    if (!t || !rt_str_eq(k, A_("colorTransform"))) return 0;
    if (!is_clip(t->target) || v.tag != V_OBJ) return 1;
    Clip *c = CL(t->target.o);
    float *f = NF + c->n * NODE_WORDS;
    for (int i = 0; i < 8; i++) f[14 + i] = numd(get(v, ct_keys[i]), i < 4 ? 1 : 0);
    c->alpha = f[17] * 100;
    NI[c->n * NODE_WORDS + 5] |= F_HASCX;
    c->scripted = 1;
    return 1;
}
static void tr_mark(Obj *o) { if (o->host) rt_gc_mark_value(((TransformHost *)o->host)->target); }
static void tr_free(Obj *o) { free(o->host); o->host = NULL; }
static const HostHooks transform_hooks = {tr_get, tr_set, tr_mark, tr_free};
NATIVE(tr_ctor) {
    (void)F;
    if (self.tag != V_OBJ) return UNDEF;
    TransformHost *t = calloc(1, sizeof *t);
    t->target = is_clip(ARG(0)) ? ARG(0) : VNULL;
    self.o->host = t;
    self.o->hooks = &transform_hooks;
    return UNDEF;
}

/* ---------- dynamic filter sets ---------- */
#define DYN_SLOTS 48
#define DYN_RECS 4
static int32_t lib_sets, lib_recs;   /* static (lib.bin) counts; dynamic sets follow them */
static uint8_t slot_used[DYN_SLOTS];

static void ensure_tables(void) {
    if (lib_sets || lib_recs) return;
    lib_sets = (int32_t)filter_set_count;
    lib_recs = (int32_t)filter_rec_count;
    int32_t *sets = malloc(sizeof(int32_t) * 2 * (size_t)(lib_sets + DYN_SLOTS));
    float *recs = calloc((size_t)(lib_recs + DYN_SLOTS * DYN_RECS) * FS_FILTER_FLOATS, sizeof(float));
    if (lib_sets) memcpy(sets, filter_sets, sizeof(int32_t) * 2 * (size_t)lib_sets);
    if (lib_recs) memcpy(recs, filter_recs, sizeof(float) * FS_FILTER_FLOATS * (size_t)lib_recs);
    for (int s = 0; s < DYN_SLOTS; s++) {
        sets[(lib_sets + s) * 2] = lib_recs + s * DYN_RECS;
        sets[(lib_sets + s) * 2 + 1] = 0;
    }
    filter_sets = sets;
    filter_recs = recs;
    filter_set_count = (uint32_t)(lib_sets + DYN_SLOTS);
    filter_rec_count = (uint32_t)(lib_recs + DYN_SLOTS * DYN_RECS);
    if (lib_sets == 0) lib_sets = -1;   /* (never 0 again: marks the tables as built) */
}
static int32_t base_sets(void) { return lib_sets < 0 ? 0 : lib_sets; }

void filters_release(Clip *c) {
    if (!c->dyn_filter) return;
    int s = c->dyn_filter - 1;
    slot_used[s] = 0;
    filter_sets[(base_sets() + s) * 2 + 1] = 0;
    c->dyn_filter = 0;
}

/* The displacement maps the renderer knows (fs_core disp_rows): BitmapData.loadBitmap linkage names. */
int filters_map_id(V bmp);   /* bitmap.c */

static int compile(V f, float *r) {
    int t = rt_toint32(get(f, "$ftype"));
    memset(r, 0, sizeof(float) * FS_FILTER_FLOATS);
    if (t == FT_GLOW || t == FT_DROPSHADOW) {
        uint32_t col = rt_touint32(get(f, "color"));
        float a = numd(get(f, "alpha"), 1), st = numd(get(f, "strength"), 1);
        float bx = numd(get(f, "blurX"), 0), by = numd(get(f, "blurY"), 0);
        if (st <= 0 || a <= 0) return 0;
        r[0] = t == FT_GLOW ? 2.0f : 0.0f;
        r[1] = (float)((col >> 16) & 255); r[2] = (float)((col >> 8) & 255); r[3] = (float)(col & 255);
        r[4] = fminf(a, 1) * 255.0f;
        r[9] = bx; r[10] = by;
        if (t == FT_DROPSHADOW) {
            r[11] = numd(get(f, "angle"), 45) * 3.14159265f / 180.0f;
            r[12] = numd(get(f, "distance"), 4);
        }
        r[13] = st;
        r[14] = (float)((rt_truthy(get(f, "inner")) ? 1 : 0) | (rt_truthy(get(f, "knockout")) ? 2 : 0));
        r[15] = numd(get(f, "quality"), 1);
        return 1;
    }
    if (t == FT_BLUR) {
        float bx = numd(get(f, "blurX"), 0), by = numd(get(f, "blurY"), 0), q = numd(get(f, "quality"), 1);
        if ((bx <= 0 && by <= 0) || q <= 0) return 0;
        r[0] = 1; r[9] = bx; r[10] = by; r[14] = 8; r[15] = q;
        return 1;
    }
    if (t == FT_DISPLACE) {
        int map = filters_map_id(get(f, "mapBitmap"));
        V p = get(f, "mapPoint");
        if (map < 0) return 0;
        r[0] = 8;
        r[1] = p.tag == V_OBJ ? numd(get(p, "x"), 0) : 0;
        r[2] = p.tag == V_OBJ ? numd(get(p, "y"), 0) : 0;
        r[3] = numd(get(f, "scaleX"), 0);
        r[4] = numd(get(f, "scaleY"), 0);
        r[5] = numd(get(f, "componentX"), 0);
        r[6] = numd(get(f, "componentY"), 0);
        r[7] = (float)map;
        return r[3] != 0 || r[4] != 0;
    }
    return 0;
}

/* clip.filters = v */
void filters_assign(Clip *c, V v) {
    int32_t *ni = NI + c->n * NODE_WORDS;
    ensure_tables();
    uint32_t n = v.tag == V_OBJ && v.o->kind == O_ARRAY ? v.o->len : 0;
    float recs[DYN_RECS][FS_FILTER_FLOATS];
    int nr = 0;
    for (uint32_t i = 0; i < n && nr < DYN_RECS; i++) {
        V f = v.o->elems[i];
        if (f.tag == V_OBJ && compile(f, recs[nr])) nr++;
    }
    if (!nr) {
        filters_release(c);
        ni[23] = 0;
        return;
    }
    if (!c->dyn_filter) {
        int s = 0;
        while (s < DYN_SLOTS && slot_used[s]) s++;
        if (s == DYN_SLOTS) { ni[23] = 0; return; }
        slot_used[s] = 1;
        c->dyn_filter = (int16_t)(s + 1);
    }
    int s = c->dyn_filter - 1;
    int32_t first = filter_sets[(base_sets() + s) * 2];
    memcpy(filter_recs + (size_t)first * FS_FILTER_FLOATS, recs, sizeof(float) * FS_FILTER_FLOATS * (size_t)nr);
    filter_sets[(base_sets() + s) * 2 + 1] = nr;
    ni[23] = base_sets() + s + 1;
}

void filters_register_maps(void);   /* bitmap.c */

void filters_init(Obj *filters_ns, Obj *geom_ns) {
    filters_register_maps();
    rt_set(vobj(filters_ns), A_("GlowFilter"), class_new("GlowFilter", glow_ctor));
    rt_set(vobj(filters_ns), A_("BlurFilter"), class_new("BlurFilter", blur_ctor));
    rt_set(vobj(filters_ns), A_("DropShadowFilter"), class_new("DropShadowFilter", shadow_ctor));
    rt_set(vobj(filters_ns), A_("DisplacementMapFilter"), class_new("DisplacementMapFilter", displace_ctor));
    ct_class = class_new("ColorTransform", ct_ctor);
    rt_root(&ct_class);
    rt_set(vobj(geom_ns), A_("ColorTransform"), ct_class);
    rt_set(vobj(geom_ns), A_("Transform"), class_new("Transform", tr_ctor));
}
