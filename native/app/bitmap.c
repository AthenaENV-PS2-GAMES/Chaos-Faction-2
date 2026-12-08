/* BitmapData snapshots (game/flash.js snapshotDraw, rectWords, materialize, bitmapParts, attachBitmap) and the
   BitmapData class of game/as2rt.js. The PS2 has no VRAM to spare for render targets: draw() freezes a copy of the
   source subtree's node words, attachBitmap() rebuilds it under a clip, cropped by a K_RECT mask. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "clip.h"
#include "fs.h"
#include "text.h"

typedef struct { int32_t *w; uint32_t count; } Words;   /* count nodes of NODE_WORDS */

typedef struct {
    Words *draws;
    uint32_t n, cap;
    uint32_t fill;
    V clip_rect;
} Bitmap;

static Str *k_width, *k_height, *k_transparent, *k_rectangle;
V bitmapdata_class;

/* ---------- snapshotDraw ---------- */
static float BOUNDS[4];

static int intersects(const float *a) {
    return !(BOUNDS[2] < a[0] || BOUNDS[0] > a[2] || BOUNDS[3] < a[1] || BOUNDS[1] > a[3]);
}

static int holds_frozen(int32_t n) {
    for (int32_t c = NI[n * NODE_WORDS + 1]; c >= 0; c = NI[c * NODE_WORDS + 2]) {
        const int32_t *o = NI + c * NODE_WORDS;
        if ((o[5] & F_MASKED) && o[6] >= 0 && NI[o[6] * NODE_WORDS + 3] == K_RECT) return 1;
        if (holds_frozen(c)) return 1;
    }
    return 0;
}

static int32_t *nodes, *parent_of;
static uint32_t n_nodes, cap_nodes;
static int32_t *index_of_node;   /* node id -> index in nodes, -1 */

static void snap_push(int32_t n, int32_t parent) {
    if (n_nodes == cap_nodes) {
        cap_nodes = cap_nodes ? cap_nodes * 2 : 256;
        nodes = realloc(nodes, sizeof(int32_t) * cap_nodes);
        parent_of = realloc(parent_of, sizeof(int32_t) * cap_nodes);
    }
    nodes[n_nodes] = n;
    parent_of[n_nodes] = parent;
    if (n >= 0) index_of_node[n] = (int32_t)n_nodes;
    n_nodes++;
}

static void walk(int32_t n, int32_t parent, int top, const float *area_in, int frozen) {
    const int32_t *o = NI + n * NODE_WORDS;
    int32_t f = o[5];
    int keep = f & (F_MASK | F_HIDDEN_MASK);
    if (!top && !keep && !(f & F_VISIBLE)) return;
    int32_t m = f & F_MASKED ? o[6] : -1;
    float area_buf[4];
    const float *area = area_in;
    if (!top && m >= 0 && NI[m * NODE_WORDS + 3] == K_RECT) {
        if (frozen || holds_frozen(n)) return;
        frozen = 1;
        if (area) {
            if (!fs_core_bounds((uint32_t)m, 1, BOUNDS) || !intersects(area)) return;
            area_buf[0] = fmaxf(area[0], BOUNDS[0]);
            area_buf[1] = fmaxf(area[1], BOUNDS[1]);
            area_buf[2] = fminf(area[2], BOUNDS[2]);
            area_buf[3] = fminf(area[3], BOUNDS[3]);
            area = area_buf;
        }
    } else if (area && !top && !keep && fs_core_bounds((uint32_t)n, 1, BOUNDS) && !intersects(area)) return;
    int32_t i = (int32_t)n_nodes;
    snap_push(n, parent);
    for (int32_t c = o[1]; c >= 0; c = NI[c * NODE_WORDS + 2]) walk(c, i, 0, area, frozen);
}

static Words snapshot_draw(Obj *src, V mtx) {
    Clip *sc = CL(src);
    if (!index_of_node) {
        index_of_node = malloc(sizeof(int32_t) * MAX_NODES);
        for (int i = 0; i < MAX_NODES; i++) index_of_node[i] = -1;
    }
    n_nodes = 0;
    snap_push(-1, -1);
    Obj *mask = sc->mask_clip && !CL(sc->mask_clip)->removed ? sc->mask_clip : NULL;
    float cull_buf[4], *cull = NULL;
    if (mask && fs_core_bounds((uint32_t)CL(mask)->n, 1, BOUNDS)) {
        memcpy(cull_buf, BOUNDS, sizeof cull_buf);
        cull = cull_buf;
    }
    walk(sc->n, 0, 1, cull, 0);
    int32_t mask_idx = -1;
    float mask_rel[6];
    if (mask && index_of_node[CL(mask)->n] < 0) {
        float ws[6], wm[6];
        world_matrix_of(src, ws);
        world_matrix_of(mask, wm);
        float det = ws[0] * ws[3] - ws[1] * ws[2];
        if (det == 0) det = 1;
        float ia = ws[3] / det, ib = -ws[1] / det, ic = -ws[2] / det, id = ws[0] / det;
        float itx = -(ia * ws[4] + ic * ws[5]), ity = -(ib * ws[4] + id * ws[5]);
        mask_rel[0] = ia * wm[0] + ic * wm[1];
        mask_rel[1] = ib * wm[0] + id * wm[1];
        mask_rel[2] = ia * wm[2] + ic * wm[3];
        mask_rel[3] = ib * wm[2] + id * wm[3];
        mask_rel[4] = ia * wm[4] + ic * wm[5] + itx;
        mask_rel[5] = ib * wm[4] + id * wm[5] + ity;
        mask_idx = (int32_t)n_nodes;
        walk(CL(mask)->n, 1, 1, NULL, 0);
    }
    uint32_t count = n_nodes;
    Words out = {calloc(count, NODE_WORDS * 4), count};
    int32_t *words = out.w;
    float *wf = (float *)words;
    int32_t *last = malloc(sizeof(int32_t) * count);
    for (uint32_t i = 0; i < count; i++) last[i] = -1;
    for (uint32_t i = 0; i < count; i++) {
        int32_t *o = words + i * NODE_WORDS;
        if (i == 0) memcpy(o, node_template_words(), NODE_WORDS * 4);
        else memcpy(o, NI + nodes[i] * NODE_WORDS, NODE_WORDS * 4);
        o[0] = parent_of[i];
        o[1] = o[2] = -1;
        int32_t p = parent_of[i];
        if (p >= 0) {
            if (last[p] < 0) words[p * NODE_WORDS + 1] = (int32_t)i;
            else words[last[p] * NODE_WORDS + 2] = (int32_t)i;
            last[p] = (int32_t)i;
        }
        if (i > 0 && o[3] == K_GLYPHS && o[4] >= 0 && o[6] > 0) o[4] = freeze_glyphs(o[4], o[6]);
        if (i > 0 && (o[5] & F_MASKED)) {
            int32_t m;
            if (nodes[i] == sc->n && mask) m = mask_idx >= 0 ? mask_idx : index_of_node[CL(mask)->n];
            else m = o[6] >= 0 && o[6] < MAX_NODES ? index_of_node[o[6]] : -1;
            if (m < 0) o[5] &= ~F_MASKED;
            else o[6] = m;
        }
    }
    free(last);
    for (uint32_t i = 1; i < count; i++) index_of_node[nodes[i]] = -1;
    words[3] = K_CLIP;
    words[5] = F_VISIBLE;
    static const char *const mk[6] = {"a", "b", "c", "d", "tx", "ty"};
    for (int k = 0; k < 6; k++) {
        float v = mtx.tag == V_OBJ ? rt_tonum(rt_get(mtx, rt_atomz(mk[k]))) : (k == 0 || k == 3 ? 1.0f : 0.0f);
        wf[8 + k] = isfinite(v) ? v : (k == 0 || k == 3 ? 1 : 0);
    }
    int r = NODE_WORDS;
    words[r + 5] = (words[r + 5] | F_VISIBLE) & ~(F_HASCX | F_MASK | F_HIDDEN_MASK);
    wf[r + 8] = wf[r + 11] = 1;
    wf[r + 9] = wf[r + 10] = wf[r + 12] = wf[r + 13] = 0;
    if (mask_idx >= 0) {
        int o = mask_idx * NODE_WORDS;
        for (int k = 0; k < 6; k++) wf[o + 8 + k] = mask_rel[k];
        words[o + 5] = (words[o + 5] & ~F_MASK) | F_HIDDEN_MASK;
    }
    return out;
}

static Words rect_words(float x0, float y0, float x1, float y1, int32_t flags, uint32_t argb) {
    Words w = {calloc(1, NODE_WORDS * 4), 1};
    float *f = (float *)w.w;
    memcpy(w.w, node_template_words(), NODE_WORDS * 4);
    w.w[0] = -1;
    w.w[3] = K_RECT;
    w.w[4] = (int32_t)argb;
    w.w[5] = flags;
    f[8] = fmaxf(0, x1 - x0);
    f[11] = fmaxf(0, y1 - y0);
    f[12] = x0;
    f[13] = y0;
    return w;
}

/* ---------- the class ---------- */
static Bitmap *BM(V v) {
    extern const HostHooks bitmap_hooks;
    return v.tag == V_OBJ && v.o->hooks == &bitmap_hooks ? (Bitmap *)v.o->host : NULL;
}

static void bm_clear(Bitmap *b) {
    for (uint32_t i = 0; i < b->n; i++) free(b->draws[i].w);
    b->n = 0;
}

static void bm_mark(Obj *o) { if (o->host) rt_gc_mark_value(((Bitmap *)o->host)->clip_rect); }
static void bm_free(Obj *o) {
    Bitmap *b = o->host;
    bm_clear(b);
    free(b->draws);
    free(b);
    o->host = NULL;
}
V js_rectangle_new(float x, float y, float w, float h);   /* globals.c */
static V bm_get(Obj *o, Str *k, int *found) {
    if (k != k_rectangle) return UNDEF;
    *found = 1;
    return js_rectangle_new(0, 0, rt_tonum(rt_get(vobj(o), k_width)), rt_tonum(rt_get(vobj(o), k_height)));
}
const HostHooks bitmap_hooks = {bm_get, NULL, bm_mark, bm_free};

#define ARG(i) ((i) < argc ? argv[i] : UNDEF)

static V bm_ctor(V self, int argc, const V *argv, Obj *F) {
    (void)F;
    if (self.tag != V_OBJ) return UNDEF;
    Obj *o = self.o;
    Bitmap *b = calloc(1, sizeof(Bitmap));
    o->host = b;
    o->hooks = &bitmap_hooks;
    float w = rt_tonum(ARG(0)), h = rt_tonum(ARG(1));
    rt_set(self, k_width, vnum(isnan(w) ? 0 : w));
    rt_set(self, k_height, vnum(isnan(h) ? 0 : h));
    int transparent = !(ARG(2).tag == V_BOOL && !ARG(2).i);
    rt_set(self, k_transparent, vbool(transparent));
    uint32_t c = ARG(3).tag == V_UNDEF ? 0xffffffffu : rt_touint32(ARG(3));
    if (!transparent) c |= 0xff000000u;
    b->fill = c;
    b->clip_rect = VNULL;
    return UNDEF;
}

static V bm_draw(V self, int argc, const V *argv, Obj *F) {
    (void)F;
    Bitmap *b = BM(self);
    V src = ARG(0);
    if (!b || !is_clip(src) || CL(src.o)->removed) return UNDEF;
    if (b->n == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 4;
        b->draws = realloc(b->draws, sizeof(Words) * b->cap);
    }
    b->draws[b->n++] = snapshot_draw(src.o, ARG(1));
    if (rt_truthy(ARG(4))) b->clip_rect = ARG(4);
    return UNDEF;
}

static V bm_dispose(V self, int argc, const V *argv, Obj *F) {
    (void)argc; (void)argv; (void)F;
    Bitmap *b = BM(self);
    if (!b) return UNDEF;
    bm_clear(b);
    rt_set(self, k_width, vint(0));
    rt_set(self, k_height, vint(0));
    return UNDEF;
}

static V bm_fill_rect(V self, int argc, const V *argv, Obj *F) {
    (void)F;
    Bitmap *b = BM(self);
    V r = ARG(0);
    if (!b || !rt_truthy(r)) return UNDEF;
    float w = rt_tonum(rt_get(self, k_width)), h = rt_tonum(rt_get(self, k_height));
    if (rt_tonum(rt_get(r, rt_atomz("x"))) <= 0 && rt_tonum(rt_get(r, rt_atomz("y"))) <= 0 &&
        rt_tonum(rt_get(r, rt_atomz("width"))) >= w && rt_tonum(rt_get(r, rt_atomz("height"))) >= h) {
        uint32_t c = rt_touint32(ARG(1));
        b->fill = rt_truthy(rt_get(self, k_transparent)) ? c : (c | 0xff000000u);
        bm_clear(b);
    }
    return UNDEF;
}

static V bm_nop(V self, int argc, const V *argv, Obj *F) { (void)self; (void)argc; (void)argv; (void)F; return UNDEF; }

static V bm_load_bitmap(V self, int argc, const V *argv, Obj *F) {
    (void)self; (void)F;
    V a[3] = {bitmapdata_class, vint(0), vint(0)};
    V r = js_new(3, a);
    /* the linkage name: filters.c resolves displacement maps by it (native/app/gen/dispmaps.h) */
    if (r.tag == V_OBJ && argc > 0) rt_own_set(r.o, rt_atomz("$link"), vstr(rt_tostr(argv[0])));
    return r;
}

#include "gen/dispmaps.h"
void filters_register_maps(void) {
    for (int i = 0; i < DISP_MAP_COUNT && i < FS_DMAPS; i++) {
        fs_dmap_rows[i] = disp_map_rows[i];
        fs_dmap_w[i] = disp_map_w[i];
        fs_dmap_h[i] = disp_map_h[i];
    }
}

int filters_map_id(V bmp) {
    if (bmp.tag != V_OBJ) return -1;
    Prop *p = rt_own(bmp.o, rt_atomz("$link"));
    if (!p || p->v.tag != V_STR) return -1;
    for (int i = 0; i < DISP_MAP_COUNT; i++)
        if (!strcmp(p->v.s->s, disp_map_names[i])) return i;
    return -1;
}

void bitmap_init(void) {
    k_width = rt_atomz("width");
    k_height = rt_atomz("height");
    k_transparent = rt_atomz("transparent");
    k_rectangle = rt_atomz("rectangle");
    Obj *proto = rt_obj_new(rt_object_proto);
    js_def(proto, "draw", bm_draw);
    js_def(proto, "dispose", bm_dispose);
    js_def(proto, "fillRect", bm_fill_rect);
    js_def(proto, "copyPixels", bm_nop);
    js_def(proto, "applyFilter", bm_nop);
    Obj *cls = rt_func_new(bm_ctor, rt_atomz("BitmapData"), 0);
    rt_own_set(cls, rt_atomz("prototype"), vobj(proto));
    js_def(cls, "loadBitmap", bm_load_bitmap);
    bitmapdata_class = vobj(cls);
    rt_root(&bitmapdata_class);
}

/* ---------- attachBitmap ---------- */
void bitmap_attach(Obj *o, V bmv, V depth) {
    Bitmap *bm = BM(bmv);
    if (!bm) return;
    Obj *k = empty_child(o, rt_atomz("$bitmap"), depth);
    Clip *kc = CL(k);
    /* bitmapParts */
    float w = rt_tonum(rt_get(bmv, k_width)), h = rt_tonum(rt_get(bmv, k_height));
    w = isnan(w) || w < 0 ? 0 : w;
    h = isnan(h) || h < 0 ? 0 : h;
    float x0 = 0, y0 = 0, x1 = w, y1 = h;
    V r = bm->clip_rect;
    if (rt_truthy(r)) {
        float rx = rt_tonum(rt_get(r, rt_atomz("x"))), ry = rt_tonum(rt_get(r, rt_atomz("y")));
        float rw = rt_tonum(rt_get(r, rt_atomz("width"))), rh = rt_tonum(rt_get(r, rt_atomz("height")));
        if (isnan(rx)) rx = 0;
        if (isnan(ry)) ry = 0;
        if (isnan(rw)) rw = 0;
        if (isnan(rh)) rh = 0;
        x0 = fmaxf(x0, rx);
        y0 = fmaxf(y0, ry);
        x1 = fminf(x1, rx + rw);
        y1 = fminf(y1, ry + rh);
    }
    uint32_t nparts = 1 + ((bm->fill >> 24) > 0) + bm->n;
    Words *parts = malloc(sizeof(Words) * nparts);
    uint32_t np = 0;
    parts[np++] = rect_words(x0, y0, x1, y1, F_VISIBLE | F_HIDDEN_MASK, 0);
    if ((bm->fill >> 24) > 0) parts[np++] = rect_words(0, 0, w, h, F_VISIBLE, bm->fill);
    for (uint32_t i = 0; i < bm->n; i++) parts[np++] = bm->draws[i];
    /* materialize */
    uint32_t total = 0;
    for (uint32_t i = 0; i < np; i++) total += parts[i].count;
    int32_t *ids = malloc(sizeof(int32_t) * (total ? total : 1));
    int32_t *roots = malloc(sizeof(int32_t) * np);
    uint32_t nid = 0;
    int32_t prev = -1, parent = kc->n;
    for (uint32_t pi = 0; pi < np; pi++) {
        const int32_t *words = parts[pi].w;
        uint32_t count = parts[pi].count, base = nid;
        for (uint32_t i = 0; i < count; i++) ids[nid++] = node_alloc(K_CLIP, 0);
        for (uint32_t i = 0; i < count; i++) {
            int32_t n = ids[base + i], *o = NI + n * NODE_WORDS;
            const int32_t *so = words + i * NODE_WORDS;
            memcpy(o, so, NODE_WORDS * 4);
            o[0] = so[0] < 0 ? parent : ids[base + (uint32_t)so[0]];
            o[1] = so[1] < 0 ? -1 : ids[base + (uint32_t)so[1]];
            o[2] = so[2] < 0 ? -1 : ids[base + (uint32_t)so[2]];
            if (so[5] & F_MASKED) o[6] = ids[base + (uint32_t)so[6]];
        }
        int32_t root = ids[base];
        roots[pi] = root;
        if (prev < 0) NI[parent * NODE_WORDS + 1] = root;
        else NI[prev * NODE_WORDS + 2] = root;
        prev = root;
    }
    if (prev >= 0) NI[prev * NODE_WORDS + 2] = -1;
    for (uint32_t i = 2 - ((bm->fill >> 24) > 0 ? 0 : 1); i < np; i++) {
        int32_t *o = NI + roots[i] * NODE_WORDS;
        o[5] |= F_MASKED;
        o[6] = roots[0];
    }
    free(parts[0].w);
    if ((bm->fill >> 24) > 0) free(parts[1].w);
    free(parts);
    free(roots);
    kc->frozen = ids;
    kc->nfrozen = nid;
}
