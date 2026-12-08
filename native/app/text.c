/* Text fields: game/flash.js freezeGlyphs, initText, stripHtml, varTarget/resolveVar/writeVar, setText, syncText,
   numberToString, layoutText, measure, and the text accessors. */
#include "text.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs.h"

#define GLYPH_FLOATS 8
#define GLYPH_TOTAL 16384
#define GLYPH_FROZEN 4096
#define GLYPH_LIVE (GLYPH_TOTAL - GLYPH_FROZEN)

static float *glyph_buf;
static int glyph_top, frozen_top = GLYPH_LIVE;

typedef struct { int16_t atlas; uint8_t present; float adv; } Glyph;
typedef struct { int id; float em, ascent, descent; Glyph g[256]; } Font;
static Font *fonts;
static int n_fonts;

static Obj **texts;
static uint32_t n_texts, cap_texts;

/* ---------- fonts (assets/fonts.json) ---------- */
int fonts_init(const char *base) {
    char path[256];
    size_t size;
    glyph_buf = calloc(GLYPH_FLOATS * GLYPH_TOTAL, sizeof(float));
    gc_add_mark(texts_mark);
    glyphs_data = (uint8_t *)glyph_buf;
    glyphs_size = GLYPH_FLOATS * GLYPH_TOTAL * sizeof(float);
    snprintf(path, sizeof path, "%sfonts.json", base);
    uint8_t *txt = cf2_read_file(path, &size);
    V fj;
    if (!txt || !js_json_parse((const char *)txt, size, &fj)) { printf("CF2_FATAL fonts %s\n", path); free(txt); return 0; }
    free(txt);
    Obj *ids = rt_keys_all(fj);
    fonts = calloc(ids->len ? ids->len : 1, sizeof(Font));
    Str *k_em = rt_atomz("em"), *k_asc = rt_atomz("ascent"), *k_desc = rt_atomz("descent"), *k_gl = rt_atomz("glyphs");
    for (uint32_t i = 0; i < ids->len; i++) {
        Str *id = rt_intern(ids->elems[i].s);
        V f = rt_get(fj, id);
        Font *F = &fonts[n_fonts++];
        F->id = (int)rt_strnum(id);
        F->em = rt_tonum(rt_get(f, k_em));
        F->ascent = rt_tonum(rt_get(f, k_asc));
        F->descent = rt_tonum(rt_get(f, k_desc));
        V gl = rt_get(f, k_gl);
        Obj *codes = rt_keys_all(gl);
        for (uint32_t c = 0; c < codes->len; c++) {
            Str *ck = rt_intern(codes->elems[c].s);
            int code = (int)rt_strnum(ck);
            if (code < 0 || code > 255) continue;
            V e = rt_get(gl, ck);
            F->g[code].atlas = (int16_t)rt_toint32(rt_get_v(e, vint(0)));
            F->g[code].adv = rt_tonum(rt_get_v(e, vint(1)));
            F->g[code].present = 1;
        }
    }
    return 1;
}

static Font *font_get(int id) {
    for (int i = 0; i < n_fonts; i++) if (fonts[i].id == id) return &fonts[i];
    return NULL;
}

static int upper(int ch) {
    if ((ch >= 'a' && ch <= 'z') || (ch >= 0xe0 && ch <= 0xfe && ch != 0xf7)) return ch - 32;
    return ch;
}

static const Glyph *glyph(const Font *F, int ch) {
    if (F->g[ch].present) return &F->g[ch];
    int u = upper(ch);
    return F->g[u].present ? &F->g[u] : NULL;
}

static float measure(const Font *F, const char *s, size_t n) {
    float w = 0;
    for (size_t i = 0; i < n; i++) {
        const Glyph *g = glyph(F, (uint8_t)s[i]);
        w += g ? g->adv : F->em * 0.3f;
    }
    return w;
}

/* A copy of glyph range [start, start + count) for frozen text (BitmapData.draw); returns its start. */
int freeze_glyphs(int start, int count) {
    if (count > GLYPH_FROZEN) return start;
    if (frozen_top + count > GLYPH_TOTAL) frozen_top = GLYPH_LIVE;
    int to = frozen_top;
    frozen_top += count;
    memmove(glyph_buf + to * GLYPH_FLOATS, glyph_buf + start * GLYPH_FLOATS, sizeof(float) * GLYPH_FLOATS * (size_t)count);
    return to;
}

/* ---------- stripHtml ---------- */
static int ieq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int x = (uint8_t)a[i], y = (uint8_t)b[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (x != y) return 0;
    }
    return 1;
}

static Str *strip_html(Str *s, int html) {
    if (!html || !s->len) return s;
    size_t n = s->len;
    char *a = malloc(n + 1), *b = malloc(n + 1);
    size_t m = 0;
    /* <br\s*\/?> and </p> -> \n */
    for (size_t i = 0; i < n;) {
        if (s->s[i] == '<' && i + 3 <= n && ieq(s->s + i + 1, "br", 2)) {
            size_t j = i + 3;
            while (j < n && (s->s[j] == ' ' || s->s[j] == '\t' || s->s[j] == '\n' || s->s[j] == '\r' || s->s[j] == '\f' || s->s[j] == '\v')) j++;
            if (j < n && s->s[j] == '/') j++;
            if (j < n && s->s[j] == '>') { a[m++] = '\n'; i = j + 1; continue; }
        }
        if (s->s[i] == '<' && i + 4 <= n && ieq(s->s + i + 1, "/p>", 3)) { a[m++] = '\n'; i += 4; continue; }
        a[m++] = s->s[i++];
    }
    /* <[^>]*> removed */
    size_t k = 0;
    for (size_t i = 0; i < m;) {
        if (a[i] == '<') {
            size_t j = i + 1;
            while (j < m && a[j] != '>') j++;
            if (j < m) { i = j + 1; continue; }
        }
        b[k++] = a[i++];
    }
    /* entities, one pass each in the JS order */
    static const char *const ent[5][2] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}};
    char *src = b, *dst = a;
    size_t len = k;
    for (int e = 0; e < 5; e++) {
        size_t el = strlen(ent[e][0]), o = 0;
        for (size_t i = 0; i < len;) {
            if (i + el <= len && memcmp(src + i, ent[e][0], el) == 0) { dst[o++] = ent[e][1][0]; i += el; }
            else dst[o++] = src[i++];
        }
        len = o;
        char *t = src; src = dst; dst = t;
    }
    if (len && src[len - 1] == '\n') len--;
    Str *r = rt_str(src, len);
    free(a);
    free(b);
    return r;
}

/* ---------- variables ---------- */
static V var_target(Obj *o, Str *name, Str **key) {
    V target = CL(o)->parent ? vobj(CL(o)->parent) : UNDEF;
    int cut = -1;
    for (int i = (int)name->len - 1; i >= 0; i--) if (name->s[i] == '.' || name->s[i] == ':') { cut = i; break; }
    *key = name;
    if (cut >= 0) {
        target = js_eval_path(target, rt_atom(name->s, (size_t)cut));
        *key = rt_atom(name->s + cut + 1, name->len - (uint32_t)cut - 1);
    }
    return target;
}

static V resolve_var(Obj *o, Str *name) {
    Str *k;
    V t = var_target(o, name, &k);
    if (is_nullish(t)) return UNDEF;
    return rt_get(t, k);
}

static void write_var(Obj *o, Str *name, V v) {
    Str *k;
    V t = var_target(o, name, &k);
    if (!is_nullish(t)) rt_set(t, k, v);
}

void text_init(Obj *o, int idx) {
    Clip *c = CL(o);
    const float *E = lib.edittext + idx * 16;
    Str *var = lib.strings[lib.edittextstr[idx * 2]];
    Str *init = lib.strings[lib.edittextstr[idx * 2 + 1]];
    Text *t = calloc(1, sizeof(Text));
    c->text = t;
    t->idx = idx;
    t->x0 = t->ox0 = E[0];
    t->y0 = E[1];
    t->x1 = t->ox1 = E[2];
    t->y1 = t->oy1 = E[3];
    t->font = (int)E[4];
    t->size = E[5];
    t->color = (((int)E[6] & 255) << 16) | (((int)E[7] & 255) << 8) | ((int)E[8] & 255);
    t->alpha = E[9];
    t->align = (int)E[10];
    t->left_margin = E[11];
    t->right_margin = E[12];
    t->indent = E[13];
    t->leading = E[14];
    t->flags = (int)E[15];
    t->variable = var->len ? var : NULL;
    t->value = vstr(strip_html(init, t->flags & 1));
    t->dirty = 1;
    t->start = -1;
    int32_t *ni = NI + c->n * NODE_WORDS;
    ni[3] = K_GLYPHS;
    ni[4] = -1;
    ni[6] = 0;
    if (n_texts == cap_texts) {
        cap_texts = cap_texts ? cap_texts * 2 : 64;
        texts = realloc(texts, sizeof(Obj *) * cap_texts);
    }
    texts[n_texts++] = o;
    if (t->variable) {
        V v = resolve_var(o, t->variable);
        if (v.tag == V_UNDEF && init->len) write_var(o, t->variable, t->value);
    }
}

void text_forget(Obj *o) {
    for (uint32_t i = 0; i < n_texts; i++)
        if (texts[i] == o) {
            memmove(texts + i, texts + i + 1, sizeof(Obj *) * (n_texts - i - 1));
            n_texts--;
            return;
        }
}

void text_free(Text *t) { free(t); }

void text_mark(Text *t) {
    rt_gc_mark_value(t->value);
    if (t->variable) rt_gc_mark_value(vstr(t->variable));
}

void texts_mark(void) {
    for (uint32_t i = 0; i < n_texts; i++) rt_gc_mark_value(vobj(texts[i]));
}

static void set_text(Obj *o, V v) {
    Text *t = CL(o)->text;
    Str *s = v.tag == V_UNDEF ? rt_atomz("") : rt_tostr(v);
    t->value = vstr(strip_html(s, t->flags & 1));
    if (t->variable) write_var(o, t->variable, t->value);
    t->dirty = 1;
}

static void sync_text(Obj *o) {
    Text *t = CL(o)->text;
    if (t->variable) {
        V v = resolve_var(o, t->variable);
        Str *s = v.tag == V_UNDEF ? rt_atomz("") : rt_tostr(v);
        s = strip_html(s, t->flags & 1);
        if (!rt_str_eq(s, t->value.s)) {
            t->value = vstr(s);
            t->dirty = 1;
        }
    }
    if (t->dirty) text_layout(o);
}

void text_sync_all(void) {
    /* syncText may run scripts' getters? no: plain reads; the list is stable during the walk */
    for (uint32_t i = 0; i < n_texts; i++) sync_text(texts[i]);
}

/* ---------- layout ---------- */
typedef struct { const char *s; size_t n; } Line;

void text_layout(Obj *o) {
    Clip *c = CL(o);
    Text *t = c->text;
    t->dirty = 0;
    Font *F = font_get(t->font);
    Str *text = t->value.s;
    int32_t *ni = NI + c->n * NODE_WORDS;
    if (!F) { ni[6] = 0; return; }
    float scale = t->size / F->em;
    float width = t->x1 - t->x0 - 4;
    /* \r\n? -> \n */
    char *buf = malloc(text->len + 1);
    size_t n = 0;
    for (uint32_t i = 0; i < text->len; i++) {
        if (text->s[i] == '\r') {
            buf[n++] = '\n';
            if (i + 1 < text->len && text->s[i + 1] == '\n') i++;
        } else buf[n++] = text->s[i];
    }
    int multiline = t->flags & 2, wrap = t->flags & 4;
    /* lines as (pointer, length) into buf, or into joined word runs (the words of a wrapped line are contiguous) */
    Line *lines = malloc(sizeof(Line) * (n + 1));
    int nl = 0;
    size_t ps = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i < n && buf[i] != '\n') continue;
        const char *para = buf + ps;
        size_t plen = i - ps;
        ps = i + 1;
        if (!wrap) { lines[nl++] = (Line){para, plen}; continue; }
        /* greedy words (flash.js): the line is always the substring from its first word to the current one;
           an empty line ('' is falsy) restarts at the next word, dropping the space */
        size_t ls = 0, le = 0, ws = 0;
        for (size_t j = 0; j <= plen; j++) {
            if (j < plen && para[j] != ' ') continue;
            if (le == ls) { ls = ws; le = j; }
            else if (measure(F, para + ls, j - ls) * scale > width) {
                lines[nl++] = (Line){para + ls, le - ls};
                ls = ws;
                le = j;
            } else le = j;
            ws = j + 1;
        }
        lines[nl++] = (Line){para + ls, le - ls};
    }
    if (!multiline && nl > 1 && !wrap) nl = 1;
    int need = 0;
    for (int i = 0; i < nl; i++) need += (int)lines[i].n;
    if (need > t->cap) {
        t->cap = need > 8 ? need : 8;
        if (glyph_top + t->cap > GLYPH_LIVE) glyph_top = 0;
        t->start = glyph_top;
        glyph_top += t->cap;
    }
    float line_h = (F->ascent + F->descent) * scale + t->leading;
    float max_w = 0;
    for (int i = 0; i < nl; i++) max_w = fmaxf(max_w, measure(F, lines[i].s, lines[i].n) * scale);
    t->text_w = max_w;
    t->text_h = nl ? nl * line_h - t->leading : 0;
    if (t->auto_size) {
        t->y1 = t->y0 + t->text_h + 4;
        if (!wrap) {
            float w = max_w + 4 + t->left_margin + t->right_margin;
            if (t->auto_size == 3) t->x0 = t->ox1 - w;
            else if (t->auto_size == 2) t->x0 = (t->ox0 + t->ox1) / 2 - w / 2;
            else t->x0 = t->ox0;
            t->x1 = t->x0 + w;
        }
    }
    float y = t->y0 + 2 + F->ascent * scale;
    int g = t->start * GLYPH_FLOATS, count = 0;
    float r = (float)((t->color >> 16) & 255), gg = (float)((t->color >> 8) & 255), b = (float)(t->color & 255);
    for (int li = 0; li < nl; li++) {
        float w = measure(F, lines[li].s, lines[li].n) * scale;
        float x = t->x0 + 2 + t->left_margin;
        if (t->align == 1) x = t->x1 - 2 - t->right_margin - w;
        else if (t->align == 2) x = (t->x0 + t->x1) / 2 - w / 2;
        for (size_t i = 0; i < lines[li].n; i++) {
            const Glyph *gl = glyph(F, (uint8_t)lines[li].s[i]);
            if (!gl) { x += F->em * 0.3f * scale; continue; }
            if (gl->atlas >= 0) {
                float *G = glyph_buf + g;
                G[0] = gl->atlas; G[1] = x; G[2] = y; G[3] = scale;
                G[4] = r; G[5] = gg; G[6] = b; G[7] = t->alpha;
                g += GLYPH_FLOATS;
                count++;
            }
            x += gl->adv * scale;
        }
        y += line_h;
    }
    ni[4] = t->start;
    ni[6] = count;
    free(lines);
    free(buf);
}

void text_box(Text *t, float *x0, float *y0, float *x1, float *y1) {
    *x0 = t->x0; *y0 = t->y0; *x1 = t->x1; *y1 = t->y1;
}

void text_layout_for_bounds(Obj *o) {
    Text *t = CL(o)->text;
    if (t->dirty && t->auto_size) text_layout(o);
}

static const char *const auto_names[4] = {"none", "left", "center", "right"};

V text_get(Obj *o, int bid) {
    Text *t = CL(o)->text;
    switch (bid) {
    case B_TEXT: case B_HTMLTEXT: return t->value;
    case B_AUTOSIZE: return vstr(rt_atomz(auto_names[t->auto_size]));
    case B_TEXTWIDTH: if (t->dirty) text_layout(o); return vnum(t->text_w);
    case B_TEXTHEIGHT: if (t->dirty) text_layout(o); return vnum(t->text_h);
    case B_TEXTCOLOR: return vint(t->color);
    }
    return UNDEF;
}

void text_set(Obj *o, int bid, V v) {
    Text *t = CL(o)->text;
    switch (bid) {
    case B_TEXT: case B_HTMLTEXT: set_text(o, v); return;
    case B_TEXTCOLOR: t->color = rt_toint32(v); t->dirty = 1; return;
    case B_AUTOSIZE: {
        int m = 0;
        if (v.tag == V_BOOL && v.i) m = 1;
        else if (v.tag == V_STR) {
            for (int i = 1; i < 4; i++)
                if (v.s->len == strlen(auto_names[i]) && ieq(v.s->s, auto_names[i], v.s->len)) m = i;
        }
        if (m == t->auto_size) return;
        if (!m) { t->x0 = t->ox0; t->x1 = t->ox1; t->y1 = t->oy1; }
        t->auto_size = m;
        t->dirty = 1;
        return;
    }
    }
}
