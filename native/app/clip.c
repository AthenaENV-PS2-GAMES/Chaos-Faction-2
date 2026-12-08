/* MovieClip objects, library, accessors and methods: game/flash.js "library", "display objects", the defProp list and
   `methods`. Timelines, the action queue and the per-frame advance are in timeline.c. */
#include "clip.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs.h"
#include "text.h"

Lib lib;
Player player;
Obj *clip_proto;
int32_t *NI;
float *NF;
static int32_t *free_nodes;
static uint32_t n_free_nodes;
static int32_t node_top;
static int32_t node_template[NODE_WORDS];
static int instance_counter;

#define DEG ((float)(M_PI / 180.0))
#define PI_F ((float)M_PI)

int cf2_instance_counter(void) { return ++instance_counter; }

/* ---------- nodes ---------- */
static int32_t alloc_node(int kind, int ref) {
    int32_t n = n_free_nodes ? free_nodes[--n_free_nodes] : node_top++;
    if (n >= MAX_NODES) js_throw("node buffer full");
    int32_t *o = NI + n * NODE_WORDS;
    memcpy(o, node_template, sizeof(node_template));
    o[3] = kind;
    o[4] = ref;
    if ((uint32_t)node_top > nodes_count) nodes_count = (uint32_t)node_top;
    return n;
}

const int32_t *node_template_words(void) { return node_template; }
int32_t node_alloc(int kind, int ref) { return alloc_node(kind, ref); }
void node_free(int32_t n);

static void free_node(int32_t n) {
    NI[n * NODE_WORDS + 3] = -1;
    free_nodes[n_free_nodes++] = n;
}

void node_free(int32_t n) { free_node(n); }

/* ---------- library ---------- */
static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) buf[n] = 0;
    if (size) *size = (size_t)n;
    return buf;
}

uint8_t *cf2_read_file(const char *path, size_t *size) { return read_file(path, size); }

#ifndef CF2_HOST
#include <athena/page_archive.h>
#endif

/* lib.lz4 (tools/build_library.py: 'CF2Z', u32 size, one LZ4 block), else lib.bin: reading 2.2 MB took seconds
   from the console's USB/disc at boot; 0.6 MB + a decode is a fraction of that. */
static uint8_t *read_lib(const char *base, size_t *size) {
    char path[256];
#ifndef CF2_HOST
    snprintf(path, sizeof path, "%slib.lz4", base);
    size_t n;
    uint8_t *z = read_file(path, &n);
    if (z && n > 8 && !memcmp(z, "CF2Z", 4)) {
        uint32_t raw;
        memcpy(&raw, z + 4, 4);
        uint8_t *buf = malloc((size_t)raw + 1);
        if (buf && athena_lz4_decode(z + 8, n - 8, buf, raw) == ATHENA_PAGE_OK) {
            free(z);
            buf[raw] = 0;
            *size = raw;
            return buf;
        }
        free(buf);
        printf("CF2_LIB lz4 decode failed, reading lib.bin\n");
    }
    free(z);
#endif
    snprintf(path, sizeof path, "%slib.bin", base);
    return read_file(path, size);
}

int lib_init(const char *base) {
    char path[256];
    size_t size;
    snprintf(path, sizeof path, "%slib.bin", base);
    uint8_t *buf = read_lib(base, &size);
    if (!buf) { printf("CF2_FATAL cannot open %s\n", path); return 0; }
    const int32_t *head = (const int32_t *)buf;
    const int32_t *table = (const int32_t *)(buf + 12);
    void *sec[18];
    uint32_t len[18];
    for (int i = 0; i < 18 && i < head[2]; i++) {
        sec[i] = buf + table[i * 2];
        len[i] = (uint32_t)table[i * 2 + 1] >> 2;
    }
    lib.chars = sec[0]; lib.n_chars = len[0];
    lib.sprites = sec[1]; lib.n_sprites = len[1] / 4;
    lib.frames = sec[2];
    lib.ops = sec[3];
    lib.matrices = sec[4];
    lib.cx = sec[5];
    lib.labels = sec[6];
    lib.framesounds = sec[7];
    lib.buttons = sec[8];
    lib.buttonrecs = sec[9];
    lib.edittext = sec[10];
    lib.edittextstr = sec[11];
    lib.exports = sec[12]; lib.n_exports = len[12] / 2;
    lib.morphs = sec[13];
    lib.sounds = sec[14];
    lib.bounds = sec[15]; lib.n_bounds = len[15];
    lib.filtersets = sec[16]; lib.n_filtersets = len[16];
    lib.filters = sec[17]; lib.n_filters = len[17];

    snprintf(path, sizeof path, "%slib.txt", base);
    uint8_t *txt = read_file(path, &size);
    if (!txt) { printf("CF2_FATAL cannot open %s\n", path); return 0; }
    uint32_t lines = 1;
    for (size_t i = 0; i < size; i++) lines += txt[i] == '\n';
    lib.strings = malloc(sizeof(Str *) * lines);
    lib.n_strings = 0;
    size_t start = 0;
    for (size_t i = 0; i <= size; i++)
        if (i == size || txt[i] == '\n') {
            lib.strings[lib.n_strings++] = rt_atom((const char *)txt + start, i - start);
            start = i + 1;
        }
    free(txt);
    lib.export_map = rt_obj_new(NULL);
    rt_pin(lib.export_map);
    for (uint32_t i = 0; i < lib.n_exports; i++)
        rt_own_set(lib.export_map, lib.strings[lib.exports[i * 2]], vint(lib.exports[i * 2 + 1]));
    lib.label_cache = calloc(lib.n_sprites, sizeof(Obj *));
    lib.label_lower = calloc(lib.n_sprites, sizeof(Obj *));
#if 1
    /* FlashStage.setAtlas / setBounds / setFilters of flash.js initLibrary */
    static float geo_result[4];
    snprintf(path, sizeof path, "%satlas.bin", base);
    uint8_t *atlas = read_file(path, &size);
    if (!atlas || fs_core_set_atlas(atlas, size) < 0) { printf("CF2_FATAL atlas %s\n", path); return 0; }
    free(atlas);   /* fs_core_set_atlas copies the tables */
    geo_rects = lib.bounds;
    geo_count = lib.n_bounds / 4;
    geo_out = geo_result;
    filter_sets = lib.filtersets;
    filter_set_count = lib.n_filtersets / 2;
    filter_recs = lib.filters;
    filter_rec_count = lib.n_filters / FS_FILTER_FLOATS;
#endif
    return 1;
}

Obj *sprite_labels(int sp) {
    Obj *m = lib.label_cache[sp];
    if (m) return m;
    m = rt_obj_new(NULL);
    rt_pin(m);
    int start = lib.sprites[sp * 4 + 2], count = lib.sprites[sp * 4 + 3];
    for (int i = 0; i < count; i++) {
        Str *k = lib.strings[lib.labels[(start + i) * 2]];
        if (!rt_own(m, k)) rt_own_set(m, k, vint(lib.labels[(start + i) * 2 + 1]));  /* Map.set keeps the last */
        else rt_own(m, k)->v = vint(lib.labels[(start + i) * 2 + 1]);
    }
    lib.label_cache[sp] = m;
    return m;
}

/* ---------- events ---------- */
NativeFn ev_get(const EvSet *ev, const char *name) {
    if (!ev) return NULL;
    for (int i = 0; i < ev->count; i++)
        if (strcmp(ev->first[i].ev, name) == 0) return ev->first[i].fn;
    return NULL;
}

/* ---------- builtin property ids ---------- */
static const char *const bid_names[B_COUNT] = {
    "", "_x", "_y", "_xscale", "_yscale", "_rotation", "_alpha", "_visible", "_name", "_currentframe", "_totalframes",
    "_framesloaded", "_target", "_width", "_height", "_xmouse", "_ymouse", "_quality", "_highquality", "_droptarget",
    "_url", "enabled", "blendMode", "filters", "cacheAsBitmap", "text", "htmlText", "autoSize", "textWidth",
    "textHeight", "textColor", "_lockroot", "useHandCursor", "tabEnabled", "onEnterFrame", "hitArea"};

static int finite_num(V v, float *out) {
    float f = rt_tonum(v);
    *out = f;
    return isfinite(f);
}

static V target_path(Obj *c) {
    /* '/' + names from the root down */
    Str *s = rt_atomz("");
    for (Obj *x = c; x && x != player.root; x = CL(x)->parent) s = rt_concat(rt_concat(rt_atomz("/"), CL(x)->name), s);
    return vstr(s->len ? s : rt_atomz("/"));
}

void bounds_point_local(Obj *clip, float x, float y, float *ox, float *oy);  /* geom.c */

static V clip_get(Obj *o, Str *k, int *found) {
    unsigned id = STR_BID(k);
    if (!id) return UNDEF;
    Clip *c = CL(o);
    float *nf = NF + c->n * NODE_WORDS;
    float b[4];
    *found = 1;
    switch (id) {
    case B_X: return vnum(nf[12]);
    case B_Y: return vnum(nf[13]);
    case B_XSCALE: decompose(c); return vnum(c->xs * 100);
    case B_YSCALE: decompose(c); return vnum(c->ys * 100);
    case B_ROTATION: decompose(c); return vnum(c->rx / DEG);
    case B_ALPHA: return vnum(c->alpha);
    case B_VISIBLE: return vbool(c->visible);
    case B_NAME: return vstr(c->name);
    case B_CURRENTFRAME: return vint(c->fr ? c->fr : 1);
    case B_TOTALFRAMES: case B_FRAMESLOADED: return vint(c->tot);
    case B_TARGET: return target_path(o);
    case B_WIDTH: bounds_of_clip(o, 0, b); return vnum(b[2] - b[0]);
    case B_HEIGHT: bounds_of_clip(o, 0, b); return vnum(b[3] - b[1]);
    case B_XMOUSE: case B_YMOUSE: {
        float x, y;
        bounds_point_local(o, player.mouse_x, player.mouse_y, &x, &y);
        return vnum(id == B_XMOUSE ? x : y);
    }
    case B_QUALITY: return player.quality;
    case B_HIGHQUALITY: return vint(1);
    case B_DROPTARGET: return vstr(rt_atomz(""));
    case B_URL: return vstr(rt_atomz("chaosfaction2.swf"));
    case B_ENABLED: return vbool(c->enabled);
    case B_BLENDMODE: return vstr(rt_atomz(NI[c->n * NODE_WORDS + 5] & F_ADD ? "add" : "normal"));
    case B_FILTERS: return c->filters.tag == V_UNDEF ? vobj(rt_array_new(0)) : c->filters;
    case B_CACHEASBITMAP: case B_LOCKROOT: case B_TABENABLED: return vbool(0);
    case B_USEHANDCURSOR: return vbool(1);
    case B_TEXT: case B_HTMLTEXT: case B_AUTOSIZE: case B_TEXTWIDTH: case B_TEXTHEIGHT:
        return c->text ? text_get(o, id) : UNDEF;
    case B_TEXTCOLOR: return c->text ? text_get(o, id) : vint(0);
    case B_ONENTERFRAME: return c->oef;
    case B_HITAREA: return c->hit_area;
    }
    *found = 0;
    return UNDEF;
}

static void set_xs(Clip *c, float xs) { decompose(c); c->xs = xs; recompose(c); c->scripted = 1; }
static void set_ys(Clip *c, float ys) { decompose(c); c->ys = ys; recompose(c); c->scripted = 1; }

static int clip_set(Obj *o, Str *k, V v) {
    unsigned id = STR_BID(k);
    if (!id) return 0;
    if (o->kind != O_CLIP) return 0;   /* reached through the prototype chain of a plain object */
    Clip *c = CL(o);
    int32_t *ni = NI + c->n * NODE_WORDS;
    float *nf = NF + c->n * NODE_WORDS;
    float f, b[4];
    switch (id) {
    case B_X: if (finite_num(v, &f)) { nf[12] = f; c->scripted = 1; } return 1;
    case B_Y: if (finite_num(v, &f)) { nf[13] = f; c->scripted = 1; } return 1;
    case B_XSCALE: if (finite_num(v, &f)) set_xs(c, f / 100); return 1;
    case B_YSCALE: if (finite_num(v, &f)) set_ys(c, f / 100); return 1;
    case B_ROTATION: {
        if (!finite_num(v, &f)) return 1;
        decompose(c);
        f = fmodf(f, 360);
        if (f > 180) f -= 360;
        else if (f < -180) f += 360;
        float r = f * DEG;
        c->ry += r - c->rx;
        c->rx = r;
        recompose(c);
        c->scripted = 1;
        return 1;
    }
    case B_ALPHA:
        f = rt_tonum(v);
        if (isnan(f)) return 1;
        c->alpha = f;
        nf[17] = f / 100;
        ni[5] |= F_HASCX;
        c->scripted = 1;
        return 1;
    case B_VISIBLE:
        c->visible = (uint8_t)rt_truthy(v);
        if (c->visible) ni[5] |= F_VISIBLE;
        else ni[5] &= ~F_VISIBLE;
        return 1;
    case B_NAME: {
        Obj *p = c->parent;
        if (p) {
            V cur = rt_get(vobj(p), c->name);
            if (cur.tag == V_OBJ && cur.o == o) rt_delete(vobj(p), c->name);
        }
        c->name = rt_intern(rt_tostr(v));
        if (p) rt_set(vobj(p), c->name, vobj(o));
        return 1;
    }
    case B_WIDTH: case B_HEIGHT: {
        if (!finite_num(v, &f)) return 1;
        bounds_of_clip(o, 2, b);
        float w = id == B_WIDTH ? b[2] - b[0] : b[3] - b[1];
        if (w <= 0) return 1;
        if (id == B_WIDTH) set_xs(c, f / w);
        else set_ys(c, f / w);
        return 1;
    }
    case B_QUALITY: player.quality = v; return 1;
    case B_ENABLED: c->enabled = (uint8_t)rt_truthy(v); return 1;
    case B_BLENDMODE:
        if ((v.tag == V_STR && rt_str_eq(v.s, rt_atomz("add"))) || (v.tag == V_INT && v.i == 8)) ni[5] |= F_ADD;
        else ni[5] &= ~F_ADD;
        return 1;
    case B_FILTERS: c->filters = v; filters_assign(c, v); return 1;
    case B_TEXT: case B_HTMLTEXT: case B_AUTOSIZE: case B_TEXTCOLOR:
        if (c->text) text_set(o, id, v);
        return 1;
    case B_ONENTERFRAME:
        c->oef = v.tag == V_OBJ && v.o->kind == O_FUNC ? v : UNDEF;
        if (c->oef.tag != V_UNDEF) wake(o);
        return 1;
    case B_HITAREA: c->hit_area = v; return 1;
    default: return 1;   /* getter-only accessors ignore writes */
    }
}

static void clip_mark(Obj *o) {
    Clip *c = CL(o);
    if (!c) return;
    if (c->parent) rt_gc_mark_value(vobj(c->parent));
    if (c->name) rt_gc_mark_value(vstr(c->name));
    for (uint32_t i = 0; i < c->nkids; i++) rt_gc_mark_value(vobj(c->kids[i]));
    rt_gc_mark_value(c->oef);
    rt_gc_mark_value(c->sound);
    rt_gc_mark_value(c->filters);
    rt_gc_mark_value(c->hit_area);
    if (c->mask_clip) rt_gc_mark_value(vobj(c->mask_clip));
    if (c->text) text_mark(c->text);
}


static void clip_free(Obj *o) {
    if (o->kind != O_CLIP) return;
    Clip *c = CL(o);
    if (c->text) text_free(c->text);
    free(c->btn);
    free(c->kids);
    free(c->frozen);
    free(c);
    o->host = NULL;
}

/* delete clip.onEnterFrame stops the handler (35 places in the game); other accessors ignore delete, as in Flash */
static int clip_del(Obj *o, Str *k) {
    if (o->kind != O_CLIP || STR_BID(k) != B_ONENTERFRAME) return 0;
    CL(o)->oef = UNDEF;
    return 1;
}

static const HostHooks clip_hooks = {clip_get, clip_set, clip_mark, clip_free, clip_del};

/* ---------- MovieClip ---------- */
static Str *k_parent_atom;

Obj *clip_new(int cid, Obj *parent, int depth, Str *name) {
    Obj *o = rt_obj_new(clip_proto);
    o->kind = O_CLIP;
    o->hooks = &clip_hooks;
    Clip *c = calloc(1, sizeof(Clip));
    o->host = c;
    c->obj = o;
    c->cid = cid;
    c->parent = parent;
    /* Plain data property, as in flash.js ($keys hides it from for-in). */
    rt_own_set(o, k_parent_atom, parent ? vobj(parent) : UNDEF);
    c->depth = depth;
    if (name) c->name = name;
    else {
        char b[24];
        memcpy(b, "instance", 8);
        c->name = rt_atom_weak(b, 8 + (size_t)rt_itoa(++instance_counter, b + 8));
    }
    c->n = alloc_node(K_CLIP, cid);
    c->sp = cid == 0 ? 0 : cid > 0 && char_type(cid) == T_SPRITE ? char_index(cid) : -1;
    c->tot = c->sp >= 0 ? lib.sprites[c->sp * 4] : 1;
    c->born = player.frame_count;
    c->playing = 1;
    c->alpha = 100;
    c->visible = 1;
    c->enabled = 1;
    c->loaded = -1;
    c->trx = c->try_ = NAN;
    return o;
}

/* $link: rebuild the node links of all children. */
void clip_link(Obj *po) {
    Clip *p = CL(po);
    int32_t *o = NI + p->n * NODE_WORDS;
    int32_t prev = -1;
    o[1] = -1;
    for (uint32_t i = 0; i < p->nkids; i++) {
        int32_t n = CL(p->kids[i])->n;
        NI[n * NODE_WORDS] = p->n;
        NI[n * NODE_WORDS + 7] = CL(p->kids[i])->depth;
        if (prev < 0) o[1] = n;
        else NI[prev * NODE_WORDS + 2] = n;
        prev = n;
    }
    if (prev >= 0) NI[prev * NODE_WORDS + 2] = -1;
}

Obj *clip_child_at(Obj *po, int depth) {
    Clip *p = CL(po);
    int lo = 0, hi = (int)p->nkids - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1, d = CL(p->kids[mid])->depth;
        if (d == depth) return p->kids[mid];
        if (d < depth) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

static void kids_insert_at(Clip *p, uint32_t i, Obj *child) {
    if (p->nkids == p->kcap) {
        p->kcap = p->kcap ? p->kcap * 2 : 4;
        p->kids = realloc(p->kids, sizeof(Obj *) * p->kcap);
    }
    memmove(p->kids + i + 1, p->kids + i, sizeof(Obj *) * (p->nkids - i));
    p->kids[i] = child;
    p->nkids++;
}

static void kids_remove_at(Clip *p, uint32_t i) {
    memmove(p->kids + i, p->kids + i + 1, sizeof(Obj *) * (p->nkids - i - 1));
    p->nkids--;
}

static int kids_index(Clip *p, Obj *c) {
    for (uint32_t i = 0; i < p->nkids; i++) if (p->kids[i] == c) return (int)i;
    return -1;
}

/* $insert */
void clip_insert(Obj *po, Obj *child) {
    Clip *p = CL(po), *c = CL(child);
    uint32_t len = p->nkids, i = len;
    while (i > 0 && CL(p->kids[i - 1])->depth > c->depth) i--;
    kids_insert_at(p, i, child);
    wake(po);
    c->parent = po;
    rt_own_set(child, k_parent_atom, vobj(po));
    if (c->name && c->name->len) {
        V cur = UNDEF;
        int has = rt_has(vobj(po), c->name);
        if (has) cur = rt_get(vobj(po), c->name);
        if (!(has && !is_clip(cur))) rt_set(vobj(po), c->name, vobj(child));
    }
    int32_t n = c->n, *co = NI + n * NODE_WORDS;
    co[0] = p->n;
    co[7] = c->depth;
    co[2] = i < len ? CL(p->kids[i + 1])->n : -1;
    if (i == 0) NI[p->n * NODE_WORDS + 1] = n;
    else NI[CL(p->kids[i - 1])->n * NODE_WORDS + 2] = n;
}

/* $detach */
void clip_detach(Obj *po, Obj *child) {
    Clip *p = CL(po);
    int i = kids_index(p, child);
    if (i >= 0) {
        int32_t next = (uint32_t)i + 1 < p->nkids ? CL(p->kids[i + 1])->n : -1;
        if (i == 0) NI[p->n * NODE_WORDS + 1] = next;
        else NI[CL(p->kids[i - 1])->n * NODE_WORDS + 2] = next;
        kids_remove_at(p, (uint32_t)i);
    }
    Prop *pr = rt_own(po, CL(child)->name);
    if (pr && pr->v.tag == V_OBJ && pr->v.o == child) rt_delete(vobj(po), CL(child)->name);
}

/* $destroy */
void clip_destroy(Obj *o) {
    Clip *c = CL(o);
    if (c->removed) return;
    c->removed = 1;
    filters_release(c);
    NativeFn un = ev_get(c->ev, "unload");
    if (un) queue_action(o, un, UNDEF, "unload", vobj(o), 1);
    static Str *k_on_unload;
    if (!k_on_unload) k_on_unload = rt_atomz("onUnload");
    V ou = rt_get(vobj(o), k_on_unload);
    if (rt_truthy(ou)) queue_action(o, NULL, ou, "onUnload", vobj(o), 1);
    for (int i = (int)c->nkids - 1; i >= 0; i--) {
        Obj *k = c->kids[i];
        Prop *pr = rt_own(o, CL(k)->name);
        if (pr && pr->v.tag == V_OBJ && pr->v.o == k) rt_set(vobj(o), CL(k)->name, UNDEF);
        clip_destroy(k);
    }
    c->nkids = 0;
    c->oef = UNDEF;
    if (c->text) text_forget(o);
    if (c->btn) btn_forget(o);
    if (c->sound.tag == V_OBJ) sound_stop_clip(c->sound);
    for (uint32_t i = 0; i < c->nfrozen; i++) free_node(c->frozen[i]);
    free_node(c->n);
}

/* $remove */
void clip_remove(Obj *o) {
    Clip *c = CL(o);
    if (!c->parent) return;
    clip_detach(c->parent, o);
    clip_destroy(o);
}

void wake(Obj *o) {
    CL(o)->quiet = 0;
    for (Obj *p = CL(o)->parent; p && CL(p)->quiet; p = CL(p)->parent) CL(p)->quiet = 0;
}

/* ---------- matrix ---------- */
void decompose(Clip *c) {
    if (c->dec) return;
    float *m = NF + c->n * NODE_WORDS + 8;
    float a = m[0], b = m[1], cc = m[2], d = m[3];
    if (b == 0 && cc == 0) {
        c->xs = a < 0 ? -a : a;
        c->ys = d < 0 ? -d : d;
        c->rx = a < 0 ? (signbit(b) ? -PI_F : PI_F) : 0;
        c->ry = d < 0 ? (!signbit(cc) ? -PI_F : PI_F) : 0;
    } else {
        c->xs = sqrtf(a * a + b * b);
        c->ys = sqrtf(cc * cc + d * d);
        c->rx = atan2f(b, a);
        c->ry = atan2f(-cc, d);
    }
    if (c->xs == 0) c->rx = c->ry;
    c->dec = 1;
}

void recompose(Clip *c) {
    float *m = NF + c->n * NODE_WORDS + 8;
    float rx = c->rx, ry = c->ry;
    if (rx == 0) { m[0] = c->xs; m[1] = 0; }
    else if (rx == PI_F || rx == -PI_F) { m[0] = -c->xs; m[1] = 0; }
    else {
        if (c->trx != rx) { c->trx = rx; c->tcx = cosf(rx); c->tsx = sinf(rx); }
        m[0] = c->xs * c->tcx;
        m[1] = c->xs * c->tsx;
    }
    if (ry == 0) { m[2] = 0; m[3] = c->ys; }
    else if (ry == PI_F || ry == -PI_F) { m[2] = 0; m[3] = -c->ys; }
    else {
        if (c->try_ != ry) { c->try_ = ry; c->tcy = cosf(ry); c->tsy = sinf(ry); }
        m[2] = -c->ys * c->tsy;
        m[3] = c->ys * c->tcy;
    }
}

/* ---------- instantiate ---------- */
Obj *create_char(int cid, Obj *parent, int depth, Str *name) {
    int type = char_type(cid);
    Obj *o = clip_new(cid, parent, depth, name);
    Clip *c = CL(o);
    if (type == T_SPRITE) return o;
    c->sp = -1;
    c->tot = 1;
    if (type == T_BUTTON) btn_init(o);
    else if (type == T_EDIT) text_init(o, char_index(cid));
    else {
        c->shape = 1;
        NI[c->n * NODE_WORDS + 3] = type == T_MORPH ? K_MORPH : K_SHAPE;
    }
    return o;
}

Obj *attach(Obj *parent, int cid, Str *name, V depth, V init, const EvSet *ev) {
    /* Flash/Ruffle coerce the depth with ToInt32: NaN / Infinity -> 0 */
    int raw = rt_toint32(depth) + SCRIPT_DEPTH;
    Obj *old = clip_child_at(parent, raw);
    if (old) clip_remove(old);
    Obj *o = create_char(cid, parent, raw, name);
    Clip *c = CL(o);
    c->attached = 1;
    c->by_script = 1;
    if (ev) c->ev = ev;
    if (init.tag == V_OBJ) {
        Obj *ks = rt_keys_all(init);
        for (uint32_t i = 0; i < ks->len; i++) {
            Str *k = rt_intern(ks->elems[i].s);
            rt_set(vobj(o), k, rt_get(init, k));
        }
    }
    clip_insert(parent, o);
    construct(o);
    return o;
}

/* ---------- methods ---------- */
#define SELF_CLIP() \
    if (!is_clip(self)) return UNDEF; \
    Obj *o = self.o; \
    Clip *c = CL(o); \
    (void)c; (void)F
#define ARG(i) ((i) < argc ? argv[i] : UNDEF)

static V m_play(V self, int argc, const V *argv, Obj *F) { SELF_CLIP(); (void)argc; (void)argv; c->playing = 1; wake(o); return UNDEF; }
static V m_stop(V self, int argc, const V *argv, Obj *F) { SELF_CLIP(); (void)argc; (void)argv; c->playing = 0; return UNDEF; }
static V m_goto_play(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    int n = frame_arg(o, ARG(0));
    if (n < 1) return UNDEF;
    goto_frame(o, n);
    c->playing = 1;
    wake(o);
    return UNDEF;
}
static V m_goto_stop(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    int n = frame_arg(o, ARG(0));
    if (n < 1) return UNDEF;
    c->playing = 0;
    goto_frame(o, n);
    return UNDEF;
}
static V m_next_frame(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP(); (void)argc; (void)argv;
    c->playing = 0;
    if (c->fr < c->tot) goto_frame(o, c->fr + 1);
    return UNDEF;
}
static V m_prev_frame(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP(); (void)argc; (void)argv;
    c->playing = 0;
    if (c->fr > 1) goto_frame(o, c->fr - 1);
    return UNDEF;
}
static V m_get_depth(V self, int argc, const V *argv, Obj *F) { SELF_CLIP(); (void)argc; (void)argv; return vint(c->depth - SCRIPT_DEPTH); }
static V m_next_depth(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP(); (void)argc; (void)argv;
    int max = -1;
    for (uint32_t i = 0; i < c->nkids; i++) if (CL(c->kids[i])->depth - SCRIPT_DEPTH > max) max = CL(c->kids[i])->depth - SCRIPT_DEPTH;
    return vint(max + 1);
}
static V m_instance_at(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    float d = rt_tonum(ARG(0));
    if (!isfinite(d) || d != (int)d) return UNDEF;
    Obj *k = clip_child_at(o, (int)d + SCRIPT_DEPTH);
    return k ? vobj(k) : UNDEF;
}

static void insert_sorted(Clip *p, Obj *x) {
    uint32_t i = p->nkids;
    while (i > 0 && CL(p->kids[i - 1])->depth > CL(x)->depth) i--;
    kids_insert_at(p, i, x);
}

static V m_swap_depths(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    Obj *po = c->parent;
    if (!po) return UNDEF;
    Clip *p = CL(po);
    int depth;
    Obj *other = NULL;
    V t = ARG(0);
    if (is_clip(t)) {
        if (CL(t.o)->parent != po) return UNDEF;
        other = t.o;
        depth = CL(other)->depth;
    } else {
        float d = rt_tonum(t) + SCRIPT_DEPTH;
        if (!isfinite(d)) return UNDEF;
        depth = (int)d;
        other = clip_child_at(po, depth);
    }
    int mine = c->depth;
    kids_remove_at(p, (uint32_t)kids_index(p, o));
    if (other && other != o) {
        kids_remove_at(p, (uint32_t)kids_index(p, other));
        CL(other)->depth = mine;
        CL(other)->script_depth = 1;
        insert_sorted(p, other);
    }
    c->depth = depth;
    c->script_depth = 1;
    insert_sorted(p, o);
    clip_link(po);
    return UNDEF;
}

static V m_attach_movie(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    Prop *pr = rt_own(lib.export_map, rt_intern(rt_tostr(ARG(0))));
    if (!pr) return UNDEF;
    Obj *r = attach(o, pr->v.i, rt_intern(rt_tostr(ARG(1))), vnum(rt_tonum(ARG(2))), ARG(3), NULL);
    return r ? vobj(r) : UNDEF;
}

static V m_duplicate(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    if (!c->parent) return UNDEF;
    Obj *r = attach(c->parent, c->cid, rt_intern(rt_tostr(ARG(0))), vnum(rt_tonum(ARG(1))), ARG(2), c->ev);
    if (!r) return UNDEF;
    Clip *d = CL(r);
    memcpy(NF + d->n * NODE_WORDS + 8, NF + c->n * NODE_WORDS + 8, 14 * sizeof(float));
    NI[d->n * NODE_WORDS + 5] = NI[c->n * NODE_WORDS + 5];
    d->alpha = c->alpha;
    d->visible = c->visible;
    d->dec = 0;
    return vobj(r);
}

Obj *empty_child(Obj *o, Str *name, V depth) {
    Obj *k = clip_new(-1, o, rt_toint32(depth) + SCRIPT_DEPTH, name);
    Clip *kc = CL(k);
    kc->sp = -1;
    kc->tot = 1;
    kc->fr = 1;
    Obj *old = clip_child_at(o, kc->depth);
    if (old) clip_remove(old);
    clip_insert(o, k);
    kc->loaded = 1;
    kc->by_script = 1;
    return k;
}

static V m_create_empty(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    return vobj(empty_child(o, rt_intern(rt_tostr(ARG(0))), ARG(1)));
}

static V m_remove_movie(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP(); (void)argc; (void)argv;
    if (c->depth >= SCRIPT_DEPTH || c->script_depth || c->attached) clip_remove(o);
    return UNDEF;
}

static V m_unload_movie(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP(); (void)argc; (void)argv;
    for (int i = (int)c->nkids - 1; i >= 0; i--) clip_remove(c->kids[i]);
    c->sp = -1;
    c->tot = 1;
    c->playing = 0;
    NI[c->n * NODE_WORDS + 3] = K_CLIP;
    return UNDEF;
}

int clip_hit_point(Obj *o, float x, float y);   /* geom.c */
int clip_hit_clip(Obj *a, Obj *b);
void bounds_in(Obj *o, Obj *space, float out[4]);
void local_to_stage(Obj *o, float x, float y, float *ox, float *oy);

static V m_hit_test(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    V x = ARG(0);
    if (is_clip(x)) {
        if (CL(x.o)->removed || c->removed) return vbool(0);
        return vbool(clip_hit_clip(o, x.o));
    }
    if (x.tag == V_INT || x.tag == V_NUM || x.tag == V_STR) return vbool(clip_hit_point(o, rt_tonum(x), rt_tonum(ARG(1))));
    return vbool(0);
}

static V rect_obj(const float b[4]) {
    Obj *r = rt_obj_new(rt_object_proto);
    rt_own_set(r, rt_atomz("xMin"), vnum(b[0]));
    rt_own_set(r, rt_atomz("yMin"), vnum(b[1]));
    rt_own_set(r, rt_atomz("xMax"), vnum(b[2]));
    rt_own_set(r, rt_atomz("yMax"), vnum(b[3]));
    return vobj(r);
}

static V m_get_bounds(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    float b[4];
    V s = ARG(0);
    if (is_clip(s)) bounds_in(o, s.o, b);
    else bounds_of_clip(o, s.tag == V_UNDEF ? 2 : 1, b);
    return rect_obj(b);
}

static V m_local_to_global(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    V pt = ARG(0);
    if (!rt_truthy(pt)) return UNDEF;
    Str *kx = rt_atomz("x"), *ky = rt_atomz("y");
    float x, y;
    local_to_stage(o, rt_tonum(rt_get(pt, kx)), rt_tonum(rt_get(pt, ky)), &x, &y);
    rt_set(pt, kx, vnum(x));
    rt_set(pt, ky, vnum(y));
    return UNDEF;
}

static V m_global_to_local(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    V pt = ARG(0);
    if (!rt_truthy(pt)) return UNDEF;
    Str *kx = rt_atomz("x"), *ky = rt_atomz("y");
    float x, y;
    bounds_point_local(o, rt_tonum(rt_get(pt, kx)), rt_tonum(rt_get(pt, ky)), &x, &y);
    rt_set(pt, kx, vnum(x));
    rt_set(pt, ky, vnum(y));
    return UNDEF;
}

V player_drag = {.tag = V_UNDEF};
static V m_start_drag(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    Obj *d = rt_obj_new(NULL);
    rt_own_set(d, rt_atomz("clip"), self);
    rt_own_set(d, rt_atomz("lock"), vbool(rt_truthy(ARG(0))));
    rt_own_set(d, rt_atomz("l"), ARG(1));
    rt_own_set(d, rt_atomz("t"), ARG(2));
    rt_own_set(d, rt_atomz("r"), ARG(3));
    rt_own_set(d, rt_atomz("b"), ARG(4));
    player_drag = vobj(d);
    return UNDEF;
}
static V m_stop_drag(V self, int argc, const V *argv, Obj *F) { (void)self; (void)argc; (void)argv; (void)F; player_drag = UNDEF; return UNDEF; }

static V m_set_mask(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    int32_t *ni = NI + c->n * NODE_WORDS;
    if (c->mask_clip) NI[CL(c->mask_clip)->n * NODE_WORDS + 5] &= ~F_HIDDEN_MASK;
    V m = ARG(0);
    if (is_clip(m)) {
        ni[5] |= F_MASKED;
        ni[6] = CL(m.o)->n;
        NI[CL(m.o)->n * NODE_WORDS + 5] |= F_HIDDEN_MASK;
        c->mask_clip = m.o;
    } else {
        ni[5] &= ~F_MASKED;
        c->mask_clip = NULL;
    }
    return UNDEF;
}

static V m_bytes(V self, int argc, const V *argv, Obj *F) { (void)self; (void)argc; (void)argv; (void)F; return vint(1000); }
static V m_swf_version(V self, int argc, const V *argv, Obj *F) { (void)self; (void)argc; (void)argv; (void)F; return vint(8); }
static V m_nop(V self, int argc, const V *argv, Obj *F) { (void)self; (void)argc; (void)argv; (void)F; return UNDEF; }
static V m_attach_bitmap(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP();
    bitmap_attach(o, ARG(0), ARG(1));
    return UNDEF;
}
static V m_to_string(V self, int argc, const V *argv, Obj *F) {
    SELF_CLIP(); (void)argc; (void)argv;
    Str *s = rt_atomz("");
    for (Obj *x = o; x && x != player.root; x = CL(x)->parent) s = rt_concat(rt_concat(rt_atomz("."), CL(x)->name), s);
    return vstr(rt_concat(rt_atomz("_level0"), s));
}

/* MovieClip constructor value ($G.MovieClip / Button): `new MovieClip()` is never used by the game */
static V movieclip_ctor(V self, int argc, const V *argv, Obj *F) { (void)self; (void)argc; (void)argv; (void)F; return UNDEF; }
V movieclip_class;

void clip_runtime_init(void) {
    k_parent_atom = rt_atomz("_parent");
    for (int i = 1; i < B_COUNT; i++) rt_set_bid(rt_atomz(bid_names[i]), (unsigned)i);
    NI = calloc(MAX_NODES, NODE_WORDS * 4);
    NF = (float *)NI;
    free_nodes = malloc(sizeof(int32_t) * MAX_NODES);
    nodes_data = (uint8_t *)NI;
    nodes_size = (size_t)MAX_NODES * NODE_WORDS * 4;
    nodes_count = 0;
    float *tf = (float *)node_template;
    node_template[0] = node_template[1] = node_template[2] = -1;
    node_template[5] = F_VISIBLE;
    tf[8] = tf[11] = 1;
    tf[14] = tf[15] = tf[16] = tf[17] = 1;

    Obj *display_base = rt_obj_new(rt_object_proto);
    clip_proto = rt_obj_new(display_base);
    static const struct { const char *name; NativeFn fn; } methods[] = {
        {"play", m_play}, {"stop", m_stop}, {"gotoAndPlay", m_goto_play}, {"gotoAndStop", m_goto_stop},
        {"nextFrame", m_next_frame}, {"prevFrame", m_prev_frame}, {"getDepth", m_get_depth},
        {"getNextHighestDepth", m_next_depth}, {"getInstanceAtDepth", m_instance_at}, {"swapDepths", m_swap_depths},
        {"attachMovie", m_attach_movie}, {"duplicateMovieClip", m_duplicate}, {"createEmptyMovieClip", m_create_empty},
        {"removeMovieClip", m_remove_movie}, {"unloadMovie", m_unload_movie}, {"loadMovie", m_nop},
        {"hitTest", m_hit_test}, {"getBounds", m_get_bounds}, {"getRect", m_get_bounds},
        {"localToGlobal", m_local_to_global}, {"globalToLocal", m_global_to_local}, {"startDrag", m_start_drag},
        {"stopDrag", m_stop_drag}, {"setMask", m_set_mask}, {"getBytesLoaded", m_bytes}, {"getBytesTotal", m_bytes},
        {"getSWFVersion", m_swf_version}, {"attachAudio", m_nop}, {"attachBitmap", m_attach_bitmap},
        {"beginFill", m_nop}, {"beginGradientFill", m_nop}, {"lineStyle", m_nop}, {"moveTo", m_nop}, {"lineTo", m_nop},
        {"curveTo", m_nop}, {"endFill", m_nop}, {"clear", m_nop}, {"createTextField", m_nop}, {"getURL", m_nop},
        {"setFocus", m_nop}, {"toString", m_to_string}};
    for (unsigned i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) js_def(clip_proto, methods[i].name, methods[i].fn);
    /* The class: MovieClip.prototype is clip_proto (scripts may add methods to it). */
    Obj *cls = rt_func_new(movieclip_ctor, rt_atomz("MovieClip"), 0);
    rt_own_set(cls, rt_atomz("prototype"), vobj(clip_proto));
    movieclip_class = vobj(cls);
    rt_root(&movieclip_class);
    rt_root(&player_drag);
    rt_root(&player.G);
    rt_root(&player.quality);
    player.quality = vstr(rt_atomz("HIGH"));
    player.mouse_x = 400;
    player.mouse_y = 300;
}
