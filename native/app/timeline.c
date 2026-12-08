/* Timelines, the action queue and the per-frame advance: game/flash.js runAction..frameArg, tick, wake, advanceTree,
   createRoot/startRoot. Same order of effects as the JS (the reference validated against Ruffle). */
#include "clip.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void (*frame_sound_hook)(int sound, Obj *clip);
static V root_v;

/* ---------- integer hash map (uint32 key -> int32 value) ---------- */
typedef struct { uint32_t *k; int32_t *v; uint32_t cap, n; } IntMap;

static int imap_get(const IntMap *m, uint32_t key, int32_t *out) {
    if (!m->cap) return 0;
    uint32_t mask = m->cap - 1, i = (key * 2654435761u) & mask;
    for (;;) {
        if (m->k[i] == key + 1) { *out = m->v[i]; return 1; }
        if (!m->k[i]) return 0;
        i = (i + 1) & mask;
    }
}

static void imap_put(IntMap *m, uint32_t key, int32_t val);
static void imap_grow(IntMap *m) {
    IntMap n = {0};
    n.cap = m->cap ? m->cap * 2 : 256;
    n.k = calloc(n.cap, sizeof(uint32_t));
    n.v = calloc(n.cap, sizeof(int32_t));
    for (uint32_t i = 0; i < m->cap; i++) if (m->k[i]) imap_put(&n, m->k[i] - 1, m->v[i]);
    free(m->k);
    free(m->v);
    *m = n;
}

static void imap_put(IntMap *m, uint32_t key, int32_t val) {
    if ((m->n + 1) * 2 > m->cap) imap_grow(m);
    uint32_t mask = m->cap - 1, i = (key * 2654435761u) & mask;
    while (m->k[i] && m->k[i] != key + 1) i = (i + 1) & mask;
    if (!m->k[i]) m->n++;
    m->k[i] = key + 1;
    m->v[i] = val;
}

/* ---------- script tables (CF2AS.f / CF2AS.c) ---------- */
static IntMap frame_scripts;   /* cid << 14 | frame -> index in js_table_f */
static IntMap place_events;    /* hash of parent cid, frame, depth -> index in ev_sets */
static EvSet *ev_sets;
static int n_ev_sets;

static uint32_t place_key(int cid, int frame, int depth) {
    return (uint32_t)cid * 73856093u ^ (uint32_t)frame * 19349663u ^ (uint32_t)depth * 83492791u;
}

/* Place-event keys can collide in the hash: keep the triple to check. */
static int32_t *ev_triples;

static void tables_init(void) {
    for (int i = 0; js_table_f[i].key; i++) {
        int cid, fr;
        if (sscanf(js_table_f[i].key, "%d:%d", &cid, &fr) == 2) imap_put(&frame_scripts, (uint32_t)cid << 14 | (uint32_t)fr, i);
    }
    int total = 0;
    for (int i = 0; js_table_c[i].key; i++) total++;
    ev_sets = calloc((size_t)total + 1, sizeof(EvSet));
    ev_triples = calloc((size_t)total * 3 + 3, sizeof(int32_t));
    for (int i = 0; js_table_c[i].key;) {
        int j = i;
        while (js_table_c[j].key && strcmp(js_table_c[j].key, js_table_c[i].key) == 0) j++;
        int cid, fr, d;
        if (sscanf(js_table_c[i].key, "%d:%d:%d", &cid, &fr, &d) == 3) {
            ev_sets[n_ev_sets].first = &js_table_c[i];
            ev_sets[n_ev_sets].count = j - i;
            ev_triples[n_ev_sets * 3] = cid;
            ev_triples[n_ev_sets * 3 + 1] = fr;
            ev_triples[n_ev_sets * 3 + 2] = d;
            uint32_t key = place_key(cid, fr, d);
            int32_t prev;
            while (imap_get(&place_events, key, &prev)) key++;   /* linear chain of colliding keys */
            imap_put(&place_events, key, n_ev_sets);
            n_ev_sets++;
        }
        i = j;
    }
}

static const EvSet *place_ev(int cid, int frame, int depth) {
    uint32_t key = place_key(cid, frame, depth);
    int32_t idx;
    while (imap_get(&place_events, key, &idx)) {
        if (ev_triples[idx * 3] == cid && ev_triples[idx * 3 + 1] == frame && ev_triples[idx * 3 + 2] == depth) return &ev_sets[idx];
        key++;
    }
    return NULL;
}

/* ---------- errors ---------- */
typedef struct { const char *where, *msg; int cid, fr, n; } ErrRec;
static ErrRec errs[256];
static int nerrs;

void report_error(const char *where, int cid, int fr, const char *msg) {
    for (int i = 0; i < nerrs; i++) {
        ErrRec *e = &errs[i];
        if (e->where == where && e->msg == msg && e->cid == cid && e->fr == fr) {
            if (e->n++ < 3) printf("CF2_SCRIPT_ERROR %s %d:%d: %s\n", where, cid, fr, msg);
            return;
        }
    }
    if (nerrs < 256) errs[nerrs++] = (ErrRec){where, msg, cid, fr, 1};
    printf("CF2_SCRIPT_ERROR %s %d:%d: %s\n", where, cid, fr, msg);
}

/* ---------- action queue ---------- */
typedef struct {
    Obj *clip;
    NativeFn raw;   /* a CF2AS function (no environment) */
    V fn;           /* or a function value (onEnterFrame, onUnload...) */
    V self;
    const char *where;
    int unload;
} Action;

static Action *q;
static uint32_t q_len, q_cap, q_head;

void queue_action(Obj *clip, NativeFn raw, V fn, const char *where, V self, int unload) {
    if (q_len == q_cap) {
        q_cap = q_cap ? q_cap * 2 : 256;
        q = realloc(q, sizeof(Action) * q_cap);
    }
    q[q_len++] = (Action){clip, raw, fn, self, where, unload};
}

static void run_action(Action a) {
    Clip *c = CL(a.clip);
    if (c->removed && !a.unload) return;
    V arg = vobj(a.clip);
    V self = a.self.tag == V_UNDEF || a.self.tag == V_NULL ? arg : a.self;
    JsTry t;
    t.prev = js_try_top;
    js_try_top = &t;
    js_loop_reset();
    if (!setjmp(t.jb)) {
        if (a.raw) a.raw(self, 1, &arg, NULL);
        else js_call(a.fn, self, 1, &arg);
    } else {
        report_error(a.where, c->cid, c->fr, t.msg);
    }
    js_try_top = t.prev;
}

void run_actions(void) {
    while (q_head < q_len) {
        Action a = q[q_head++];
        run_action(a);
    }
    q_len = q_head = 0;
}

/* ---------- placement ---------- */
static void set_matrix_from_table(Clip *c, int mi) {
    memcpy(NF + c->n * NODE_WORDS + 8, lib.matrices + mi * 6, 6 * sizeof(float));
    c->dec = 0;
}

static void set_cx_from_table(Clip *c, int ci) {
    int32_t *o = NI + c->n * NODE_WORDS;
    float *f = NF + c->n * NODE_WORDS;
    if (ci < 0) {
        o[5] &= ~F_HASCX;
        f[14] = f[15] = f[16] = f[17] = 1;
        f[18] = f[19] = f[20] = f[21] = 0;
        return;
    }
    memcpy(f + 14, lib.cx + ci * 8, 8 * sizeof(float));
    o[5] |= F_HASCX;
    c->alpha = lib.cx[ci * 8 + 3] * 100;
}

static void enter_frame(Obj *clip, int frame);

/* construct: initialize/construct, onClipEvent(load), then the clip's frame-1 actions */
void construct(Obj *o) {
    Clip *c = CL(o);
    NativeFn f;
    if ((f = ev_get(c->ev, "construct"))) queue_action(o, f, UNDEF, "construct", vobj(o), 0);
    if ((f = ev_get(c->ev, "load"))) queue_action(o, f, UNDEF, "load", vobj(o), 0);
    if (c->sp >= 0) enter_frame(o, 1);
    c->loaded = 1;
}

static void replace_shape(Obj *po, Obj *child, const int32_t *O, int k, int nt, int frame) {
    Clip *p = CL(po), *c = CL(child);
    int32_t flags = O[k], cid = O[k + 2], *o = NI + c->n * NODE_WORDS;
    float *of = NF + c->n * NODE_WORDS;
    Prop *pr = rt_own(po, c->name);
    if (pr && pr->v.tag == V_OBJ && pr->v.o == child) rt_delete(vobj(po), c->name);
    int32_t words[14];
    memcpy(words, o + 8, sizeof(words));
    int32_t keep_cx = o[5] & F_HASCX;
    int32_t up = o[0], next = o[2], d = o[7];
    /* NODE_TEMPLATE */
    memset(o, 0, NODE_WORDS * 4);
    o[0] = o[1] = o[2] = -1;
    o[5] = F_VISIBLE;
    of[8] = of[11] = 1;
    of[14] = of[15] = of[16] = of[17] = 1;
    o[0] = up;
    o[2] = next;
    o[7] = d;
    o[3] = nt == T_MORPH ? K_MORPH : K_SHAPE;
    o[4] = cid;
    memcpy(o + 8, words, sizeof(words));
    o[5] |= keep_cx;
    c->cid = cid;
    if (flags & 2048) c->name = lib.strings[O[k + 6]];
    else {
        char b[24];
        memcpy(b, "instance", 8);
        c->name = rt_atom_weak(b, 8 + (size_t)rt_itoa(cf2_instance_counter(), b + 8));
    }
    c->born = player.frame_count;
    c->pf = frame;
    c->alpha = 100;
    c->quiet = 0;
    c->dec = 0;
    if (flags & 1024) set_matrix_from_table(c, O[k + 3]);
    if (flags & 512) set_cx_from_table(c, O[k + 4]);
    if (flags & 8192) of[22] = O[k + 5] / 65535.0f;
    if (flags & 4096) { o[5] |= F_MASK; o[6] = O[k + 7]; }
    if ((O[k + 8] & 255) == 8) o[5] |= F_ADD;
    if (flags & 16384) o[23] = O[k + 8] >> 8;
    wake(po);
    if (c->name && c->name->len) {
        int has = rt_has(vobj(po), c->name);
        V cur = has ? rt_get(vobj(po), c->name) : UNDEF;
        if (!(has && !is_clip(cur))) rt_set(vobj(po), c->name, vobj(child));
    }
    if (flags & 256) {
        const EvSet *ev = place_ev(p->cid, frame, O[k + 1]);
        if (ev) c->ev = ev;
    }
    construct(child);
}

static void apply_place(Obj *po, int op, int frame) {
    const int32_t *O = lib.ops;
    int k = op * 9;
    int32_t flags = O[k], depth = O[k + 1], kind = flags & 255;
    Obj *child = clip_child_at(po, depth);
    if (kind == OP_REMOVE) {
        if (child && !CL(child)->script_depth && !CL(child)->by_script) clip_remove(child);
        return;
    }
    if (kind == OP_PLACE || (kind == OP_REPLACE && (!child || CL(child)->cid != O[k + 2]))) {
        if (kind == OP_REPLACE && child && CL(child)->shape && !CL(child)->frozen && !CL(child)->ev) {
            int nt = char_type(O[k + 2]);
            if (nt == T_SHAPE || nt == T_MORPH) {
                replace_shape(po, child, O, k, nt, frame);
                return;
            }
        }
        int keep = 0;
        int32_t keep_cx = 0, words[14];
        if (child) {
            if (kind == OP_REPLACE) {
                int32_t *ko = NI + CL(child)->n * NODE_WORDS;
                memcpy(words, ko + 8, sizeof(words));
                keep_cx = ko[5] & F_HASCX;
                keep = 1;
            }
            clip_remove(child);
        }
        Str *name = flags & 2048 ? lib.strings[O[k + 6]] : NULL;
        child = create_char(O[k + 2], po, depth, name);
        Clip *c = CL(child);
        c->pf = frame;
        int32_t *no = NI + c->n * NODE_WORDS;
        float *nf = NF + c->n * NODE_WORDS;
        if (keep) {
            memcpy(no + 8, words, sizeof(words));
            no[5] |= keep_cx;
        }
        if (flags & 1024) set_matrix_from_table(c, O[k + 3]);
        if (flags & 512) set_cx_from_table(c, O[k + 4]);
        if (flags & 8192) nf[22] = O[k + 5] / 65535.0f;
        if (flags & 4096) { no[5] |= F_MASK; no[6] = O[k + 7]; }
        if ((O[k + 8] & 255) == 8) no[5] |= F_ADD;
        if (flags & 16384) no[23] = O[k + 8] >> 8;
        clip_insert(po, child);
        if (flags & 256) {
            const EvSet *ev = place_ev(CL(po)->cid, frame, depth);
            if (ev) c->ev = ev;
        }
        construct(child);
        return;
    }
    if (!child) return;
    Clip *c = CL(child);
    float *nf = NF + c->n * NODE_WORDS;
    if (c->scripted) {
        if (flags & 8192) nf[22] = O[k + 5] / 65535.0f;
        return;
    }
    if (flags & 1024) set_matrix_from_table(c, O[k + 3]);
    if (flags & 512) set_cx_from_table(c, O[k + 4]);
    if (flags & 8192) nf[22] = O[k + 5] / 65535.0f;
    if (flags & 16384) NI[c->n * NODE_WORDS + 23] = O[k + 8] >> 8;
}

static int run_frame_ops(Obj *o, int frame) {
    int f = (lib.sprites[CL(o)->sp * 4 + 1] + frame - 1) * 5;
    int start = lib.frames[f], count = lib.frames[f + 1];
    for (int i = 0; i < count; i++) apply_place(o, start + i, frame);
    return f;
}

static void frame_extras(Obj *o, int frame, int f) {
    Clip *c = CL(o);
    if (lib.frames[f + 2] & 1) {
        int32_t idx;
        if (imap_get(&frame_scripts, (uint32_t)c->cid << 14 | (uint32_t)frame, &idx))
            queue_action(o, js_table_f[idx].fn, UNDEF, "frame", vobj(o), 0);
    }
    int sc = lib.frames[f + 4];
    if (sc && frame_sound_hook) {
        int ss = lib.frames[f + 3];
        for (int i = 0; i < sc; i++) frame_sound_hook(lib.framesounds[ss + i], o);
    }
}

/* The frame's own actions run before the load events and first-frame actions of children it places. */
static void extras_before_born(Obj *o, int frame, int f, uint32_t mark) {
    if (q_len == mark) {
        frame_extras(o, frame, f);
        return;
    }
    uint32_t nb = q_len - mark;
    Action stack_born[16];
    Action *born = nb <= 16 ? stack_born : malloc(sizeof(Action) * nb);
    memcpy(born, q + mark, sizeof(Action) * nb);
    q_len = mark;
    frame_extras(o, frame, f);
    for (uint32_t i = 0; i < nb; i++) queue_action(born[i].clip, born[i].raw, born[i].fn, born[i].where, born[i].self, born[i].unload);
    if (born != stack_born) free(born);
}

static void enter_frame(Obj *o, int frame) {
    CL(o)->fr = frame;
    uint32_t mark = q_len;
    int f = run_frame_ops(o, frame);
    extras_before_born(o, frame, f, mark);
}

/* ---------- goto: cached from-scratch states, checkpoints every CP frames ---------- */
#define CP 64
#define GOTO_CACHE_MAX 160

typedef struct { int32_t depth, cid, pf, first, m, cx, r, i; } GEnt;
typedef struct { GEnt *e; int n, cap; } GState;

static int gs_find(const GState *s, int depth, int *pos) {
    int lo = 0, hi = s->n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (s->e[mid].depth == depth) { *pos = mid; return 1; }
        if (s->e[mid].depth < depth) lo = mid + 1;
        else hi = mid - 1;
    }
    *pos = lo;
    return 0;
}

static GEnt *gs_insert(GState *s, int pos) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 16;
        s->e = realloc(s->e, sizeof(GEnt) * (size_t)s->cap);
    }
    memmove(s->e + pos + 1, s->e + pos, sizeof(GEnt) * (size_t)(s->n - pos));
    s->n++;
    return &s->e[pos];
}

static void scan_frames(GState *st, int base, int from, int to) {
    const int32_t *O = lib.ops, *Fr = lib.frames;
    for (int fr = from; fr <= to; fr++) {
        int f = (base + fr - 1) * 5;
        int start = Fr[f], count = Fr[f + 1];
        for (int i = 0; i < count; i++) {
            int op = start + i, k = op * 9, flags = O[k], depth = O[k + 1], kind = flags & 255, pos;
            int found = gs_find(st, depth, &pos);
            if (kind == OP_REMOVE) {
                if (found) {
                    memmove(st->e + pos, st->e + pos + 1, sizeof(GEnt) * (size_t)(st->n - pos - 1));
                    st->n--;
                }
                continue;
            }
            GEnt *e = found ? &st->e[pos] : NULL;
            if (kind == OP_PLACE || (kind == OP_REPLACE && (!e || e->cid != O[k + 2]))) {
                GEnt old = e ? *e : (GEnt){0};
                int has_old = kind == OP_REPLACE && e;
                if (!e) e = gs_insert(st, pos);
                *e = (GEnt){depth, O[k + 2], fr, op, has_old ? old.m : -1, has_old ? old.cx : -1, has_old ? old.r : -1, 0};
            }
            if (!e) continue;
            if (flags & 1024) e->m = op;
            if (flags & 512) e->cx = op;
            if (flags & 8192) e->r = op;
        }
    }
}

static GState *gs_clone(const GState *src) {
    GState *s = calloc(1, sizeof(GState));
    if (src && src->n) {
        s->cap = s->n = src->n;
        s->e = malloc(sizeof(GEnt) * (size_t)s->n);
        memcpy(s->e, src->e, sizeof(GEnt) * (size_t)s->n);
    }
    return s;
}

static void gs_free(GState *s) {
    if (!s) return;
    free(s->e);
    free(s);
}

static IntMap cp_index;          /* sp * 8192 + c -> index in cp_states */
static GState **cp_states;
static int n_cp, cap_cp;

static GState *cp_get(uint32_t key) {
    int32_t i;
    return imap_get(&cp_index, key, &i) ? cp_states[i] : NULL;
}

static void cp_put(uint32_t key, GState *s) {
    if (n_cp == cap_cp) {
        cap_cp = cap_cp ? cap_cp * 2 : 256;
        cp_states = realloc(cp_states, sizeof(GState *) * (size_t)cap_cp);
    }
    cp_states[n_cp] = s;
    imap_put(&cp_index, key, n_cp++);
}

static GState *checkpoint(int sp, int base, int c) {
    if (c <= 0) return NULL;
    uint32_t key = (uint32_t)sp * 8192u + (uint32_t)c;
    GState *hit = cp_get(key);
    if (hit) return hit;
    int k = c - CP;
    while (k > 0 && !cp_get((uint32_t)sp * 8192u + (uint32_t)k)) k -= CP;
    GState *st = gs_clone(k > 0 ? cp_get((uint32_t)sp * 8192u + (uint32_t)k) : NULL);
    for (int cc = k + CP; cc <= c; cc += CP) {
        scan_frames(st, base, cc - CP + 1, cc);
        cp_put((uint32_t)sp * 8192u + (uint32_t)cc, gs_clone(st));
    }
    gs_free(st);
    return cp_get(key);
}

static GState *build_state(int sp, int base, int target) {
    int c = target / CP * CP;
    GState *st = gs_clone(checkpoint(sp, base, c));
    scan_frames(st, base, c + 1, target);
    for (int i = 0; i < st->n; i++) st->e[i].i = i;
    return st;
}

typedef struct { uint32_t key; uint32_t stamp; GState *st; } GotoEnt;
static GotoEnt goto_cache[GOTO_CACHE_MAX];
static int goto_n;
static uint32_t goto_stamp;

static GState *goto_lookup(int sp, int base, int target) {
    uint32_t key = (uint32_t)sp * 8192u + (uint32_t)target;
    for (int i = 0; i < goto_n; i++)
        if (goto_cache[i].key == key) {
            goto_cache[i].stamp = ++goto_stamp;
            return goto_cache[i].st;
        }
    GState *st = build_state(sp, base, target);
    int slot = goto_n;
    if (goto_n >= GOTO_CACHE_MAX) {
        slot = 0;
        for (int i = 1; i < goto_n; i++) if (goto_cache[i].stamp < goto_cache[slot].stamp) slot = i;
        gs_free(goto_cache[slot].st);
    } else goto_n++;
    goto_cache[slot] = (GotoEnt){key, ++goto_stamp, st};
    return st;
}

static void apply_final(Clip *c, const GEnt *e) {
    const int32_t *O = lib.ops;
    if (e->m >= 0) set_matrix_from_table(c, O[e->m * 9 + 3]);
    if (e->cx >= 0) set_cx_from_table(c, O[e->cx * 9 + 4]);
    if (e->r >= 0) NF[c->n * NODE_WORDS + 22] = O[e->r * 9 + 5] / 65535.0f;
}

static Obj **goto_keep;
static int goto_keep_cap;

void goto_frame(Obj *o, int target) {
    Clip *c = CL(o);
    if (c->sp < 0) return;
    if (target < 1) target = 1;
    if (target > c->tot) target = c->tot;
    int cur = c->fr;
    if (target == cur) return;
    if (target == cur + 1) {
        enter_frame(o, target);
        return;
    }
    int base = lib.sprites[c->sp * 4 + 1];
    GState *st = goto_lookup(c->sp, base, target);
    Obj **keep = goto_keep;
    int keep_cap = goto_keep_cap;
    goto_keep = NULL;
    goto_keep_cap = 0;
    if (keep_cap < st->n) {
        free(keep);
        keep_cap = st->n + 16;
        keep = malloc(sizeof(Obj *) * (size_t)keep_cap);
    }
    for (int i = 0; i < st->n; i++) keep[i] = NULL;
    for (int i = (int)c->nkids - 1; i >= 0; i--) {
        Obj *k = c->kids[i];
        Clip *kc = CL(k);
        if (kc->depth >= SCRIPT_DEPTH || kc->script_depth || kc->by_script) continue;
        int pos;
        GEnt *e = gs_find(st, kc->depth, &pos) ? &st->e[pos] : NULL;
        if (!e || e->cid != kc->cid || e->pf != kc->pf) clip_remove(k);
        else keep[e->i] = k;
    }
    c->fr = target;
    uint32_t mark = q_len;
    for (int i = 0; i < st->n; i++) {
        const GEnt *e = &st->e[i];
        Obj *k = keep[i];
        if (k && !CL(k)->removed) {
            if (!CL(k)->scripted) apply_final(CL(k), e);
        } else {
            apply_place(o, e->first, e->pf);
            if ((e->m != e->first && e->m >= 0) || (e->cx != e->first && e->cx >= 0) || (e->r != e->first && e->r >= 0)) {
                Obj *ch = clip_child_at(o, e->depth);
                if (ch && !CL(ch)->scripted) apply_final(CL(ch), e);
                else if (ch && e->r > e->first) NF[CL(ch)->n * NODE_WORDS + 22] = lib.ops[e->r * 9 + 5] / 65535.0f;
            }
        }
    }
    free(goto_keep);
    goto_keep = keep;
    goto_keep_cap = keep_cap;
    int f = (base + target - 1) * 5;
    extras_before_born(o, target, f, mark);
}

Obj *sprite_labels(int sp);

static Str *ascii_lower(Str *s) {
    char buf[256];
    if (s->len >= sizeof buf) return s;
    for (uint32_t i = 0; i < s->len; i++) {
        char ch = s->s[i];
        buf[i] = ch >= 'A' && ch <= 'Z' ? (char)(ch + 32) : ch;
    }
    return rt_atom(buf, s->len);
}

/* Ruffle/Flash goto semantics: an integer is a frame (0 counts as 1, negative is ignored); anything else is coerced to
   a string, a frame number only when it is all digits, else a label (case-insensitive). Unresolved -> -1. */
int frame_arg(Obj *o, V f) {
    if (f.tag == V_INT) return f.i < 0 ? -1 : (f.i ? f.i : 1);
    Str *s = rt_tostr(f);
    if (s->len && s->s[0] >= '0' && s->s[0] <= '9') {
        uint32_t i = 1;
        while (i < s->len && s->s[i] >= '0' && s->s[i] <= '9') i++;
        if (i == s->len) {
            float v = rt_strnum(s);
            if (v > 2147483647.0f) return 2147483647;
            return (int)v ? (int)v : 1;
        }
    }
    int sp = CL(o)->sp;
    if (sp < 0) return -1;
    Obj *labs = sprite_labels(sp);
    Str *k = rt_intern(s);
    Prop *p = rt_own(labs, k);
    if (p) return p->v.i;
    Obj *low = lib.label_lower[sp];
    if (!low) {
        low = lib.label_lower[sp] = rt_obj_new(NULL);
        rt_pin(low);
        Obj *ks = rt_keys_all(vobj(labs));
        for (uint32_t i = 0; i < ks->len; i++) {
            Str *lk = ascii_lower(ks->elems[i].s);
            if (!rt_own(low, lk)) rt_own_set(low, lk, rt_own(labs, rt_intern(ks->elems[i].s))->v);
        }
    }
    p = rt_own(low, ascii_lower(k));
    return p ? p->v.i : -1;
}

/* ---------- per-frame advance ---------- */
static int frame_now;

static int advance_tree(Obj *o) {
    Clip *c = CL(o);
    if (c->removed || (c->born == frame_now && o != player.root)) return 0;
    int quiet = c->loaded == 1;
    if (quiet) {
        NativeFn ef = ev_get(c->ev, "enterFrame");
        if (ef) {
            queue_action(o, ef, UNDEF, "enterFrame", vobj(o), 0);
            quiet = 0;
        }
        if (c->oef.tag != V_UNDEF) {
            queue_action(o, NULL, c->oef, "onEnterFrame", vobj(o), 0);
            quiet = 0;
        }
    }
    if (c->playing && c->tot > 1 && c->sp >= 0) {
        goto_frame(o, c->fr >= c->tot ? 1 : c->fr + 1);
        quiet = 0;
    }
    for (int i = (int)c->nkids - 1; i >= 0; i--) {
        if ((uint32_t)i >= c->nkids) continue;   /* the list shrank under us (a remove during goto) */
        Obj *k = c->kids[i];
        Clip *kc = CL(k);
        if (kc->quiet) continue;
        if (kc->sp >= 0 || kc->ev || kc->oef.tag != V_UNDEF || kc->nkids) {
            if (!advance_tree(k)) quiet = 0;
        } else kc->quiet = 1;
    }
    if (quiet && o != player.root) c->quiet = 1;
    return quiet;
}

void tick(void) {
    frame_now = ++player.frame_count;
    advance_tree(player.root);
    run_actions();
    text_sync_all();
    intervals_tick();
}

/* Unfinished actions hold clips and functions across a collection only if something queues outside a tick. */
static void timeline_mark(void) {
    for (uint32_t i = q_head; i < q_len; i++) {
        rt_gc_mark_value(vobj(q[i].clip));
        rt_gc_mark_value(q[i].fn);
        rt_gc_mark_value(q[i].self);
    }
}

static void (*mark_fns[16])(void);
static int n_mark_fns;
void gc_add_mark(void (*fn)(void)) { if (n_mark_fns < 16) mark_fns[n_mark_fns++] = fn; }
static void gc_mark_all(void) {
    timeline_mark();
    for (int i = 0; i < n_mark_fns; i++) mark_fns[i]();
}

Obj *create_root(void) {
    static int once;
    if (!once) {
        once = 1;
        tables_init();
        rt_root(&root_v);
        rt_gc_mark_hook = gc_mark_all;
    }
    Obj *root = clip_new(0, NULL, 0, rt_atomz("_level0"));
    CL(root)->loaded = 1;
    player.root = root;
    root_v = vobj(root);
    return root;
}

void start_root(void) {
    enter_frame(player.root, 1);
    run_actions();
}
