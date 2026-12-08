/* game/save.js: SharedObjects written to mc0:/CHAOSFAC2/<name>.json on flush() and when the root timeline stops
   on a new frame (Flash's unload save). The card I/O goes through save_hw_* (weak defaults: no card). */
#include "save.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int js_json_parse(const char *s, size_t n, V *out);

/* card backend: returns 0 when there is no card */
__attribute__((weak)) int save_hw_connected(void) { return 0; }
__attribute__((weak)) char *save_hw_read(const char *name, size_t *len) { (void)name; (void)len; return NULL; }
__attribute__((weak)) int save_hw_write_async(const char *name, const char *json, size_t len) { (void)name; (void)json; (void)len; return 0; }
__attribute__((weak)) int save_hw_poll(void) { return 1; }   /* 0 running, 1 done, -1 failed */

/* ---------- JSON.stringify ---------- */
typedef struct { char *b; size_t n, cap; } Buf;
static void put(Buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        b->cap = (b->n + n + 1) * 2;
        b->b = realloc(b->b, b->cap);
    }
    memcpy(b->b + b->n, s, n);
    b->n += n;
    b->b[b->n] = 0;
}
static void puts_(Buf *b, const char *s) { put(b, s, strlen(s)); }
static void put_str(Buf *b, const Str *s) {
    put(b, "\"", 1);
    for (uint32_t i = 0; i < s->len; i++) {
        unsigned char c = (unsigned char)s->s[i];
        char e[8];
        if (c == '"') puts_(b, "\\\"");
        else if (c == '\\') puts_(b, "\\\\");
        else if (c == '\n') puts_(b, "\\n");
        else if (c == '\r') puts_(b, "\\r");
        else if (c == '\t') puts_(b, "\\t");
        else if (c == '\b') puts_(b, "\\b");
        else if (c == '\f') puts_(b, "\\f");
        else if (c < 0x20) { snprintf(e, sizeof e, "\\u%04x", c); puts_(b, e); }
        else put(b, (const char *)&c, 1);
    }
    put(b, "\"", 1);
}

static int stringify(Buf *b, V v, int depth) {
    if (depth > 64) js_throw("TypeError: cyclic object value");
    switch (v.tag) {
    case V_UNDEF: return 0;
    case V_NULL: puts_(b, "null"); return 1;
    case V_BOOL: puts_(b, v.i ? "true" : "false"); return 1;
    case V_INT: case V_NUM: {
        float f = rt_tonum(v);
        if (!isfinite(f)) { puts_(b, "null"); return 1; }
        Str *s = rt_tostr(v);
        put(b, s->s, s->len);
        return 1;
    }
    case V_STR: put_str(b, v.s); return 1;
    default: break;
    }
    Obj *o = v.o;
    if (o->kind == O_FUNC) return 0;
    V tj = rt_get(v, rt_atomz("toJSON"));
    if (tj.tag == V_OBJ && tj.o->kind == O_FUNC) return stringify(b, js_call(tj, v, 0, NULL), depth + 1);
    if (o->kind == O_ARRAY) {
        put(b, "[", 1);
        for (uint32_t i = 0; i < o->len; i++) {
            if (i) put(b, ",", 1);
            if (!stringify(b, o->elems[i], depth + 1)) puts_(b, "null");
        }
        put(b, "]", 1);
        return 1;
    }
    put(b, "{", 1);
    Obj *keys = rt_keys_all(v);
    int first = 1;
    for (uint32_t i = 0; i < keys->len; i++) {
        Str *k = keys->elems[i].s;
        size_t mark = b->n;
        if (!first) put(b, ",", 1);
        put_str(b, k);
        put(b, ":", 1);
        if (!stringify(b, rt_get(v, k), depth + 1)) {
            b->n = mark;
            b->b[mark] = 0;
            continue;
        }
        first = 0;
    }
    put(b, "}", 1);
    return 1;
}

Str *json_stringify(V v) {
    Buf b = {0};
    if (!stringify(&b, v, 0)) { free(b.b); return NULL; }
    Str *s = rt_str(b.b, b.n);
    free(b.b);
    return s;
}

/* ---------- SharedObject persistence ---------- */
typedef struct { Str *name; V so; char *written; } Entry;
static Entry objects[16];
static int n_objects;
static int job_running, job_obj = -1;
static uint32_t queued;   /* bit per object */
static int32_t last_frame = -1;
static Str *k_data, *k_name;

static void save_mark(void) { for (int i = 0; i < n_objects; i++) rt_gc_mark_value(objects[i].so); }

static void file_name(Str *name, char *out, size_t cap) {
    size_t n = 0;
    for (uint32_t i = 0; i < name->len && n + 6 < cap; i++) {
        char c = name->s[i];
        out[n++] = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ? c : '_';
    }
    memcpy(out + n, ".json", 6);
}

static Entry *entry(V so) {
    for (int i = 0; i < n_objects; i++) if (objects[i].so.o == so.o) return &objects[i];
    return NULL;
}

void save_load(V so) {
    if (!k_data) {
        k_data = rt_atomz("data");
        k_name = rt_atomz("$name");
        gc_add_mark(save_mark);
    }
    if (n_objects == 16) return;
    Entry *e = &objects[n_objects++];
    e->so = so;
    e->name = rt_tostr(rt_get(so, k_name));
    e->written = NULL;
    if (!save_hw_connected()) return;
    char fn[96];
    file_name(e->name, fn, sizeof fn);
    size_t len;
    char *text = save_hw_read(fn, &len);
    if (!text) return;
    V d;
    if (js_json_parse(text, len, &d) && d.tag == V_OBJ) {
        V data = rt_get(so, k_data);
        Obj *keys = rt_keys_all(d);
        for (uint32_t i = 0; i < keys->len; i++) rt_set(data, keys->elems[i].s, rt_get(d, keys->elems[i].s));
        Str *j = json_stringify(data);
        if (j) e->written = strdup(j->s);
        printf("CF2_SAVE loaded %s %u %.160s\n", fn, (unsigned)len, j ? j->s : "");
    } else printf("CF2_SAVE load failed %s\n", fn);
    free(text);
}

static void write_entry(int idx) {
    Entry *e = &objects[idx];
    Str *json = json_stringify(rt_get(e->so, k_data));
    if (!json) return;
    if (e->written && !strcmp(e->written, json->s)) return;
    if (job_running) { queued |= 1u << idx; return; }
    if (!save_hw_connected()) return;
    char fn[96];
    file_name(e->name, fn, sizeof fn);
    if (!save_hw_write_async(fn, json->s, json->len)) { printf("CF2_SAVE write failed %s\n", fn); return; }
    job_running = 1;
    job_obj = idx;
    free(e->written);
    e->written = strdup(json->s);
}

void save_write(V so) {
    Entry *e = entry(so);
    if (e) write_entry((int)(e - objects));
}

void save_update(void) {
    if (job_running) {
        int st = save_hw_poll();
        if (st == 0) return;
        if (st < 0) {
            free(objects[job_obj].written);
            objects[job_obj].written = NULL;
            printf("CF2_SAVE failed\n");
        } else printf("CF2_SAVE wrote %s\n", objects[job_obj].name ? objects[job_obj].name->s : "?");
        job_running = 0;
        if (queued) {
            uint32_t q = queued;
            queued = 0;
            for (int i = 0; i < n_objects; i++) if (q & (1u << i)) write_entry(i);
        }
    }
    Clip *r = player.root ? CL(player.root) : NULL;
    int32_t fr = r && !r->playing ? r->fr : last_frame;
    if (fr != last_frame) {
        last_frame = fr;
        for (int i = 0; i < n_objects; i++) write_entry(i);
    }
}
