#include <athena/flashstage.h>
#include "fs_core.h"
#include <athena/graphics.h>
#include <athena/image.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdio.h>

#define FS_SCREEN_W 640.0f
#define FS_SCREEN_H 448.0f



uint8_t *nodes_data;
size_t nodes_size;
uint32_t nodes_count;
uint8_t *glyphs_data;
size_t glyphs_size;

int32_t *atlas_index;
float *atlas_tiles;
uint32_t atlas_chars, atlas_count;

AthenaImage *fs_page_img[FS_MAX_PAGES];
uint8_t page_missing[FS_MAX_PAGES];
uint8_t page_used[FS_MAX_PAGES];
float page_texels[FS_MAX_PAGES], page_screen[FS_MAX_PAGES];
#ifdef CF2_HOST
float char_screen[8192]; static uint32_t cur_char;
#endif   /* diagnostics: texel area of the tiles drawn from each page (host) */

static prim_tex_gouraud_triangle batch[FS_BATCH * 2];
/* Unrotated quads under plain modulate go to the GS as sprites: 2 vertices instead of 6 for the EE to build, same
 * pixels (both paths truncate XY and UV to integers). batch_sprites says which of the two arrays the batch fills. */
static prim_tex_sprite sprites[FS_BATCH];
static int batch_sprites;
static int batch_count;
static int batch_page = -1;
static int batch_add;
static AthenaImage *batch_image;
uint32_t quads_drawn;
#ifdef CF2_HOST
uint32_t host_b, host_q;
static int host_page, host_add, host_run;
#endif
/* Render profile (FlashStage.renderStats): EE cycle counter (COP0 Count, 294.912 MHz). */
#ifdef CF2_HOST
static inline uint32_t fs_cycles(void) { return 0; }   /* host build of the native app (tests) */
#else
#include <athena/profiler.h>
#define fs_cycles athena_profiler_ticks
#endif
uint32_t rs_addpair[8][8];
uint32_t rs_quads, rs_batches, rs_render_cyc, rs_submit_cyc, rs_frames, rs_brk_page, rs_brk_add, rs_brk_full;
int fs_dbg;   /* GS bench (tour "dbg <n>"): 1/2/4/8/16 skip the draws of a page group (menu/export/font/player/rest), 32 skip every draw, 64 draw only the top-left 160x112 */
int page_dbg_group(int page);
/* GS capture blurs (blur_capture / blur_capture_alpha: render a clip to a surface, blur it, composite it) cost 100s of ms
   a frame on the console (stomp: median 4 fps in round 4), so the port draws such clips unblurred (pre-blurred atlas
   variants still apply). The tour op "dbg 128" turns them back on for A/B runs. */
#define FS_CAPTURES_ON (fs_dbg & 128)
static int scissor_x0 = 0, scissor_y0 = 0, scissor_x1 = 639, scissor_y1 = 447;
static int blend_state;


/* Batch mode 2: additive flat-colour pass (draw_char), drawn with the HIGHLIGHT2 texture function
 * (athena_image_draw_triangles_ex). */
#define FS_PASS_FLAT 2
/* Modes 3, 4, 5: the flat pass written to one channel only (R, G, B: FRAME.FBMSK keeps the others), for coloured
 * adds (draw_char). */
#define FS_PASS_FLAT_R 3
/* Mode 6: one HIGHLIGHT2 pass under normal blending, Cv = Ct * Cf + Af, Av = At: with Cf = the multiplier and Af =
 * a grey add this is Flash's lerp(dst, c * m + a, alpha) exactly, for alpha multiplier 1 (white flashes, the intro
 * shards): one batch per shape instead of a normal and an additive one. */
#define FS_PASS_HL 6
#define IS_FLAT_R(m) ((m) >= FS_PASS_FLAT_R && (m) < FS_PASS_FLAT_R + 3)

static void flush(void) {
    if (batch_count && batch_image) {
        int want = batch_add && batch_add != FS_PASS_HL ? 1 : 0;
#ifndef CF2_HOST
        int ctx = 0;
        uint64_t frame = 0;
#endif
        if (want != blend_state) {
            set_screen_param(ALPHA_BLEND_EQUATION, want ? GS_ALPHA_BLEND_ADD : GS_ALPHA_BLEND_NORMAL);
            blend_state = want;
        }
#ifndef CF2_HOST
        if (IS_FLAT_R(batch_add)) {
            ctx = getGSGLOBAL()->PrimContext;
            frame = get_register(GS_CACHE_FRAME + ctx);
            set_register(GS_CACHE_FRAME + ctx, frame | ((uint64_t)(~(0xFFu << (8 * (batch_add - FS_PASS_FLAT_R)))) << 32));
        }
#endif
        uint32_t c0 = fs_cycles();
        if (batch_sprites) athena_image_draw_list(batch_image, 0.0f, 0.0f, sprites, batch_count);
        else
#ifdef CF2_HOST
        athena_image_draw_triangles(batch_image, batch, batch_count * 2);
#else
        athena_image_draw_triangles_ex(batch_image, batch, batch_count * 2,
            batch_add >= FS_PASS_FLAT ? COLOR_HIGHLIGHT2 : COLOR_MODULATE);
#endif
        rs_submit_cyc += fs_cycles() - c0;
        rs_batches++;
#ifndef CF2_HOST
        if (IS_FLAT_R(batch_add)) set_register(GS_CACHE_FRAME + ctx, frame);
#endif
    }
    batch_count = 0;
}

static void apply_scissor(void) {
    scissor_reg r;
    flush();
    r.data = 0;
    r.fields.x0 = scissor_x0 < 0 ? 0 : scissor_x0;
    r.fields.y0 = scissor_y0 < 0 ? 0 : scissor_y0;
    r.fields.x1 = scissor_x1 > 639 ? 639 : scissor_x1;
    r.fields.y1 = scissor_y1 > 447 ? 447 : scissor_y1;
    if (scissor_x1 < scissor_x0 || scissor_y1 < scissor_y0) {
        r.fields.x0 = 1; r.fields.x1 = 0; r.fields.y0 = 1; r.fields.y1 = 0;
    }
    set_screen_param(SCISSOR_BOUNDS, r.data);
}

static inline uint32_t channel(float v) {
    if (!(v > 0.0f)) return 0;
    if (v > 255.0f) return 255;
    return (uint32_t)v;
}

static inline void mat_mul(fs_mat *out, const fs_mat *p, const float *l) {
    out->a = p->a * l[0] + p->c * l[1];
    out->b = p->b * l[0] + p->d * l[1];
    out->c = p->a * l[2] + p->c * l[3];
    out->d = p->b * l[2] + p->d * l[3];
    out->tx = p->a * l[4] + p->c * l[5] + p->tx;
    out->ty = p->b * l[4] + p->d * l[5] + p->ty;
}

static AthenaImage *page_image(int page) {
    AthenaImage *img;
    if (page < 0 || page >= FS_MAX_PAGES) return NULL;
    page_used[page] = 1;
    img = fs_page_img[page];
    if (!img || !athena_image_is_loaded(img)) {
        page_missing[page] = 1;
        return NULL;
    }
    return img;
}

static void emit_quad(int page, int add, const float x[4], const float y[4], const float uv[4], uint32_t color) {
    AthenaImage *img;
    prim_tex_gouraud_triangle *t;
    float x0 = fminf(fminf(x[0], x[1]), fminf(x[2], x[3]));
    float x1 = fmaxf(fmaxf(x[0], x[1]), fmaxf(x[2], x[3]));
    float y0 = fminf(fminf(y[0], y[1]), fminf(y[2], y[3]));
    float y1 = fmaxf(fmaxf(y[0], y[1]), fmaxf(y[2], y[3]));
    if (x1 < scissor_x0 || y1 < scissor_y0 || x0 > scissor_x1 + 1 || y0 > scissor_y1 + 1) return;
    if (!isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1)) return;
    if (fs_dbg & 127) {
        if ((fs_dbg & 32) || (page_dbg_group(page) & fs_dbg)) return;
        if ((fs_dbg & 64) && (x0 > 160 || y0 > 112)) return;
    }
    /* dbg 1024 (console bench): triangles only */
    int sprite = (add == 0 || add == 1) && y[1] == y[0] && x[2] == x[0] && y[3] == y[2] && x[3] == x[1] && !(fs_dbg & 1024);
    if (page != batch_page || add != batch_add || batch_count == FS_BATCH || (batch_count && batch_sprites && !sprite)) {
        if (batch_count) {
            if (page != batch_page) rs_brk_page++;
            else if (add != batch_add) { rs_brk_add++; if (add < 8 && batch_add < 8) rs_addpair[batch_add][add]++; }
            else if (batch_count == FS_BATCH) rs_brk_full++;
        }
        flush();
        img = page_image(page);
        batch_page = page;
        batch_image = img;
        batch_add = add;
    }
#ifdef CF2_HOST
    if (page >= 0 && page < FS_MAX_PAGES) {
        page_texels[page] += fabsf((uv[2] - uv[0]) * (uv[3] - uv[1]));
        /* on-screen area of the quad (parallelogram), clipped to the screen box */
        float cx0 = fmaxf(x0, 0), cy0 = fmaxf(y0, 0), cx1 = fminf(x1, 640), cy1 = fminf(y1, 448);
        float full = (x1 - x0) * (y1 - y0);
        float par = fabsf((x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]));
        if (full > 0 && cx1 > cx0 && cy1 > cy0) {
            page_screen[page] += par * ((cx1 - cx0) * (cy1 - cy0) / full);
            if (cur_char < 8192) char_screen[cur_char] += par * ((cx1 - cx0) * (cy1 - cy0) / full);
        }
    }
#endif
#ifdef CF2_HOST
    {
        if (host_q == 0 || page != host_page || add != host_add || host_run == FS_BATCH) { host_b++; host_run = 0; host_page = page; host_add = add; }
        host_run++; host_q++;
    }
#endif
    if (!batch_image) { page_used[page] = 1; return; }
    if (!batch_count) batch_sprites = sprite;   /* a quad fit for a sprite may still join a triangle batch */
    if (batch_sprites) {
        sprites[batch_count] = (prim_tex_sprite){ .x = x[0], .y = y[0], .u1 = uv[0], .v1 = uv[1],
            .w = x[3] - x[0], .h = y[3] - y[0], .u2 = uv[2], .v2 = uv[3], .rgba = color };
    } else {
        t = &batch[batch_count * 2];
        t[0] = (prim_tex_gouraud_triangle){ x[0], y[0], uv[0], uv[1], color, x[1], y[1], uv[2], uv[1], color, x[2], y[2], uv[0], uv[3], color };
        t[1] = (prim_tex_gouraud_triangle){ x[1], y[1], uv[2], uv[1], color, x[3], y[3], uv[2], uv[3], color, x[2], y[2], uv[0], uv[3], color };
    }
    batch_count++;
    quads_drawn++;
}

/* Glow / drop shadow taps (draw_filters): while tap_n > 0 every tile is drawn once per offset, back to back. */
static int tap_n;
static float tap_dx[8], tap_dy[8];

static void emit(int page, int add, const float x[4], const float y[4], const float uv[4], uint32_t color) {
    if (!tap_n) { emit_quad(page, add, x, y, uv, color); return; }
    for (int d = 0; d < tap_n; d++) {
        float tx[4], ty[4];
        for (int i = 0; i < 4; i++) { tx[i] = x[i] + tap_dx[d]; ty[i] = y[i] + tap_dy[d]; }
        emit_quad(page, add, tx, ty, uv, color);
    }
}

/* draw_glyphs' grouping: char_pass 1 = the base pass only, 2 = the additive passes only (0: both); char_page >= 0:
   only the tiles on that atlas page */
static int char_pass, char_page = -1;

static void draw_char(uint32_t cid, int variant, const fs_mat *m, const fs_cx *cx, int add_mode) {
    int32_t first, count;
    uint32_t color, color2 = 0;
    int extra;
    if (cid >= atlas_chars) return;
#ifdef CF2_HOST
    cur_char = cid;
#endif
    first = atlas_index[cid * 2];
    count = atlas_index[cid * 2 + 1];
    if (cx->ma <= 0.0f && cx->aa <= 0.0f) return;
    /* Negative color-transform adds (darkening, ColorMatrix brightness): the GS modulates the texel by the vertex
     * colour and cannot subtract a flat amount, so c * m + a (a < 0) becomes c * (m + a / 160), exact for texel
     * value 160 (mid-bright art) and close around it. */
    color = channel(cx->mr * 128.0f + (cx->ar < 0.0f ? cx->ar * 0.8f : 0.0f)) |
            (channel(cx->mg * 128.0f + (cx->ag < 0.0f ? cx->ag * 0.8f : 0.0f)) << 8) |
            (channel(cx->mb * 128.0f + (cx->ab < 0.0f ? cx->ab * 0.8f : 0.0f)) << 16) |
            (channel(cx->ma * 128.0f + cx->aa * 0.5f) << 24);
    /* Under blend add the add term is added too (Flash adds (c * m + a) * alpha): both passes are additive. */
    extra = cx->ar > 1.0f || cx->ag > 1.0f || cx->ab > 1.0f;
    if (extra) {
        /* A grey add (r = g = b: white flashes, multiplier-0 silhouettes) is exact as a second, additive pass in
         * HIGHLIGHT2 with vertex RGB 0: colour = Af = add * alpha, through the texel alpha.
         * A coloured add is exact as that pass once per channel (FS_PASS_FLAT_R + c), but on the console its 3 extra
         * batches per draw were ~240 of a Zone 3 frame's ~400 (lv14: 23-29 fps). Only opaque silhouettes keep it (the
         * sky-coloured shadow of the Zone 2 planet, mult 0 + add (15, 48, 67)); the rest is approximated in one pass:
         * the add common to the three channels is flat (as a grey add), what is left of each goes into the
         * multiplier (exact for texel 160). */
        if (fabsf(cx->ar - cx->ag) <= 2.0f && fabsf(cx->ar - cx->ab) <= 2.0f) {
            color2 = channel(cx->ar * (cx->ma < 1.0f ? cx->ma : 1.0f)) << 24;
            extra = FS_PASS_FLAT;
            if (add_mode == 0 && cx->ma >= 0.996f && fabsf(cx->aa) < 1.0f && cx->ar <= 255.0f) {
                color = (color & 0x00FFFFFFu) | (channel(cx->ar) << 24);
                add_mode = FS_PASS_HL;
                extra = 0;
            }
        } else if (cx->mr < 0.05f && cx->mg < 0.05f && cx->mb < 0.05f && cx->ma >= 0.996f)
            extra = FS_PASS_FLAT_R;
        else {
            float lo = cx->ar < cx->ag ? cx->ar : cx->ag;
            if (cx->ab < lo) lo = cx->ab;
            if (lo < 0.0f) lo = 0.0f;
            color = channel(cx->mr * 128.0f + (cx->ar < 0.0f ? cx->ar : cx->ar - lo) * 0.8f) |
                    (channel(cx->mg * 128.0f + (cx->ag < 0.0f ? cx->ag : cx->ag - lo) * 0.8f) << 8) |
                    (channel(cx->mb * 128.0f + (cx->ab < 0.0f ? cx->ab : cx->ab - lo) * 0.8f) << 16) |
                    (color & 0xFF000000u);
            extra = 0;
            if (lo > 1.0f) {
                if (add_mode == 0 && cx->ma >= 0.996f && fabsf(cx->aa) < 1.0f) {
                    color = (color & 0x00FFFFFFu) | (channel(lo) << 24);
                    add_mode = FS_PASS_HL;
                } else {
                    color2 = channel(lo * (cx->ma < 1.0f ? cx->ma : 1.0f)) << 24;
                    extra = FS_PASS_FLAT;
                }
            }
        }
    }
    for (int32_t i = 0; i < count; i++) {
        const float *t = atlas_tiles + (size_t)(first + i) * FS_TILE_FLOATS;
        float x[4], y[4], lx0, ly0, lx1, ly1;
        if ((int)t[1] != variant || (char_page >= 0 && (int)t[0] != char_page)) continue;
        lx0 = t[2]; ly0 = t[3]; lx1 = t[2] + t[4]; ly1 = t[3] + t[5];
        x[0] = m->a * lx0 + m->c * ly0 + m->tx; y[0] = m->b * lx0 + m->d * ly0 + m->ty;
        x[1] = m->a * lx1 + m->c * ly0 + m->tx; y[1] = m->b * lx1 + m->d * ly0 + m->ty;
        x[2] = m->a * lx0 + m->c * ly1 + m->tx; y[2] = m->b * lx0 + m->d * ly1 + m->ty;
        x[3] = m->a * lx1 + m->c * ly1 + m->tx; y[3] = m->b * lx1 + m->d * ly1 + m->ty;
        if (char_pass != 2) emit((int)t[0], add_mode, x, y, t + 6, color);
        /* the additive pass right after its own tile only when this is one tile: otherwise all the base tiles
           first, then all the additive ones (two batches instead of two per tile; tiles of a shape do not overlap) */
        if (extra == FS_PASS_FLAT && char_pass != 1 && count == 1) emit((int)t[0], FS_PASS_FLAT, x, y, t + 6, color2);
    }
    if (extra == FS_PASS_FLAT && char_pass != 1 && count > 1)
        for (int32_t i = 0; i < count; i++) {
            const float *t = atlas_tiles + (size_t)(first + i) * FS_TILE_FLOATS;
            float x[4], y[4], lx0, ly0, lx1, ly1;
            if ((int)t[1] != variant || (char_page >= 0 && (int)t[0] != char_page)) continue;
            lx0 = t[2]; ly0 = t[3]; lx1 = t[2] + t[4]; ly1 = t[3] + t[5];
            x[0] = m->a * lx0 + m->c * ly0 + m->tx; y[0] = m->b * lx0 + m->d * ly0 + m->ty;
            x[1] = m->a * lx1 + m->c * ly0 + m->tx; y[1] = m->b * lx1 + m->d * ly0 + m->ty;
            x[2] = m->a * lx0 + m->c * ly1 + m->tx; y[2] = m->b * lx0 + m->d * ly1 + m->ty;
            x[3] = m->a * lx1 + m->c * ly1 + m->tx; y[3] = m->b * lx1 + m->d * ly1 + m->ty;
            emit((int)t[0], FS_PASS_FLAT, x, y, t + 6, color2);
        }
    if (extra == FS_PASS_FLAT_R && char_pass != 1) {
        const float adds[3] = { cx->ar, cx->ag, cx->ab };
        for (int c = 0; c < 3; c++) {
            if (adds[c] <= 1.0f) continue;
            color2 = channel(adds[c] * (cx->ma < 1.0f ? cx->ma : 1.0f)) << 24;
            for (int32_t i = 0; i < count; i++) {
                const float *t = atlas_tiles + (size_t)(first + i) * FS_TILE_FLOATS;
                float x[4], y[4], lx0, ly0, lx1, ly1;
                if ((int)t[1] != variant || (char_page >= 0 && (int)t[0] != char_page)) continue;
                lx0 = t[2]; ly0 = t[3]; lx1 = t[2] + t[4]; ly1 = t[3] + t[5];
                x[0] = m->a * lx0 + m->c * ly0 + m->tx; y[0] = m->b * lx0 + m->d * ly0 + m->ty;
                x[1] = m->a * lx1 + m->c * ly0 + m->tx; y[1] = m->b * lx1 + m->d * ly0 + m->ty;
                x[2] = m->a * lx0 + m->c * ly1 + m->tx; y[2] = m->b * lx0 + m->d * ly1 + m->ty;
                x[3] = m->a * lx1 + m->c * ly1 + m->tx; y[3] = m->b * lx1 + m->d * ly1 + m->ty;
                emit((int)t[0], FS_PASS_FLAT_R + c, x, y, t + 6, color2);
            }
        }
    }
}

static void draw_glyphs(uint32_t node, const fs_mat *m, const fs_cx *cx) {
    int32_t *ni = node_i(node);
    int32_t start = ni[FS_REF], count = ni[FS_CLIP];
    const float *g;
    if (!glyphs_data || start < 0 || count <= 0) return;
    if ((size_t)(start + count) * FS_GLYPH_FLOATS * 4 > glyphs_size) return;
    g = (const float *)glyphs_data + (size_t)start * FS_GLYPH_FLOATS;
    /* The glyphs of a text run do not overlap: draw them grouped by atlas page, base passes before the additive
       ones, instead of glyph by glyph (the intro's "DISSOLUTE PRODUCTIONS" backdrop: ~1900 batches a frame, as
       the glyphs alternate between pages and between the normal and additive passes). */
    int pages[8], np = 0, extra = cx->ar > 1.0f || cx->ag > 1.0f || cx->ab > 1.0f;
    for (int32_t k = 0; k < count && np >= 0; k++) {
        uint32_t cid = (uint32_t)g[k * FS_GLYPH_FLOATS];
        if (cid >= atlas_chars) continue;
        int32_t first = atlas_index[cid * 2], n = atlas_index[cid * 2 + 1];
        for (int32_t i = 0; i < n && np >= 0; i++) {
            const float *t = atlas_tiles + (size_t)(first + i) * FS_TILE_FLOATS;
            int pg = (int)t[0], j;
            if ((int)t[1] != 0) continue;
            for (j = 0; j < np && pages[j] != pg; j++) {}
            if (j == np) { if (np == 8) np = -1; else pages[np++] = pg; }
        }
    }
    if (np < 0) { np = 1; pages[0] = -1; }   /* too many pages: glyph order */
    for (int pass = extra ? 1 : 0; pass <= (extra ? 2 : 0); pass++)
        for (int p = 0; p < np; p++) {
            const float *gg = g;
            char_pass = pass;
            char_page = pages[p];
            for (int32_t k = 0; k < count; k++, gg += FS_GLYPH_FLOATS) {
                fs_mat gm;
                float l[6] = { gg[3], 0, 0, gg[3], gg[1], gg[2] };
                fs_cx gc = *cx;
                mat_mul(&gm, m, l);
                gc.mr = cx->mr * gg[4] / 255.0f;
                gc.mg = cx->mg * gg[5] / 255.0f;
                gc.mb = cx->mb * gg[6] / 255.0f;
                gc.ma = cx->ma * gg[7] / 255.0f;
                draw_char((uint32_t)gg[0], 0, &gm, &gc, 0);
            }
        }
    char_pass = 0;
    char_page = -1;
}

/* Atlas tile variant of shapes whose fills are all transparent (tools/shape_cover.py): their geometry, drawn by
 * mask passes and measured by mask bounds only; as content they stay invisible. */
#define FS_VARIANT_COVER 2

void bounds_of(uint32_t n, const fs_mat *m, float *bx0, float *by0, float *bx1, float *by1, int depth);

static void bounds_char(uint32_t cid, int variant, const fs_mat *m, float *bx0, float *by0, float *bx1, float *by1) {
    int32_t first, count;
    if (cid >= atlas_chars) return;
    first = atlas_index[cid * 2];
    count = atlas_index[cid * 2 + 1];
    for (int32_t i = 0; i < count; i++) {
        const float *t = atlas_tiles + (size_t)(first + i) * FS_TILE_FLOATS;
        float xs[2] = { t[2], t[2] + t[4] }, ys[2] = { t[3], t[3] + t[5] };
        if ((int)t[1] != variant) continue;
        for (int a = 0; a < 2; a++)
            for (int b = 0; b < 2; b++) {
                float x = m->a * xs[a] + m->c * ys[b] + m->tx, y = m->b * xs[a] + m->d * ys[b] + m->ty;
                if (x < *bx0) *bx0 = x;
                if (y < *by0) *by0 = y;
                if (x > *bx1) *bx1 = x;
                if (y > *by1) *by1 = y;
            }
    }
}

/* FS_KIND_RECT: the unit square transformed by the node matrix (BitmapData areas: crop masks and fills). */
void bounds_rect(const fs_mat *m, float *bx0, float *by0, float *bx1, float *by1) {
    for (int a = 0; a < 2; a++)
        for (int b = 0; b < 2; b++) {
            float x = m->a * a + m->c * b + m->tx, y = m->b * a + m->d * b + m->ty;
            if (x < *bx0) *bx0 = x;
            if (y < *by0) *by0 = y;
            if (x > *bx1) *bx1 = x;
            if (y > *by1) *by1 = y;
        }
}

static void draw_rect_fill(uint32_t n, const fs_mat *m, const fs_cx *cx) {
    /* FS_REF holds 0xAARRGGBB (BitmapData fill colour); the colour transform applies as for shapes. */
    uint32_t argb = (uint32_t)node_i(n)[FS_REF];
    float r = ((argb >> 16) & 255) * cx->mr + cx->ar, g = ((argb >> 8) & 255) * cx->mg + cx->ag;
    float b = (argb & 255) * cx->mb + cx->ab, a = ((argb >> 24) & 255) * cx->ma + cx->aa;
    prim_triangle t[2];
    float x[4], y[4];
    if (!(a > 0.0f)) return;
    x[0] = m->tx; y[0] = m->ty;
    x[1] = m->a + m->tx; y[1] = m->b + m->ty;
    x[2] = m->c + m->tx; y[2] = m->d + m->ty;
    x[3] = m->a + m->c + m->tx; y[3] = m->b + m->d + m->ty;
    {
        Color col = GS_SETREG_RGBAQ(channel(r), channel(g), channel(b), channel(a * 0.5f + 0.5f), 0);
        t[0] = (prim_triangle){ x[0], y[0], x[1], y[1], x[2], y[2], col };
        t[1] = (prim_triangle){ x[1], y[1], x[3], y[3], x[2], y[2], col };
    }
    flush();
    batch_page = -1;
    if (blend_state) {
        set_screen_param(ALPHA_BLEND_EQUATION, GS_ALPHA_BLEND_NORMAL);
        blend_state = 0;
    }
    draw_triangle_list(0, 0, t, 2);
}

void bounds_of(uint32_t n, const fs_mat *m, float *bx0, float *by0, float *bx1, float *by1, int depth) {
    int32_t *ni = node_i(n);
    if (depth > 64) return;
    if (ni[FS_KIND] == FS_KIND_RECT) { bounds_rect(m, bx0, by0, bx1, by1); return; }
    if (ni[FS_KIND] == FS_KIND_SHAPE) {
        bounds_char((uint32_t)ni[FS_REF], 0, m, bx0, by0, bx1, by1);
        bounds_char((uint32_t)ni[FS_REF], FS_VARIANT_COVER, m, bx0, by0, bx1, by1);
    } else if (ni[FS_KIND] == FS_KIND_MORPH) bounds_char((uint32_t)ni[FS_REF], node_f(n)[FS_RATIO] < 0.5f ? 0 : 1, m, bx0, by0, bx1, by1);
    for (int32_t c = ni[FS_FIRST]; c >= 0 && (uint32_t)c < nodes_count; c = node_i(c)[FS_NEXT]) {
        fs_mat cm;
        mat_mul(&cm, m, node_f(c) + FS_A);
        bounds_of(c, &cm, bx0, by0, bx1, by1, depth + 1);
    }
}

void world_matrix(uint32_t n, const fs_mat *base, fs_mat *out, int depth) {
    int32_t parent = node_i(n)[FS_PARENT];
    fs_mat pm;
    if (parent >= 0 && (uint32_t)parent < nodes_count && depth < 64) world_matrix(parent, base, &pm, depth + 1);
    else pm = *base;
    mat_mul(out, &pm, node_f(n) + FS_A);
}

fs_mat render_base;

static void push_mask_rect(uint32_t mask, const fs_mat *m, int saved[4]) {
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
    saved[0] = scissor_x0; saved[1] = scissor_y0; saved[2] = scissor_x1; saved[3] = scissor_y1;
    bounds_of(mask, m, &bx0, &by0, &bx1, &by1, 0);
    if (bx0 > bx1) { bx0 = 1; bx1 = 0; by0 = 1; by1 = 0; }
    if ((int)floorf(bx0) > scissor_x0) scissor_x0 = (int)floorf(bx0);
    if ((int)floorf(by0) > scissor_y0) scissor_y0 = (int)floorf(by0);
    if ((int)ceilf(bx1) < scissor_x1) scissor_x1 = (int)ceilf(bx1);
    if ((int)ceilf(by1) < scissor_y1) scissor_y1 = (int)ceilf(by1);
    apply_scissor();
}

static void pop_mask_rect(const int saved[4]) {
    scissor_x0 = saved[0]; scissor_y0 = saved[1]; scissor_x1 = saved[2]; scissor_y1 = saved[3];
    apply_scissor();
}

/*
 * Exact masks through the GS destination alpha test (CT32 framebuffer, see main.js). For the outermost mask scope:
 *   1. alpha := 0 over the scissor box (RGB write-masked);
 *   2. the mask's shapes set the alpha MSB where their texels are opaque (alpha test, FBA, RGB write-masked);
 *   3. the content draws with DATE (pass where the MSB is set) and alpha writes masked, so it cannot clear it.
 * Nested masks inside a scope keep the scissor rectangle; K_RECT masks are rectangles already.
 */
int exact_masks = 1, mask_depth_active, mask_scopes;
int debug_cover; /* diagnostics: draw the mask-only coverage as red content */
static int render_ctx;

typedef struct { uint64_t test, frame, fba; int on; } mask_state;

static void draw_mask_tree(uint32_t n, const fs_mat *m, int depth) {
    static const fs_cx full = { 1, 1, 1, 1, 0, 0, 0, 0 };
    int32_t *ni = node_i(n);
    if (depth > 64) return;
    switch (ni[FS_KIND]) {
    case FS_KIND_SHAPE:
        draw_char((uint32_t)ni[FS_REF], 0, m, &full, 0);
        draw_char((uint32_t)ni[FS_REF], FS_VARIANT_COVER, m, &full, 0);
        break;
    case FS_KIND_MORPH: draw_char((uint32_t)ni[FS_REF], node_f(n)[FS_RATIO] < 0.5f ? 0 : 1, m, &full, 0); break;
    case FS_KIND_GLYPHS: draw_glyphs(n, m, &full); break;
    default: break;
    }
    for (int32_t c = ni[FS_FIRST]; c >= 0 && (uint32_t)c < nodes_count; c = node_i(c)[FS_NEXT]) {
        fs_mat cm;
        if (node_i(c)[FS_FLAGS] & FS_MASK) continue;
        mat_mul(&cm, m, node_f(c) + FS_A);
        draw_mask_tree((uint32_t)c, &cm, depth + 1);
    }
}

static void mask_begin(uint32_t mask, const fs_mat *mm, mask_state *st) {
    test_reg t;
    st->on = 0;
    if (!exact_masks || mask_depth_active || node_i(mask)[FS_KIND] == FS_KIND_RECT) return;
    if (scissor_x1 < scissor_x0 || scissor_y1 < scissor_y0) return;
    flush();
    batch_page = -1;
    st->on = 1;
    mask_depth_active = 1;
    mask_scopes++;
    st->test = get_register(GS_CACHE_TEST + render_ctx);
    st->frame = get_register(GS_CACHE_FRAME + render_ctx);
    st->fba = get_register(GS_CACHE_FBA + render_ctx);
    /* 1. clear the alpha of the box */
    t.data = st->test;
    t.fields.alpha_test_enabled = 0;
    t.fields.dest_alpha_test_enabled = 0;
    set_register(GS_CACHE_TEST + render_ctx, t.data);
    set_register(GS_CACHE_FRAME + render_ctx, (st->frame & 0xffffffffULL) | (0x00ffffffULL << 32));
    {
        float x0 = (float)scissor_x0, y0 = (float)scissor_y0, x1 = (float)scissor_x1 + 1.0f, y1 = (float)scissor_y1 + 1.0f;
        Color col = GS_SETREG_RGBAQ(0, 0, 0, 0, 0);
        prim_triangle tri[2] = { { x0, y0, x1, y0, x0, y1, col }, { x1, y0, x1, y1, x0, y1, col } };
        draw_triangle_list(0, 0, tri, 2);
    }
    /* 2. the mask sets the MSB where it is opaque */
    t.fields.alpha_test_enabled = 1;
    t.fields.alpha_test_method = ALPHA_GEQUAL;
    t.fields.alpha_test_ref = 0x40;
    t.fields.alpha_fail_processing = ALPHA_FAIL_NO_UPDATE;
    set_register(GS_CACHE_TEST + render_ctx, t.data);
    set_register(GS_CACHE_FBA + render_ctx, 1);
    draw_mask_tree(mask, mm, 0);
    flush();
    batch_page = -1;
    /* 3. content: destination alpha test, alpha writes masked */
    set_register(GS_CACHE_FBA + render_ctx, st->fba);
    set_register(GS_CACHE_FRAME + render_ctx, (st->frame & 0xffffffffULL) | (0xff000000ULL << 32));
    t.data = st->test;
    t.fields.dest_alpha_test_enabled = 1;
    t.fields.dest_alpha_test_method = DEST_ALPHA_ONE;
    set_register(GS_CACHE_TEST + render_ctx, t.data);
}

static void mask_end(mask_state *st) {
    if (!st->on) return;
    flush();
    batch_page = -1;
    set_register(GS_CACHE_TEST + render_ctx, st->test);
    set_register(GS_CACHE_FRAME + render_ctx, st->frame);
    set_register(GS_CACHE_FBA + render_ctx, st->fba);
    mask_depth_active = 0;
    st->on = 0;
}

/* Runtime filters (glow / drop shadow on clips, edit texts and button records; shapes and static texts with a fixed
 * filter are baked into the atlas by tools/bake_filters.py). Records come from lib.bin (tools/build_library.py
 * filter_record): FS_FILTER_FLOATS floats each. A glow is drawn as taps: the node's subtree in the filter colour
 * (cx mul 0, add = colour, so draw_char's additive pass gives lerp(dst, colour, alpha)) at 8 offsets around it,
 * under the node; a drop shadow adds the distance along the angle. The blur becomes the tap radius. */

int32_t *filter_sets;
float *filter_recs;
uint32_t filter_set_count, filter_rec_count;
int filters_on = 1, in_filter, fs_reduce_glow;
uint32_t filter_taps;

static void render_node(uint32_t n, const fs_mat *pm, const fs_cx *pc, int add, int depth);

/* BlurFilter: inside a blurred clip, shapes draw their pre-blurred atlas copy (variant 3, tools/bake_filters.py). */
#define FS_VARIANT_BLUR 3
static int blur_depth;

static int set_has_blur(int32_t set) {
    int32_t first, count;
    if (set <= 0 || (uint32_t)set > filter_set_count) return 0;
    first = filter_sets[(set - 1) * 2];
    count = filter_sets[(set - 1) * 2 + 1];
    for (int32_t i = 0; i < count && (uint32_t)(first + i) < filter_rec_count; i++)
        if ((int)filter_recs[(size_t)(first + i) * FS_FILTER_FLOATS] == 1 &&
            !((int)filter_recs[(size_t)(first + i) * FS_FILTER_FLOATS + 14] & 24)) return 1;
    return 0;
}

/* A cross-channel ColorMatrix (the GS cannot mix channels): shapes inside the clip draw their recoloured atlas copy
 * (variant 4, tools/bake_filters.py variant_matrices; shapes only ever drawn under the matrix have it baked into
 * variant 0). */
#define FS_VARIANT_CMATRIX 4
static int cmatrix_depth;

static int set_has_cross_matrix(int32_t set) {
    int32_t first, count;
    if (set <= 0 || (uint32_t)set > filter_set_count) return 0;
    first = filter_sets[(set - 1) * 2];
    count = filter_sets[(set - 1) * 2 + 1];
    for (int32_t i = 0; i < count && (uint32_t)(first + i) < filter_rec_count; i++) {
        const float *f = filter_recs + (size_t)(first + i) * FS_FILTER_FLOATS, *m = f + 1;
        if ((int)f[0] == 6 && fabsf(m[1]) + fabsf(m[2]) + fabsf(m[3]) + fabsf(m[5]) + fabsf(m[7]) + fabsf(m[8]) +
                                     fabsf(m[10]) + fabsf(m[11]) + fabsf(m[13]) + fabsf(m[15]) + fabsf(m[16]) + fabsf(m[17]) > 0.01f)
            return 1;
    }
    return 0;
}

/* A script BlurFilter (native/app/filters.c: type 1, flag 8): blurX, blurY and passes of the first one, or 0. */
static int script_blur(int32_t set, float *bx, float *by, float *passes) {
    int32_t first, count;
    if (set <= 0 || (uint32_t)set > filter_set_count) return 0;
    first = filter_sets[(set - 1) * 2];
    count = filter_sets[(set - 1) * 2 + 1];
    for (int32_t i = 0; i < count && (uint32_t)(first + i) < filter_rec_count; i++) {
        const float *f = filter_recs + (size_t)(first + i) * FS_FILTER_FLOATS;
        if ((int)f[0] == 1 && ((int)f[14] & 24)) { *bx = f[9]; *by = f[10]; *passes = f[15]; return ((int)f[14] & 8) ? 1 : 2; }
    }
    return 0;
}

/* An outer glow / drop shadow with knockout shows only the filter: the object itself is not drawn (the FIGHT!
 * zoom-out ring). */
static int set_knockout(int32_t set) {
    int32_t first, count;
    if (set <= 0 || (uint32_t)set > filter_set_count) return 0;
    first = filter_sets[(set - 1) * 2];
    count = filter_sets[(set - 1) * 2 + 1];
    for (int32_t i = 0; i < count && (uint32_t)(first + i) < filter_rec_count; i++) {
        const float *f = filter_recs + (size_t)(first + i) * FS_FILTER_FLOATS;
        int type = (int)f[0], fl = (int)f[14];
        if ((type == 0 || type == 2) && (fl & 2) && !(fl & 1)) return 1;
    }
    return 0;
}

/* Inner glows / inner shadows (fl & 1) are baked into tile variant 5 of the shapes inside the clip
 * (tools/bake_filters.py inner_variants), drawn while inside a clip whose filter set has one. With knockout the
 * object is replaced by the glow (variant 5 is glow only, baked at strength 1): inner_ko gets the record strength,
 * which scales the variant's alpha, exact for strength <= 1 (the stats-panel flash 1262 tweens 1.7 -> 0). */
#define FS_VARIANT_INNER 5
static int inner_depth;
static float inner_ko = -1.0f;

static int set_inner(int32_t set, float *ko) {
    int32_t first, count;
    if (set <= 0 || (uint32_t)set > filter_set_count) return 0;
    first = filter_sets[(set - 1) * 2];
    count = filter_sets[(set - 1) * 2 + 1];
    for (int32_t i = 0; i < count && (uint32_t)(first + i) < filter_rec_count; i++) {
        const float *f = filter_recs + (size_t)(first + i) * FS_FILTER_FLOATS;
        int type = (int)f[0], fl = (int)f[14];
        if ((type == 0 || type == 2) && (fl & 1)) {
            if (fl & 2) *ko = f[13];
            return 1;
        }
    }
    return 0;
}

/* ColorMatrix records that are a per-channel scale plus offset (brightness / contrast; the backgrounds' -37) fold
 * into the node's colour transform exactly: M(cx(c)) = d * (c * m + a) + o. Other matrices are left out. */
static void fold_color_matrix(int32_t set, fs_cx *cx) {
    int32_t first, count;
    if (set <= 0 || (uint32_t)set > filter_set_count) return;
    first = filter_sets[(set - 1) * 2];
    count = filter_sets[(set - 1) * 2 + 1];
    for (int32_t i = 0; i < count && (uint32_t)(first + i) < filter_rec_count; i++) {
        const float *f = filter_recs + (size_t)(first + i) * FS_FILTER_FLOATS, *m = f + 1;
        if ((int)f[0] != 6) continue;
        if (fabsf(m[1]) + fabsf(m[2]) + fabsf(m[3]) + fabsf(m[5]) + fabsf(m[7]) + fabsf(m[8]) + fabsf(m[10]) +
                fabsf(m[11]) + fabsf(m[13]) + fabsf(m[15]) + fabsf(m[16]) + fabsf(m[17]) > 0.01f) continue;
        cx->mr *= m[0]; cx->ar = cx->ar * m[0] + m[4];
        cx->mg *= m[6]; cx->ag = cx->ag * m[6] + m[9];
        cx->mb *= m[12]; cx->ab = cx->ab * m[12] + m[14];
        cx->ma *= m[18]; cx->aa = cx->aa * m[18] + m[19];
    }
}

static int has_variant(uint32_t cid, int variant) {
    int32_t first, count;
    if (cid >= atlas_chars) return 0;
    first = atlas_index[cid * 2];
    count = atlas_index[cid * 2 + 1];
    for (int32_t i = 0; i < count; i++)
        if ((int)atlas_tiles[(size_t)(first + i) * FS_TILE_FLOATS + 1] == variant) return 1;
    return 0;
}

/* Script BlurFilter (the end-of-game screenshot: BitmapData.draw(_root) + BlurFilter 5 -> 15, quality 3).
 * The clip is rendered into an offscreen GS target (FRAME pointed at a locked VRAM surface of the texture
 * manager) at half resolution, box-downsampled by halves (a bilinear draw at half size averages exactly 2x2
 * texels) to the level whose texel s suits the blur, then drawn back as 3x3 offset taps of that texture, averaged
 * with running alpha (tap k at 1/k). Flash's box blur of width b with q passes has variance q (b^2 - 1) / 12 per
 * axis; the bilinear upscale of an s-px texel adds about s^2 / 6 and the taps 2/3 step^2. The capture is opaque
 * (the snapshot is an opaque BitmapData): the target is cleared to opaque black and its alpha forced to 1.
 * Returns 1 when the clip was drawn (else the caller draws it unblurred, as on the host). */
#define CAP_W 320
#define CAP_H 224
static int capturing;
uint32_t fs_blur_captures, fs_blur_captures_alpha;
#ifndef CF2_HOST
static GSSURFACE cap_surf[2];
static int cap_state;   /* 0 not made, 1 ready, -1 failed */

static void cap_rect(float x0, float y0, float x1, float y1, Color col) {
    prim_triangle t[2];
    t[0] = (prim_triangle){ x0, y0, x1, y0, x0, y1, col };
    t[1] = (prim_triangle){ x1, y0, x1, y1, x0, y1, col };
    draw_triangle_list(0, 0, t, 2);
}

/* uv (u0, v0) - (u1, v1): an inset of half a texel keeps the bilinear taps inside the captured area */
static void cap_quad(GSSURFACE *src, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, uint32_t alpha) {
    Color col = GS_SETREG_RGBAQ(0x80, 0x80, 0x80, alpha, 0);
    prim_tex_gouraud_triangle tr[2];
    tr[0] = (prim_tex_gouraud_triangle){ x0, y0, u0, v0, col, x1, y0, u1, v0, col, x0, y1, u0, v1, col };
    tr[1] = (prim_tex_gouraud_triangle){ x1, y0, u1, v0, col, x1, y1, u1, v1, col, x0, y1, u0, v1, col };
    draw_tex_triangle_gouraud_list(src, 0, 0, tr, 2);
}

/* FRAME := surface (fbmsk: bits kept), scissor := w x h */
static void cap_target(int ctx, GSSURFACE *t, int w, int h, uint32_t fbmsk) {
    set_register(GS_CACHE_FRAME + ctx, GS_SETREG_FRAME_1((t->Vram & ~GRAPHICS_TRANSFER_REQUEST_MASK) / 8192, t->TBW, GS_PSM_CT32, fbmsk));
    scissor_x0 = 0; scissor_y0 = 0; scissor_x1 = w - 1; scissor_y1 = h - 1;
    apply_scissor();
}

static int blur_capture(uint32_t n, const fs_mat *pm, const fs_cx *pc, int depth, float bx, float by, float passes) {
    GSCONTEXT *gs = getGSGLOBAL();
    int ctx = gs->PrimContext;
    float kx = sqrtf(render_base.a * render_base.a + render_base.b * render_base.b);
    float ky = sqrtf(render_base.c * render_base.c + render_base.d * render_base.d);
    float q = passes < 1.0f ? 1.0f : passes, b = bx > by ? bx : by;
    float var = q * fmaxf(b * b - 1.0f, 0.0f) / 12.0f * 0.25f * (kx + ky) * (kx + ky);
    float tex, step;
    int w = CAP_W, h = CAP_H, level = 0, sc[4];
    uint64_t frame, fba;
    fs_mat sm;
    GSSURFACE *cur;
    if (cap_state < 0) return 0;
    if (!cap_state) {
        cap_state = -1;
        for (int i = 0; i < 2; i++) {
            if (graphics_surface_init(&cap_surf[i]) < 0) return 0;
            cap_surf[i].Width = CAP_W; cap_surf[i].Height = CAP_H; cap_surf[i].PSM = GS_PSM_CT32;
            cap_surf[i].Filter = GS_FILTER_LINEAR; cap_surf[i].PageAligned = 1;
        }
        cap_state = 1;
    }
    flush();
    for (int i = 0; i < 2; i++)
        if (!graphics_surface_is_locked(&cap_surf[i]) &&
            (graphics_surface_bind_sync(&cap_surf[i]) == GRAPHICS_BIND_ERROR || !graphics_surface_lock(&cap_surf[i]))) return 0;
    for (int i = 0; i < 2; i++)
        if ((cap_surf[i].Vram & ~GRAPHICS_TRANSFER_REQUEST_MASK) % 8192) return 0;
    /* level: texel 2, 4 or 8 screen px, the coarsest whose bilinear part (s^2 / 6) is at most half the variance,
       so the taps stay about a texel apart (blur 5 / 10 / 15: 2 / 4 / 8 px) */
    tex = 2.0f;
    while (level < 2 && (tex * 2) * (tex * 2) / 6.0f <= var * 0.5f) { tex *= 2; level++; }
    step = sqrtf(fmaxf(var - tex * tex / 6.0f, 0.0f) * 1.5f);
    frame = get_register(GS_CACHE_FRAME + ctx);
    fba = get_register(GS_CACHE_FBA + ctx);
    sc[0] = scissor_x0; sc[1] = scissor_y0; sc[2] = scissor_x1; sc[3] = scissor_y1;
    batch_page = -1;
    if (blend_state) { set_screen_param(ALPHA_BLEND_EQUATION, GS_ALPHA_BLEND_NORMAL); blend_state = 0; }
    set_register(GS_CACHE_FBA + ctx, 0);
    cap_target(ctx, &cap_surf[0], w, h, 0);
    cap_rect(0, 0, (float)w, (float)h, GS_SETREG_RGBAQ(0, 0, 0, 0x80, 0));
    sm.a = pm->a * 0.5f; sm.c = pm->c * 0.5f; sm.tx = pm->tx * 0.5f;
    sm.b = pm->b * 0.5f; sm.d = pm->d * 0.5f; sm.ty = pm->ty * 0.5f;
    capturing = 1;
    {
        fs_mat rb = render_base;   /* script masks outside the clip: see blur_capture_alpha */
        render_base.a *= 0.5f; render_base.b *= 0.5f; render_base.c *= 0.5f;
        render_base.d *= 0.5f; render_base.tx *= 0.5f; render_base.ty *= 0.5f;
        render_node(n, &sm, pc, 0, depth);
        render_base = rb;
    }
    capturing = 0;
    flush();
    batch_page = -1;
    if (blend_state) { set_screen_param(ALPHA_BLEND_EQUATION, GS_ALPHA_BLEND_NORMAL); blend_state = 0; }
    cap_target(ctx, &cap_surf[0], w, h, 0x00FFFFFF);   /* alpha := 1 (RGB masked off) */
    cap_rect(0, 0, (float)w, (float)h, GS_SETREG_RGBAQ(0, 0, 0, 0x80, 0));
    cur = &cap_surf[0];
    for (int l = 0; l < level; l++) {   /* 320 -> 160 (surface 1) -> 80 (surface 0) */
        GSSURFACE *dst = &cap_surf[(l + 1) & 1];
        flush_gs_texcache();
        cap_target(ctx, dst, w / 2, h / 2, 0);
        cap_quad(cur, 0, 0, (float)(w / 2), (float)(h / 2), 0, 0, (float)w, (float)h, 0x80);
        w /= 2; h /= 2;
        cur = dst;
    }
    set_register(GS_CACHE_FRAME + ctx, frame);
    set_register(GS_CACHE_FBA + ctx, fba);
    scissor_x0 = sc[0]; scissor_y0 = sc[1]; scissor_x1 = sc[2]; scissor_y1 = sc[3];
    apply_scissor();
    flush_gs_texcache();
    {
        static const signed char order[9][2] = { { 0, 0 }, { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 },
                                                  { -1, -1 }, { 1, 1 }, { -1, 1 }, { 1, -1 } };
        for (int i = 0; i < 9; i++) {
            float x0 = order[i][0] * step, y0 = order[i][1] * step;
            cap_quad(cur, x0, y0, 640.0f + x0, 448.0f + y0, 0.5f, 0.5f, (float)w - 0.5f, (float)h - 0.5f,
                     channel(128.0f * pc->ma / (float)(i + 1) + 0.5f));
        }
    }
    for (int i = 0; i < 2; i++) graphics_surface_unlock(&cap_surf[i]);
    fs_blur_captures++;
    return 1;
}

/* Timeline blur over transparent art (flag 16: the player's body parts, motion blurs like blurY 40 with blurX 0,
 * over the level). Premultiplied capture: the target is cleared to transparent black and the clip drawn with the
 * normal blend, which leaves C * A in RGB exactly; its alpha is written only by fully opaque fragments (alpha test,
 * RGB-only on fail), so antialiased edges cannot punch holes into parts below them (the clip's own alpha is applied
 * at composite time instead). The blur is a per-axis box downsample (copy blend: a bilinear fetch between two
 * texels of the halved axis, at texel centres of the other) to the level whose bilinear upscale (texel t: variance
 * t^2 / 6) matches the box blur's q (b^2 - 1) / 12; colour and alpha are filtered alike. Composite, exact
 * premultiplied over in two passes: Cd * (1 - As), then + Cs * alpha. */
/* Fills GS pages [lo, hi) with black (boot: the console's VRAM still holds the previous program's pictures, shown
   before the first frame and sampled by anything read before its upload; PCSX2's starts zeroed) or, as a test aid,
   with one colour per page. Earlier note: test aid filling all 4 MB of GS memory with opaque-ish noise, as a console's VRAM holds the previous program's
   pictures (uLaunchELF/OPL) where PCSX2's starts zeroed: anything sampled from memory the port never wrote then shows
   up in the emulator too. Call before anything is uploaded. */
void fs_dirty_vram(int lo, int hi, int black) {
    GSCONTEXT *gs = getGSGLOBAL();
    int ctx = gs->PrimContext;
    uint64_t frame = get_register(GS_CACHE_FRAME + ctx);
    int sc[4] = {scissor_x0, scissor_y0, scissor_x1, scissor_y1};
    uint32_t r = 0x12345678u;
    set_register(GS_CACHE_FRAME + ctx, GS_SETREG_FRAME_1(0, 1024 / 64, GS_PSM_CT32, 0));
    scissor_x0 = 0; scissor_y0 = 0; scissor_x1 = 1023; scissor_y1 = 1023;
    apply_scissor();
    set_screen_param(ALPHA_BLEND_EQUATION, ALPHA_EQUATION(SRC_RGB, ZERO_RGB, ALPHA_FIX, ZERO_RGB, 0x80));  /* copy */
    (void)r;
    for (int y = 0; y < 1024; y += 32)      /* one colour per 8 KB GS page (64 x 32 CT32): R = page % 16, G = page / 16 */
        for (int x = 0; x < 1024; x += 64) {
            int pg = (y / 32) * 16 + x / 64;
            if (pg < lo || pg >= hi) continue;
            cap_rect((float)x, (float)y, (float)(x + 64), (float)(y + 32),
                     black ? GS_SETREG_RGBAQ(0, 0, 0, 0, 0) : GS_SETREG_RGBAQ((pg & 15) * 16 + 8, (pg >> 4) * 8 + 4, 0x80, 0x80, 0));
        }
    flush();
    set_screen_param(ALPHA_BLEND_EQUATION, GS_ALPHA_BLEND_NORMAL);
    set_register(GS_CACHE_FRAME + ctx, frame);
    scissor_x0 = sc[0]; scissor_y0 = sc[1]; scissor_x1 = sc[2]; scissor_y1 = sc[3];
    apply_scissor();
}

static int blur_capture_alpha(uint32_t n, const fs_mat *pm, const fs_cx *pc, int depth, float bx, float by, float passes) {
    GSCONTEXT *gs = getGSGLOBAL();
    int ctx = gs->PrimContext;
    float kx = sqrtf(render_base.a * render_base.a + render_base.b * render_base.b);
    float ky = sqrtf(render_base.c * render_base.c + render_base.d * render_base.d);
    float q = passes < 1.0f ? 1.0f : passes;
    float vx = q * fmaxf(bx * bx - 1.0f, 0.0f) / 12.0f * kx * kx, vy = q * fmaxf(by * by - 1.0f, 0.0f) / 12.0f * ky * ky;
    int w = CAP_W, h = CAP_H, tw, th, sc[4];
    uint64_t frame, fba, test, alpha;
    fs_mat sm;
    fs_cx cc = *pc;
    GSSURFACE *cur;
    if (vx < 1.0f && vy < 1.0f) return 0;   /* under a pixel: the half-resolution capture alone would blur more */
    if (cap_state < 0) return 0;
    if (!cap_state) {
        cap_state = -1;
        for (int i = 0; i < 2; i++) {
            if (graphics_surface_init(&cap_surf[i]) < 0) return 0;
            cap_surf[i].Width = CAP_W; cap_surf[i].Height = CAP_H; cap_surf[i].PSM = GS_PSM_CT32;
            cap_surf[i].Filter = GS_FILTER_LINEAR; cap_surf[i].PageAligned = 1;
        }
        cap_state = 1;
    }
    flush();
    for (int i = 0; i < 2; i++)
        if (!graphics_surface_is_locked(&cap_surf[i]) &&
            (graphics_surface_bind_sync(&cap_surf[i]) == GRAPHICS_BIND_ERROR || !graphics_surface_lock(&cap_surf[i]))) return 0;
    for (int i = 0; i < 2; i++)
        if ((cap_surf[i].Vram & ~GRAPHICS_TRANSFER_REQUEST_MASK) % 8192) return 0;
    /* final size per axis: texel t = sqrt(6 var) screen px (the bilinear upscale's tent then has the box blur's
       variance; for 2 passes, Flash's own profile is that tent), at most 640 / 4 px; halvings, then one step of
       ratio < 2 to the exact size */
    tw = vx < 1.0f ? CAP_W : (int)(640.0f / sqrtf(6.0f * vx) + 0.5f);
    th = vy < 1.0f ? CAP_H : (int)(448.0f / sqrtf(6.0f * vy) + 0.5f);
    if (tw < 4) tw = 4;
    if (th < 4) th = 4;
    if (tw > CAP_W) tw = CAP_W;
    if (th > CAP_H) th = CAP_H;
    frame = get_register(GS_CACHE_FRAME + ctx);
    fba = get_register(GS_CACHE_FBA + ctx);
    test = get_register(GS_CACHE_TEST + ctx);
    alpha = get_register(GS_CACHE_ALPHA + ctx);
    sc[0] = scissor_x0; sc[1] = scissor_y0; sc[2] = scissor_x1; sc[3] = scissor_y1;
    batch_page = -1;
    set_register(GS_CACHE_FBA + ctx, 0);
    cap_target(ctx, &cap_surf[0], w, h, 0);
    /* no alpha / destination-alpha test left over from the scene (mask passes): the clear writes alpha 0, which an
       alpha test would reject, leaving the previous capture in place */
    set_screen_param(ALPHA_TEST_ENABLE, 0);
    set_screen_param(DST_ALPHA_TEST_ENABLE, 0);
    set_screen_param(ALPHA_BLEND_EQUATION, ALPHA_EQUATION(SRC_RGB, ZERO_RGB, ALPHA_FIX, ZERO_RGB, 0x80));  /* copy */
    cap_rect(0, 0, (float)w, (float)h, GS_SETREG_RGBAQ(0, 0, 0, 0, 0));
    set_screen_param(ALPHA_BLEND_EQUATION, GS_ALPHA_BLEND_NORMAL);
    blend_state = 0;
    set_screen_param(ALPHA_TEST_ENABLE, 1);
    set_screen_param(ALPHA_TEST_METHOD, ALPHA_GEQUAL);
    set_screen_param(ALPHA_TEST_REF, 0x80);
    set_screen_param(ALPHA_TEST_FAIL, ALPHA_FAIL_RGB_ONLY);
    sm.a = pm->a * 0.5f; sm.c = pm->c * 0.5f; sm.tx = pm->tx * 0.5f;
    sm.b = pm->b * 0.5f; sm.d = pm->d * 0.5f; sm.ty = pm->ty * 0.5f;
    cc.ma = 1.0f; cc.aa = 0.0f;
    capturing = 1;
    {
        /* exact masks clear and test the target's alpha, which here is the capture's coverage: masks inside the
           clip clip to their bounds (scissor) instead (a trail shape masked to a small box came out full height) */
        int em = exact_masks;
        fs_mat rb = render_base;
        /* masks set by script (setMask) can live outside the clip: they are placed from render_base, so it gets the
           capture's half scale too */
        render_base.a *= 0.5f; render_base.b *= 0.5f; render_base.c *= 0.5f;
        render_base.d *= 0.5f; render_base.tx *= 0.5f; render_base.ty *= 0.5f;
        exact_masks = 0;
        render_node(n, &sm, &cc, 0, depth);
        exact_masks = em;
        render_base = rb;
    }
    capturing = 0;
    flush();
    batch_page = -1;
    set_screen_param(ALPHA_TEST_ENABLE, 0);
    set_screen_param(DST_ALPHA_TEST_ENABLE, 0);
    set_screen_param(ALPHA_BLEND_EQUATION, ALPHA_EQUATION(SRC_RGB, ZERO_RGB, ALPHA_FIX, ZERO_RGB, 0x80));
    blend_state = -1;
    cur = &cap_surf[0];
    for (int i = 0; w > tw || h > th; i++) {
        GSSURFACE *dst = &cap_surf[(i + 1) & 1];
        int nw = w / 2 > tw ? w / 2 : tw, nh = h / 2 > th ? h / 2 : th;
        flush_gs_texcache();
        cap_target(ctx, dst, nw, nh, 0);
        cap_quad(cur, 0, 0, (float)nw, (float)nh, 0, 0, (float)w, (float)h, 0x80);
        w = nw; h = nh;
        cur = dst;
    }
    set_register(GS_CACHE_FRAME + ctx, frame);
    set_register(GS_CACHE_FBA + ctx, fba);
    scissor_x0 = sc[0]; scissor_y0 = sc[1]; scissor_x1 = sc[2]; scissor_y1 = sc[3];
    apply_scissor();
    flush_gs_texcache();
    {
        /* Only over the clip's bounds grown by the blur (it is a few body parts, ~15 px each), and without dithering:
           each pass reads and rewrites the 16-bit framebuffer, and dithering it again on every full-screen pass (two
           per part, ~6 parts in a stomp) stacked the dither pattern into vertical stripes over the whole screen
           (seen on the console, and in PCSX2) */
        uint32_t a = channel(128.0f * pc->ma + pc->aa * 0.5f);
        uint64_t dthe = get_register(GS_CACHE_DTHE);
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        float mx = 3.0f * sqrtf(6.0f * fmaxf(vx, 1.0f)) + 4.0f, my = 3.0f * sqrtf(6.0f * fmaxf(vy, 1.0f)) + 4.0f;
        bounds_of(n, pm, &x0, &y0, &x1, &y1, 0);
        if (x0 > x1) goto composite_done;   /* nothing drawn */
        if ((int)floorf(x0 - mx) > scissor_x0) scissor_x0 = (int)floorf(x0 - mx);
        if ((int)floorf(y0 - my) > scissor_y0) scissor_y0 = (int)floorf(y0 - my);
        if ((int)ceilf(x1 + mx) < scissor_x1) scissor_x1 = (int)ceilf(x1 + mx);
        if ((int)ceilf(y1 + my) < scissor_y1) scissor_y1 = (int)ceilf(y1 + my);
        if (scissor_x0 > scissor_x1 || scissor_y0 > scissor_y1) goto composite_done;
        apply_scissor();
        set_register(GS_CACHE_DTHE, 0);
        set_screen_param(ALPHA_BLEND_EQUATION, ALPHA_EQUATION(ZERO_RGB, DST_RGB, SRC_ALPHA, DST_RGB, 0));   /* Cd (1 - As) */
        cap_quad(cur, 0, 0, 640.0f, 448.0f, 0.5f, 0.5f, (float)w - 0.5f, (float)h - 0.5f, a);
        set_screen_param(ALPHA_BLEND_EQUATION, ALPHA_EQUATION(SRC_RGB, ZERO_RGB, ALPHA_FIX, DST_RGB, a));   /* + Cs a */
        cap_quad(cur, 0, 0, 640.0f, 448.0f, 0.5f, 0.5f, (float)w - 0.5f, (float)h - 0.5f, 0x80);
        flush();
        set_register(GS_CACHE_DTHE, dthe);
    }
composite_done:
    scissor_x0 = sc[0]; scissor_y0 = sc[1]; scissor_x1 = sc[2]; scissor_y1 = sc[3];
    apply_scissor();
    set_register(GS_CACHE_TEST + ctx, test);
    set_register(GS_CACHE_ALPHA + ctx, alpha);
    set_screen_param(ALPHA_BLEND_EQUATION, GS_ALPHA_BLEND_NORMAL);
    blend_state = 0;
    /* evictable again (no CPU pixels, nothing to re-upload): locked they pinned 573 KB of VRAM for good */
    for (int i = 0; i < 2; i++) graphics_surface_unlock(&cap_surf[i]);
    fs_blur_captures_alpha++;
    return 1;
}
#else
void fs_dirty_vram(int lo, int hi, int black) { (void)lo; (void)hi; (void)black; }
static int blur_capture_alpha(uint32_t n, const fs_mat *pm, const fs_cx *pc, int depth, float bx, float by, float passes) {
    (void)n; (void)pm; (void)pc; (void)depth; (void)bx; (void)by; (void)passes;
    return 0;
}
static int blur_capture(uint32_t n, const fs_mat *pm, const fs_cx *pc, int depth, float bx, float by, float passes) {
    (void)n; (void)pm; (void)pc; (void)depth; (void)bx; (void)by; (void)passes;
    return 0;
}
#endif

/* DisplacementMapFilter (native/app/filters.c record type 8: [8, mapPoint.x, mapPoint.y, scaleX, scaleY, componentX,
 * componentY, map]): the respawn "teleripple". Flash: dst(x, y) = src(x + (cX(x, y) - 128) scaleX / 256,
 * y + (cY(x, y) - 128) scaleY / 256) in the filter's stage pixels, whose origin is the clip's bounds, with the map
 * placed at mapPoint; pixels outside the map are not displaced, a component of 0 displaces nothing, and samples
 * outside the clip are transparent (mode "color", colour 0, alpha 0). The maps the game uses are constant along
 * each row (tools/build_dispmaps.py checks it), so the clip is drawn once outside the map rectangle and once per
 * screen row inside it, shifted by that row's displacement. */
const uint8_t *fs_dmap_rows[FS_DMAPS];
int fs_dmap_w[FS_DMAPS], fs_dmap_h[FS_DMAPS];
static uint32_t disp_node = 0xFFFFFFFFu;

static const float *set_displacement(int32_t set) {
    int32_t first, count;
    if (set <= 0 || (uint32_t)set > filter_set_count) return NULL;
    first = filter_sets[(set - 1) * 2];
    count = filter_sets[(set - 1) * 2 + 1];
    for (int32_t i = 0; i < count && (uint32_t)(first + i) < filter_rec_count; i++) {
        const float *f = filter_recs + (size_t)(first + i) * FS_FILTER_FLOATS;
        if ((int)f[0] == 8) return f;
    }
    return NULL;
}

/* the map component value of map row r (the maps are greyscale and opaque: R = G = B, A = 255) */
static float dmap_value(int map, int comp, int r) {
    if (comp == 8) return 255.0f;
    if (comp != 1 && comp != 2 && comp != 4) return 128.0f;
    return (float)fs_dmap_rows[map][r];
}

static void scissor_draw(uint32_t n, const fs_mat *pm, const fs_cx *pc, int add, int depth, int x0, int y0, int x1, int y1,
                         const int sc[4]) {
    if (x0 < sc[0]) x0 = sc[0];
    if (y0 < sc[1]) y0 = sc[1];
    if (x1 > sc[2]) x1 = sc[2];
    if (y1 > sc[3]) y1 = sc[3];
    if (x1 < x0 || y1 < y0) return;
    scissor_x0 = x0; scissor_y0 = y0; scissor_x1 = x1; scissor_y1 = y1;
    apply_scissor();
    render_node(n, pm, pc, add, depth);
}

static int draw_displaced(uint32_t n, const fs_mat *pm, const fs_mat *m, const fs_cx *pc, int add, int depth, const float *f) {
    int map = (int)f[7], cx = (int)f[5], cy = (int)f[6], sc[4], X0, Y0, X1, Y1;
    float kx = render_base.a, ky = render_base.d, bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f, ox, oy, mx0, my0;
    if (map < 0 || map >= FS_DMAPS || !fs_dmap_rows[map] || kx <= 0 || ky <= 0) return 0;
    bounds_of(n, m, &bx0, &by0, &bx1, &by1, 0);
    if (bx0 > bx1) return 0;
    ox = floorf((bx0 - render_base.tx) / kx);
    oy = floorf((by0 - render_base.ty) / ky);
    mx0 = ox + f[1]; my0 = oy + f[2];
    X0 = (int)floorf(render_base.tx + mx0 * kx + 0.5f);
    Y0 = (int)floorf(render_base.ty + my0 * ky + 0.5f);
    X1 = (int)floorf(render_base.tx + (mx0 + fs_dmap_w[map]) * kx + 0.5f) - 1;
    Y1 = (int)floorf(render_base.ty + (my0 + fs_dmap_h[map]) * ky + 0.5f) - 1;
    flush();
    sc[0] = scissor_x0; sc[1] = scissor_y0; sc[2] = scissor_x1; sc[3] = scissor_y1;
    disp_node = n;
    /* outside the map: four bands */
    scissor_draw(n, pm, pc, add, depth, sc[0], sc[1], sc[2], Y0 - 1, sc);
    scissor_draw(n, pm, pc, add, depth, sc[0], Y1 + 1, sc[2], sc[3], sc);
    scissor_draw(n, pm, pc, add, depth, sc[0], Y0, X0 - 1, Y1, sc);
    scissor_draw(n, pm, pc, add, depth, X1 + 1, Y0, sc[2], Y1, sc);
    /* inside: runs of screen rows with the same displacement */
    for (int ys = Y0; ys <= Y1;) {
        int r = (int)floorf((ys + 0.5f - render_base.ty) / ky - my0), ye = ys;
        float dx, dy;
        if (r < 0) r = 0;
        if (r >= fs_dmap_h[map]) r = fs_dmap_h[map] - 1;
        dx = (dmap_value(map, cx, r) - 128.0f) * f[3] / 256.0f * kx;
        dy = (dmap_value(map, cy, r) - 128.0f) * f[4] / 256.0f * ky;
        while (ye + 1 <= Y1) {
            int r2 = (int)floorf((ye + 1 + 0.5f - render_base.ty) / ky - my0);
            if (r2 < 0) r2 = 0;
            if (r2 >= fs_dmap_h[map]) r2 = fs_dmap_h[map] - 1;
            if (fabsf((dmap_value(map, cx, r2) - 128.0f) * f[3] / 256.0f * kx - dx) > 0.25f ||
                fabsf((dmap_value(map, cy, r2) - 128.0f) * f[4] / 256.0f * ky - dy) > 0.25f) break;
            ye++;
        }
        {
            fs_mat sm = *pm;
            sm.tx -= dx;
            sm.ty -= dy;
            scissor_draw(n, &sm, pc, add, depth, X0, ys, X1, ye, sc);
        }
        ys = ye + 1;
    }
    flush();
    disp_node = 0xFFFFFFFFu;
    scissor_x0 = sc[0]; scissor_y0 = sc[1]; scissor_x1 = sc[2]; scissor_y1 = sc[3];
    apply_scissor();
    return 1;
}

/* Whether the taps of a filter may be drawn tile by tile instead of copy by copy: everything under `n` must go
   through emit() with a scissor that does not depend on the tap offset (no masks, no flat rect fills). */
static int tappable(uint32_t n, int depth) {
    int32_t *ni = node_i(n);
    if (depth > 64 || (ni[FS_FLAGS] & (FS_MASK | FS_MASKED)) || ni[FS_KIND] == FS_KIND_RECT) return 0;
    for (int32_t c = ni[FS_FIRST]; c >= 0 && (uint32_t)c < nodes_count; c = node_i(c)[FS_NEXT])
        if (!tappable((uint32_t)c, depth + 1)) return 0;
    return 1;
}

static void draw_filters(uint32_t n, int32_t set, const fs_mat *pm, const fs_cx *pc, int depth) {
    static const float dirs[8][2] = { { 1, 0 }, { 0.7071f, 0.7071f }, { 0, 1 }, { -0.7071f, 0.7071f },
                                      { -1, 0 }, { -0.7071f, -0.7071f }, { 0, -1 }, { 0.7071f, -0.7071f } };
    float k = sqrtf(fabsf(render_base.a * render_base.d - render_base.b * render_base.c));
    int32_t first, count;
    if ((uint32_t)set > filter_set_count) return;
    first = filter_sets[(set - 1) * 2];
    count = filter_sets[(set - 1) * 2 + 1];
    in_filter = 1;
    for (int32_t i = 0; i < count; i++) {
        const float *f = filter_recs + (size_t)(first + i) * FS_FILTER_FLOATS;
        int type = (int)f[0], fl = (int)f[14];
        float blur, radius, alpha, ox = 0, oy = 0;
        fs_cx gc;
        if ((uint32_t)(first + i) >= filter_rec_count) break;
        if ((type != 0 && type != 2) || (fl & 1)) continue;  /* glow / drop shadow, outer (knockout: see set_knockout) */
        blur = f[9] > f[10] ? f[9] : f[10];
        /* Flash glow profile: the box-blurred silhouette (extent E = blur * passes / 2 stage px) times strength:
         * ~min(1, strength / 2) at the edge, fading to 0 at E. About three of the 8 taps overlap at a point of the
         * edge, so each tap gets 1 - (1 - peak)^(1/3). Rings wider than 4 screen px are spread thinner. */
        {
            float passes = f[15] < 1.0f ? 1.0f : f[15];
            float extent = blur * passes * 0.5f * k, peak = f[13] * 0.5f * f[4] / 255.0f;
            radius = extent * 0.6f;
            if (radius < 1.0f) radius = 1.0f;
            if (radius > 4.0f) { peak *= 4.0f / radius; radius = 4.0f; }
            if (peak > 0.97f) peak = 0.97f;
            /* Text strokes are thinner than the tap ring: inside letters and between them the taps from both sides
             * pile up (~6 instead of ~3), where Flash's blur of a thin stroke stays faint. */
            alpha = 1.0f - powf(1.0f - peak, node_i(n)[FS_KIND] == FS_KIND_GLYPHS ? 1.0f / 6.0f : 1.0f / 3.0f);
        }
        if (alpha <= 0.02f) continue;
        if (type == 0) { ox = cosf(f[11]) * f[12] * k; oy = sinf(f[11]) * f[12] * k; }
        gc.mr = gc.mg = gc.mb = 0;
        gc.ma = pc->ma * alpha;
        /* The ancestors' colour transform also tints the filter output (a locked weapon icon's red "?" glow turns
         * grey with the rest of the silhouette). */
        gc.ar = f[1] * pc->mr + pc->ar; gc.ag = f[2] * pc->mg + pc->ag; gc.ab = f[3] * pc->mb + pc->ab; gc.aa = 0;
        /* Four diagonal taps for the settings screens, each with the opacity of two passes. */
        int step = 1, start = 0;
        if (fs_reduce_glow || (fs_dbg & 512)) {
            step = 2;
            start = 1;
            gc.ma = pc->ma * (1.0f - (1.0f - alpha) * (1.0f - alpha));
        }
        /* A black filter (the usual glow behind text and icons): normal blending of one colour does not depend on
         * the order of the layers, so the subtree is walked once and each tile drawn at every offset in a row. Copy by
         * copy, the pages of a text or icon alternated once per tap (customize screen: 539 batches, 19 fps). */
        if (gc.ar <= 1.0f && gc.ag <= 1.0f && gc.ab <= 1.0f && tappable(n, 0)) {
            tap_n = 0;
            for (int d = start; d < 8; d += step, tap_n++) {
                tap_dx[tap_n] = ox + dirs[d][0] * radius;
                tap_dy[tap_n] = oy + dirs[d][1] * radius;
                filter_taps++;
            }
            render_node(n, pm, &gc, 0, depth);
            tap_n = 0;
            continue;
        }
        for (int d = start; d < 8; d += step) {
            fs_mat tm = *pm;
            tm.tx += ox + dirs[d][0] * radius;
            tm.ty += oy + dirs[d][1] * radius;
            render_node(n, &tm, &gc, 0, depth);
            filter_taps++;
        }
    }
    in_filter = 0;
}

static void render_node(uint32_t n, const fs_mat *pm, const fs_cx *pc, int add, int depth) {
    int32_t *ni = node_i(n);
    float *nf = node_f(n);
    fs_mat m;
    fs_cx cx;
    int flags = ni[FS_FLAGS];
    int masked_saved[4];
    int masked = 0;
    mask_state masked_date = { 0, 0, 0, 0 };
    int blurred = 0, recoloured = 0, innered = 0;
    float saved_ko = inner_ko;
    if (!(flags & FS_VISIBLE) || depth > 64) return;
    mat_mul(&m, pm, nf + FS_A);
    if (flags & FS_HASCX) {
        cx.mr = pc->mr * nf[FS_MR]; cx.mg = pc->mg * nf[FS_MG]; cx.mb = pc->mb * nf[FS_MB]; cx.ma = pc->ma * nf[FS_MA];
        cx.ar = nf[FS_AR] * pc->mr + pc->ar; cx.ag = nf[FS_AG] * pc->mg + pc->ag; cx.ab = nf[FS_AB] * pc->mb + pc->ab; cx.aa = nf[FS_AA] * pc->ma + pc->aa;
    } else cx = *pc;
    if (ni[FS_EXTRA] > 0 && filters_on && filter_sets) fold_color_matrix(ni[FS_EXTRA], &cx);
    if (cx.ma <= 0.0f && cx.aa <= 0.0f) return;
    if (flags & FS_ADD) add = 1;
    if ((flags & FS_MASKED) && ni[FS_CLIP] >= 0 && (uint32_t)ni[FS_CLIP] < nodes_count) {
        fs_mat mm;
        world_matrix((uint32_t)ni[FS_CLIP], &render_base, &mm, 0);
        {
            float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
            int32_t mask = ni[FS_CLIP];
            masked_saved[0] = scissor_x0; masked_saved[1] = scissor_y0; masked_saved[2] = scissor_x1; masked_saved[3] = scissor_y1;
            bounds_of((uint32_t)mask, &mm, &bx0, &by0, &bx1, &by1, 0);
            if (bx0 > bx1) { bx0 = 1; bx1 = 0; by0 = 1; by1 = 0; }
            if ((int)floorf(bx0) > scissor_x0) scissor_x0 = (int)floorf(bx0);
            if ((int)floorf(by0) > scissor_y0) scissor_y0 = (int)floorf(by0);
            if ((int)ceilf(bx1) < scissor_x1) scissor_x1 = (int)ceilf(bx1);
            if ((int)ceilf(by1) < scissor_y1) scissor_y1 = (int)ceilf(by1);
            apply_scissor();
            masked = 1;
            mask_begin((uint32_t)mask, &mm, &masked_date);
        }
    }
    if (ni[FS_EXTRA] > 0 && filters_on && filter_sets) {
        if (set_has_blur(ni[FS_EXTRA])) { blurred = 1; blur_depth++; }
        if (set_has_cross_matrix(ni[FS_EXTRA])) { recoloured = 1; cmatrix_depth++; }
        if (set_inner(ni[FS_EXTRA], &inner_ko)) { innered = 1; inner_depth++; }
        if (!in_filter) {
            float sbx, sby, sq;
            draw_filters(n, ni[FS_EXTRA], pm, pc, depth);
            if (set_knockout(ni[FS_EXTRA])) goto done;
            if (!capturing && FS_CAPTURES_ON) {
                int mode = script_blur(ni[FS_EXTRA], &sbx, &sby, &sq);
                if (mode == 1 && blur_capture(n, pm, pc, depth, sbx, sby, sq)) goto done;
                if (mode == 2 && blur_capture_alpha(n, pm, pc, depth, sbx, sby, sq)) goto done;
            }
            if (n != disp_node) {
                const float *df = set_displacement(ni[FS_EXTRA]);
                if (df && draw_displaced(n, pm, &m, pc, add, depth, df)) goto done;
            }
        }
    }
    switch (ni[FS_KIND]) {
    case FS_KIND_SHAPE:
        if (inner_depth && has_variant((uint32_t)ni[FS_REF], FS_VARIANT_INNER)) {
            fs_cx ic = cx;
            int v = FS_VARIANT_INNER;
            /* strengths above 1 saturate: copies baked at 1.70 (variant 6) and 1.34 (variant 7), the frames of the
               stats-panel flash 1262 that have them */
            if (inner_ko > 1.52f && has_variant((uint32_t)ni[FS_REF], 6)) v = 6;
            else if (inner_ko > 1.17f && has_variant((uint32_t)ni[FS_REF], 7)) v = 7;
            else if (inner_ko >= 0.0f) { float k = inner_ko > 1.0f ? 1.0f : inner_ko; ic.ma *= k; ic.aa *= k; }
            draw_char((uint32_t)ni[FS_REF], v, &m, &ic, add);
            break;
        }
        if (inner_ko >= 0.0f) break;  /* knocked out, no glow variant */
        draw_char((uint32_t)ni[FS_REF], blur_depth && has_variant((uint32_t)ni[FS_REF], FS_VARIANT_BLUR) ? FS_VARIANT_BLUR :
                  cmatrix_depth && has_variant((uint32_t)ni[FS_REF], FS_VARIANT_CMATRIX) ? FS_VARIANT_CMATRIX : 0,
                  &m, &cx, add);
        if (debug_cover) {
            static const fs_cx red = { 1, 0, 0, 1, 0, 0, 0, 0 };
            draw_char((uint32_t)ni[FS_REF], FS_VARIANT_COVER, &m, &red, 0);
        }
        break;
    case FS_KIND_MORPH: draw_char((uint32_t)ni[FS_REF], nf[FS_RATIO] < 0.5f ? 0 : 1, &m, &cx, add); break;
    case FS_KIND_GLYPHS: draw_glyphs(n, &m, &cx); break;
    case FS_KIND_RECT: draw_rect_fill(n, &m, &cx); break;
    default: break;
    }
    {
        int32_t c = ni[FS_FIRST];
        int mask_active = 0, mask_depth = 0;
        int saved[4];
        mask_state layer = { 0, 0, 0, 0 };
        while (c >= 0 && (uint32_t)c < nodes_count) {
            int32_t *ci = node_i(c);
            if (mask_active && ci[FS_DEPTH] > mask_depth) {
                mask_end(&layer);
                pop_mask_rect(saved);
                mask_active = 0;
            }
            if (ci[FS_FLAGS] & FS_MASK) {
                fs_mat cm;
                if (mask_active) {
                    mask_end(&layer);
                    pop_mask_rect(saved);
                }
                mat_mul(&cm, &m, node_f(c) + FS_A);
                push_mask_rect((uint32_t)c, &cm, saved);
                mask_begin((uint32_t)c, &cm, &layer);
                mask_active = 1;
                mask_depth = ci[FS_CLIP];
            } else if (!(ci[FS_FLAGS] & FS_HIDDEN_MASK)) {
                render_node((uint32_t)c, &m, &cx, add, depth + 1);
            }
            c = ci[FS_NEXT];
        }
        if (mask_active) {
            mask_end(&layer);
            pop_mask_rect(saved);
        }
    }
done:
    if (masked) {
        mask_end(&masked_date);
        pop_mask_rect(masked_saved);
    }
    if (blurred) blur_depth--;
    if (recoloured) cmatrix_depth--;
    if (innered) inner_depth--;
    inner_ko = saved_ko;
}


float *geo_rects;
uint32_t geo_count;
float *geo_out;

static void geo_rect(uint32_t cid, const fs_mat *m, float *b) {
    const float *r;
    if (cid >= geo_count) return;
    r = geo_rects + (size_t)cid * 4;
    if (r[0] > r[2]) return;
    for (int a = 0; a < 2; a++)
        for (int c = 0; c < 2; c++) {
            float lx = r[a * 2], ly = r[1 + c * 2];
            float x = m->a * lx + m->c * ly + m->tx, y = m->b * lx + m->d * ly + m->ty;
            if (x < b[0]) b[0] = x;
            if (y < b[1]) b[1] = y;
            if (x > b[2]) b[2] = x;
            if (y > b[3]) b[3] = y;
        }
}

void geo_bounds(uint32_t n, const fs_mat *m, float *b, int depth) {
    int32_t *ni = node_i(n);
    if (depth > 64) return;
    /* A BitmapData snapshot measures as its bitmap: the rect node, not the frozen content it crops. */
    if (ni[FS_KIND] == FS_KIND_RECT) { bounds_rect(m, &b[0], &b[1], &b[2], &b[3]); return; }
    if ((ni[FS_FLAGS] & FS_MASKED) && ni[FS_CLIP] >= 0 && (uint32_t)ni[FS_CLIP] < nodes_count &&
        node_i((uint32_t)ni[FS_CLIP])[FS_KIND] == FS_KIND_RECT) return;
    if (ni[FS_KIND] == FS_KIND_SHAPE || ni[FS_KIND] == FS_KIND_MORPH) geo_rect((uint32_t)ni[FS_REF], m, b);
    for (int32_t c = ni[FS_FIRST]; c >= 0 && (uint32_t)c < nodes_count; c = node_i(c)[FS_NEXT]) {
        fs_mat cm;
        mat_mul(&cm, m, node_f(c) + FS_A);
        geo_bounds((uint32_t)c, &cm, b, depth + 1);
    }
}


/* One frame of the display list under `root`, with base matrix `base` (stage -> screen). Returns quads drawn. */
uint32_t fs_core_render(uint32_t root, const fs_mat *base_in) {
    fs_cx cx = { 1, 1, 1, 1, 0, 0, 0, 0 };
    render_base = *base_in;
    memset(page_missing, 0, sizeof(page_missing));
    memset(page_used, 0, sizeof(page_used));
#ifdef CF2_HOST
    memset(page_texels, 0, sizeof(page_texels));
    memset(page_screen, 0, sizeof(page_screen));
    memset(char_screen, 0, sizeof(char_screen));
#endif
    quads_drawn = 0;
#ifdef CF2_HOST
    host_b = host_q = 0;
#endif
    uint32_t rc0 = fs_cycles();
    batch_count = 0;
    batch_page = -1;
    batch_image = NULL;
    blend_state = 0;
    scissor_x0 = 0; scissor_y0 = 0; scissor_x1 = 639; scissor_y1 = 447;
    render_ctx = gsGlobal->PrimContext;
    mask_depth_active = 0; blur_depth = 0; cmatrix_depth = 0; inner_depth = 0; inner_ko = -1.0f; in_filter = 0;
    {
        int32_t *ri = node_i(root);
        if (ri[FS_FLAGS] & FS_VISIBLE) {
            fs_mat base = render_base;
            render_node(root, &base, &cx, 0, 0);
        }
    }
    flush();
    if (blend_state) set_screen_param(ALPHA_BLEND_EQUATION, GS_ALPHA_BLEND_NORMAL);
    blend_state = 0;
    rs_render_cyc += fs_cycles() - rc0;
    rs_quads += quads_drawn;
    rs_frames++;
    return quads_drawn;
}

/* MovieClip.hitTest(clip) for two plain clips: stage AABBs of both subtrees and their overlap. */
int fs_core_hit_clips(uint32_t na, uint32_t nb) {
    float a[4] = { 1e9f, 1e9f, -1e9f, -1e9f }, b[4] = { 1e9f, 1e9f, -1e9f, -1e9f };
    fs_mat ident = { 1, 0, 0, 1, 0, 0 }, m;
    world_matrix(na, &ident, &m, 0);
    geo_bounds(na, &m, a, 0);
    if (!(a[0] <= a[2])) return 0;
    world_matrix(nb, &ident, &m, 0);
    geo_bounds(nb, &m, b, 0);
    if (!(b[0] <= b[2])) return 0;
    return a[0] <= b[2] && b[0] <= a[2] && a[1] <= b[3] && b[1] <= a[3];
}

/* bounds: mode 0 parent space, 1 stage space, 2 own space; returns 0 when the node has no geometry. */
int fs_core_bounds(uint32_t n, int mode, float out[4]) {
    fs_mat m = { 1, 0, 0, 1, 0, 0 };
    float b[4] = { 1e9f, 1e9f, -1e9f, -1e9f };
    if (mode == 0) {
        const float *f = node_f(n) + FS_A;
        m = (fs_mat){ f[0], f[1], f[2], f[3], f[4], f[5] };
    } else if (mode == 1) {
        fs_mat ident = { 1, 0, 0, 1, 0, 0 };
        world_matrix(n, &ident, &m, 0);
    }
    geo_bounds(n, &m, b, 0);
    out[0] = b[0]; out[1] = b[1]; out[2] = b[2]; out[3] = b[3];
    return b[0] <= b[2];
}

/* atlas blob ('CF2A', u32 chars, u32 tiles, index, tiles) -> tiles, or -1 bad / -2 truncated / -3 memory. */
int fs_core_set_atlas(const uint8_t *p, size_t size) {
    uint32_t n, t;
    if (size < 12 || memcmp(p, "CF2A", 4)) return -1;
    memcpy(&n, p + 4, 4);
    memcpy(&t, p + 8, 4);
    if (12 + (size_t)n * 8 + (size_t)t * FS_TILE_FLOATS * 4 > size) return -2;
    free(atlas_index);
    free(atlas_tiles);
    atlas_index = malloc((size_t)n * 8);
    atlas_tiles = malloc((size_t)t * FS_TILE_FLOATS * 4 + 4);
    if (!atlas_index || !atlas_tiles) return -3;
    memcpy(atlas_index, p + 12, (size_t)n * 8);
    memcpy(atlas_tiles, p + 12 + (size_t)n * 8, (size_t)t * FS_TILE_FLOATS * 4);
    atlas_chars = n;
    atlas_count = t;
    return (int)t;
}
