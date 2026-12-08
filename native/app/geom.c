/* Geometry: game/flash.js worldMatrix, boundsRec/btnBounds/charBounds, bounds, emptyBounds, boundsIn, localToStage,
   globalToLocalPoint and MovieClip.hitTest. Plain clips go to the FlashStage core (fs_core_bounds / hit_clips). */
#include <math.h>

#include "clip.h"
#include "fs.h"
#include "text.h"

static void world_matrix6(Obj *clip, float m[6]) {
    float a = 1, b = 0, c = 0, d = 1, tx = 0, ty = 0;
    for (Obj *k = clip; k && k != player.root; k = CL(k)->parent) {
        const float *o = NF + CL(k)->n * NODE_WORDS + 8;
        float ka = o[0], kb = o[1], kc = o[2], kd = o[3], ktx = o[4], kty = o[5];
        float na = ka * a + kc * b, nb = kb * a + kd * b, nc = ka * c + kc * d, nd = kb * c + kd * d;
        float ntx = ka * tx + kc * ty + ktx, nty = kb * tx + kd * ty + kty;
        a = na; b = nb; c = nc; d = nd; tx = ntx; ty = nty;
    }
    m[0] = a; m[1] = b; m[2] = c; m[3] = d; m[4] = tx; m[5] = ty;
}

void world_matrix_of(Obj *clip, float m[6]) { world_matrix6(clip, m); }

static void grow_box(float a, float b, float c, float d, float tx, float ty, float x0, float y0, float x1, float y1, float *out) {
    float px[4] = {a * x0 + c * y0 + tx, a * x1 + c * y0 + tx, a * x0 + c * y1 + tx, a * x1 + c * y1 + tx};
    float py[4] = {b * x0 + d * y0 + ty, b * x1 + d * y0 + ty, b * x0 + d * y1 + ty, b * x1 + d * y1 + ty};
    for (int i = 0; i < 4; i++) {
        if (px[i] < out[0]) out[0] = px[i];
        if (py[i] < out[1]) out[1] = py[i];
        if (px[i] > out[2]) out[2] = px[i];
        if (py[i] > out[3]) out[3] = py[i];
    }
}

static void char_bounds(int cid, float a, float b, float c, float d, float tx, float ty, float *out, int depth) {
    int type = char_type(cid);
    if (depth > 8) return;
    if (type == T_SHAPE || type == T_TEXT || type == T_MORPH || type == T_EDIT) {
        const float *B = lib.bounds + cid * 4;
        float x0 = B[0], y0 = B[1], x1 = B[2], y1 = B[3];
        if (type == T_EDIT) {
            const float *e = lib.edittext + char_index(cid) * 16;
            x0 = e[0]; y0 = e[1]; x1 = e[2]; y1 = e[3];
        }
        grow_box(a, b, c, d, tx, ty, x0, y0, x1, y1, out);
    } else if (type == T_SPRITE) {
        int sp = char_index(cid);
        const int32_t *Fr = lib.frames, *O = lib.ops;
        const float *M = lib.matrices;
        int f = lib.sprites[sp * 4 + 1] * 5;
        int start = Fr[f], count = Fr[f + 1];
        for (int i = 0; i < count; i++) {
            int k = (start + i) * 9;
            if ((O[k] & 255) != OP_PLACE) continue;
            float ka = 1, kb = 0, kc = 0, kd = 1, ktx = 0, kty = 0;
            if (O[k] & 1024) {
                const float *m = M + O[k + 3] * 6;
                ka = m[0]; kb = m[1]; kc = m[2]; kd = m[3]; ktx = m[4]; kty = m[5];
            }
            char_bounds(O[k + 2], a * ka + c * kb, b * ka + d * kb, a * kc + c * kd, b * kc + d * kd, a * ktx + c * kty + tx,
                        b * ktx + d * kty + ty, out, depth + 1);
        }
    }
}

int btn_index(Obj *clip);   /* buttons.c */

static void btn_bounds(Obj *clip, float a, float b, float c, float d, float tx, float ty, float *out) {
    int idx = btn_index(clip);
    const int32_t *R = lib.buttonrecs;
    int start = lib.buttons[idx * 2], count = lib.buttons[idx * 2 + 1];
    for (int i = 0; i < count; i++) {
        const int32_t *r = R + (start + i) * 6;
        if (!(r[0] & 8)) continue;
        const float *m = lib.matrices + r[3] * 6;
        float ka = m[0], kb = m[1], kc = m[2], kd = m[3], ktx = m[4], kty = m[5];
        char_bounds(r[1], a * ka + c * kb, b * ka + d * kb, a * kc + c * kd, b * kc + d * kd, a * ktx + c * kty + tx,
                    b * ktx + d * kty + ty, out, 0);
    }
}

static void bounds_rec(Obj *clip, float a, float b, float c, float d, float tx, float ty, float *out) {
    Clip *k = CL(clip);
    if (k->shape || k->text) {
        float x0, y0, x1, y1;
        if (k->text) text_box(k->text, &x0, &y0, &x1, &y1);
        else {
            const float *B = lib.bounds + k->cid * 4;
            x0 = B[0]; y0 = B[1]; x1 = B[2]; y1 = B[3];
        }
        grow_box(a, b, c, d, tx, ty, x0, y0, x1, y1, out);
    }
    if (k->btn) btn_bounds(clip, a, b, c, d, tx, ty, out);
    for (uint32_t i = 0; i < k->nkids; i++) {
        Obj *ch = k->kids[i];
        const float *o = NF + CL(ch)->n * NODE_WORDS + 8;
        float ka = o[0], kb = o[1], kc = o[2], kd = o[3], ktx = o[4], kty = o[5];
        bounds_rec(ch, a * ka + c * kb, b * ka + d * kb, a * kc + c * kd, b * kc + d * kd, a * ktx + c * kty + tx,
                   b * ktx + d * kty + ty, out);
    }
}

/* Flash reports an empty clip as a point at its registration (stage-space hitTest never matches). */
static void empty_bounds(Obj *clip, int mode, float *out) {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (mode == 1) {
        float m[6];
        world_matrix6(clip, m);
        out[0] = 1;
        out[2] = 0;
        out[1] = out[3] = m[5];
    }
}

/* mode 0: parent space, 1: stage space, 2: own space */
void bounds_of_clip(Obj *clip, int mode, float out[4]) {
    Clip *c = CL(clip);
    if (!c->text && !c->btn) {
        if (!fs_core_bounds((uint32_t)c->n, mode, out)) empty_bounds(clip, mode, out);
        return;
    }
    if (c->text) text_layout_for_bounds(clip);
    out[0] = out[1] = 1e9f;
    out[2] = out[3] = -1e9f;
    if (mode == 2) bounds_rec(clip, 1, 0, 0, 1, 0, 0, out);
    else if (mode == 0) {
        const float *o = NF + c->n * NODE_WORDS + 8;
        bounds_rec(clip, o[0], o[1], o[2], o[3], o[4], o[5], out);
    } else {
        float m[6];
        world_matrix6(clip, m);
        bounds_rec(clip, m[0], m[1], m[2], m[3], m[4], m[5], out);
    }
    if (out[0] > out[2]) empty_bounds(clip, mode, out);
}

void local_to_stage(Obj *clip, float x, float y, float *ox, float *oy) {
    float m[6];
    world_matrix6(clip, m);
    *ox = m[0] * x + m[2] * y + m[4];
    *oy = m[1] * x + m[3] * y + m[5];
}

/* globalToLocalPoint */
void bounds_point_local(Obj *clip, float x, float y, float *ox, float *oy) {
    float m[6];
    world_matrix6(clip, m);
    float det = m[0] * m[3] - m[1] * m[2];
    if (det == 0) { *ox = *oy = 0; return; }
    float dx = x - m[4], dy = y - m[5];
    *ox = (m[3] * dx - m[2] * dy) / det;
    *oy = (m[0] * dy - m[1] * dx) / det;
}

void bounds_in(Obj *clip, Obj *space, float out[4]) {
    float b[4], x0, y0, x1, y1;
    bounds_of_clip(clip, 1, b);
    bounds_point_local(space, b[0], b[1], &x0, &y0);
    bounds_point_local(space, b[2], b[3], &x1, &y1);
    out[0] = fminf(x0, x1);
    out[1] = fminf(y0, y1);
    out[2] = fmaxf(x0, x1);
    out[3] = fmaxf(y0, y1);
}

int clip_hit_clip(Obj *a, Obj *b) {
    Clip *ca = CL(a), *cb = CL(b);
    if (!ca->text && !ca->btn && !cb->text && !cb->btn) return fs_core_hit_clips((uint32_t)ca->n, (uint32_t)cb->n);
    float A[4], B[4];
    bounds_of_clip(a, 1, A);
    if (A[0] > A[2]) return 0;
    bounds_of_clip(b, 1, B);
    if (B[0] > B[2]) return 0;
    return A[0] <= B[2] && B[0] <= A[2] && A[1] <= B[3] && B[1] <= A[3];
}

int clip_hit_point(Obj *clip, float x, float y) {
    float a[4];
    bounds_of_clip(clip, 1, a);
    return x >= a[0] && x <= a[2] && y >= a[1] && y <= a[3];
}

/* hitBoundsButton: the button's hit records in stage space */
void btn_bounds_world(Obj *clip, float out[4]) {
    float m[6];
    out[0] = out[1] = 1e9f;
    out[2] = out[3] = -1e9f;
    world_matrix6(clip, m);
    btn_bounds(clip, m[0], m[1], m[2], m[3], m[4], m[5], out);
}
