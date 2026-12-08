/* Text fields of the native runtime (game/flash.js "text fields"). */
#ifndef CF2_TEXT_H
#define CF2_TEXT_H
#include "clip.h"

struct Text {
    int idx;
    float x0, y0, x1, y1, ox0, ox1, oy1;
    int font;
    float size;
    int32_t color;
    float alpha;
    int align;
    float left_margin, right_margin, indent, leading;
    int flags;
    Str *variable;      /* NULL or the variable name */
    V value;            /* string */
    int dirty;
    int start, count, cap;
    int auto_size;      /* 0 none, 1 left, 2 center, 3 right */
    float text_w, text_h;
};

int fonts_init(const char *base);
void text_box(Text *t, float *x0, float *y0, float *x1, float *y1);
void text_layout_for_bounds(Obj *clip);
void text_forget(Obj *clip);
void text_mark(Text *t);
void texts_mark(void);
void text_free(Text *t);
void text_layout(Obj *clip);
int freeze_glyphs(int start, int count);
int js_json_parse(const char *text, size_t len, V *out);
V js_eval_path(V base, Str *path);   /* $G.$eval (globals.c) */
#endif
