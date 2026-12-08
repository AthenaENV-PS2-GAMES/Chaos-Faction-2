#ifndef CF2_FS_CORE_H
#define CF2_FS_CORE_H
/* FlashStage core: display-list renderer, bounds and hit tests over the shared node buffer. No QuickJS: the JS
   build binds it from quickjs/ath_flashstage.c, the native build (analysis/PLANO_C.md) calls it directly. */
#include <stddef.h>
#include <stdint.h>
#include <athena/flashstage.h>
#include <athena/image.h>

#define FS_MAX_PAGES 2048
#define FS_TILE_FLOATS 10
#define FS_GLYPH_FLOATS 8
#define FS_BATCH 64
#define FS_FILTER_FLOATS 24

typedef struct {
    float a, b, c, d, tx, ty;
} fs_mat;

typedef struct {
    float mr, mg, mb, ma, ar, ag, ab, aa;
} fs_cx;

extern uint8_t *nodes_data;
extern size_t nodes_size;
extern uint32_t nodes_count;
extern uint8_t *glyphs_data;
extern size_t glyphs_size;
extern int32_t *atlas_index;
extern float *atlas_tiles;
extern uint32_t atlas_chars, atlas_count;
extern AthenaImage *fs_page_img[FS_MAX_PAGES];
extern uint8_t page_missing[FS_MAX_PAGES];
extern uint8_t page_used[FS_MAX_PAGES];
extern uint32_t quads_drawn;
extern uint32_t rs_quads, rs_batches, rs_render_cyc, rs_submit_cyc, rs_frames, rs_brk_page, rs_brk_add, rs_brk_full;
extern fs_mat render_base;
extern int exact_masks, mask_depth_active, mask_scopes;
extern int debug_cover;
extern int32_t *filter_sets;
extern float *filter_recs;
extern uint32_t filter_set_count, filter_rec_count;
extern int filters_on, in_filter, fs_reduce_glow;
/* DisplacementMapFilter maps (one value per row, set by the app: native/app/filters.c) */
#define FS_DMAPS 4
extern const uint8_t *fs_dmap_rows[FS_DMAPS];
extern int fs_dmap_w[FS_DMAPS], fs_dmap_h[FS_DMAPS];
extern uint32_t filter_taps;
extern float *geo_rects;
extern uint32_t geo_count;
extern float *geo_out;

static inline int32_t *node_i(uint32_t n) { return (int32_t *)(nodes_data + (size_t)n * FS_NODE_WORDS * 4); }
static inline float *node_f(uint32_t n) { return (float *)(nodes_data + (size_t)n * FS_NODE_WORDS * 4); }

void bounds_of(uint32_t n, const fs_mat *m, float *bx0, float *by0, float *bx1, float *by1, int depth);
void bounds_rect(const fs_mat *m, float *bx0, float *by0, float *bx1, float *by1);
void world_matrix(uint32_t n, const fs_mat *base, fs_mat *out, int depth);
void geo_bounds(uint32_t n, const fs_mat *m, float *b, int depth);

uint32_t fs_core_render(uint32_t root, const fs_mat *base);
int fs_core_hit_clips(uint32_t na, uint32_t nb);
int fs_core_bounds(uint32_t n, int mode, float out[4]);
int fs_core_set_atlas(const uint8_t *p, size_t size);
#endif
