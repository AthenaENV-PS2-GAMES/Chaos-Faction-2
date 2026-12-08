/*
 * MovieClip runtime of the native build: the C port of game/flash.js (analysis/PLANO_C.md, milestone 5).
 *
 * The structure follows flash.js function by function (same names, same order of effects), because the JS build is
 * the reference the tours and the Ruffle comparison validated. A MovieClip is an Obj (O_CLIP) of the value runtime
 * whose payload is a Clip; the accessors of the Flash API (_x, _rotation, _width, onEnterFrame...) are hooks keyed by
 * the atoms' builtin ids, the methods (gotoAndStop, attachMovie...) native functions on MovieClip.prototype.
 */
#ifndef CF2_CLIP_H
#define CF2_CLIP_H
#include <stdint.h>
#include "as2/js.h"

#define NODE_WORDS 24
#define MAX_NODES 12288
enum { F_VISIBLE = 1, F_ADD = 2, F_MASK = 4, F_HASCX = 8, F_MASKED = 16, F_HIDDEN_MASK = 32 };
enum { K_CLIP = 0, K_SHAPE = 1, K_MORPH = 2, K_GLYPHS = 3, K_RECT = 4 };
enum { T_SHAPE = 1, T_SPRITE = 2, T_BUTTON = 3, T_TEXT = 4, T_EDIT = 5, T_MORPH = 6 };
enum { OP_PLACE = 1, OP_MOVE = 2, OP_REPLACE = 3, OP_REMOVE = 4 };
#define SCRIPT_DEPTH 16384

extern int32_t *NI;
extern float *NF;

/* ---- library (assets/lib.bin, lib.txt) ---- */
typedef struct {
    int32_t *chars, *sprites, *frames, *ops, *labels, *framesounds, *buttons, *buttonrecs, *edittextstr, *exports,
        *sounds, *filtersets;
    float *matrices, *cx, *edittext, *morphs, *bounds, *filters;
    uint32_t n_chars, n_sprites, n_exports, n_filtersets, n_filters, n_bounds;
    Str **strings;
    uint32_t n_strings;
    Obj *export_map;    /* name -> cid */
    Obj **label_cache;  /* per sprite: label -> frame */
    Obj **label_lower;
} Lib;
extern Lib lib;
int lib_init(const char *base);
static inline int char_type(int cid) { return (int)((uint32_t)lib.chars[cid] >> 24); }
static inline int char_index(int cid) { return lib.chars[cid] & 0xffffff; }

/* ---- clip events (CF2AS.c entries of one placement, or a button's CF2AS.b) ---- */
typedef struct {
    const JsEntry *first;
    int count;
} EvSet;
NativeFn ev_get(const EvSet *ev, const char *name);

typedef struct Text Text;   /* text.c */
typedef struct Btn Btn;     /* buttons */

typedef struct Clip {
    Obj *obj;
    Obj *parent;
    Str *name;
    Obj **kids;             /* sorted by depth */
    uint32_t nkids, kcap;
    int32_t cid, depth, n, sp, tot, born, fr, pf;
    uint8_t playing, removed, dec, scripted, quiet, enabled, visible, attached, script_depth, shape;
    uint8_t by_script;
    int16_t dyn_filter;  /* filters.c: 1 + dynamic filter-set slot of script-assigned filters, 0 none */   /* attachMovie / duplicateMovieClip / createEmptyMovieClip: the timeline never removes it
                            (Ruffle placed_by_script), whatever its depth */
    int8_t loaded;          /* -1: never constructed (JS undefined) */
    float alpha;
    const EvSet *ev;
    V oef;                  /* onEnterFrame */
    float xs, ys, rx, ry, trx, tcx, tsx, try_, tcy, tsy;
    Text *text;
    Btn *btn;
    V sound, filters, hit_area;
    Obj *mask_clip;
    int32_t *frozen;        /* node ids of a bitmap copy */
    uint32_t nfrozen;
} Clip;

/* builtin property ids (atoms' STR_BID), clip.c bid_names */
enum {
    B_NONE, B_X, B_Y, B_XSCALE, B_YSCALE, B_ROTATION, B_ALPHA, B_VISIBLE, B_NAME, B_CURRENTFRAME, B_TOTALFRAMES,
    B_FRAMESLOADED, B_TARGET, B_WIDTH, B_HEIGHT, B_XMOUSE, B_YMOUSE, B_QUALITY, B_HIGHQUALITY, B_DROPTARGET, B_URL,
    B_ENABLED, B_BLENDMODE, B_FILTERS, B_CACHEASBITMAP, B_TEXT, B_HTMLTEXT, B_AUTOSIZE, B_TEXTWIDTH, B_TEXTHEIGHT,
    B_TEXTCOLOR, B_LOCKROOT, B_USEHANDCURSOR, B_TABENABLED, B_ONENTERFRAME, B_HITAREA, B_COUNT
};

static inline Clip *CL(Obj *o) { return (Clip *)o->host; }
static inline int is_clip(V v) { return v.tag == V_OBJ && v.o->kind == O_CLIP; }

typedef struct {
    Obj *root;
    int frame_count;
    float mouse_x, mouse_y;
    int mouse_down;
    V quality;
    V G;                    /* $G */
} Player;
extern Player player;
extern Obj *clip_proto;     /* MovieClip.prototype */

/* flash.js API */
void clip_runtime_init(void);           /* after js_runtime_init */
Obj *clip_new(int cid, Obj *parent, int depth, Str *name);
Obj *create_char(int cid, Obj *parent, int depth, Str *name);
void clip_insert(Obj *parent, Obj *child);
void clip_detach(Obj *parent, Obj *child);
void clip_remove(Obj *c);
void clip_destroy(Obj *c);
Obj *clip_child_at(Obj *parent, int depth);
void clip_link(Obj *parent);
void wake(Obj *c);
void decompose(Clip *c);
void recompose(Clip *c);
Obj *create_root(void);
void start_root(void);
void tick(void);
void run_actions(void);
void queue_action(Obj *clip, NativeFn raw, V fn, const char *where, V self, int unload);
void goto_frame(Obj *clip, int target);
int frame_arg(Obj *clip, V f);
Obj *attach(Obj *parent, int cid, Str *name, V depth, V init, const EvSet *ev);
void construct(Obj *clip);
int cf2_instance_counter(void);         /* ++instanceCounter */
Obj *sprite_labels(int sp);
Obj *empty_child(Obj *o, Str *name, V depth);
uint8_t *cf2_read_file(const char *path, size_t *size);
int32_t node_alloc(int kind, int ref);
void node_free(int32_t n);
extern const int32_t *node_template_words(void);
void world_matrix_of(Obj *clip, float m[6]);
void gc_add_mark(void (*fn)(void));    /* runtime roots outside the clip tree */
void report_error(const char *where, int cid, int fr, const char *msg);

/* collaborators (later files: geometry, text, buttons, bitmaps, sound) */
void bounds_of_clip(Obj *clip, int mode, float out[4]);
extern void (*frame_sound_hook)(int sound, Obj *clip);
void text_init(Obj *clip, int idx);
void text_sync_all(void);
V text_get(Obj *clip, int bid);
void text_set(Obj *clip, int bid, V v);
void btn_init(Obj *clip);
void btn_forget(Obj *clip);
void bitmap_attach(Obj *clip, V bm, V depth);
void sound_stop_clip(V sound);
void intervals_tick(void);
void filters_assign(Clip *c, V v);   /* filters.c */
void filters_release(Clip *c);
void filters_init(Obj *filters_ns, Obj *geom_ns);
#endif
