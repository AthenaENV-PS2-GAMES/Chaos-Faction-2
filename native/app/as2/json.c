/* JSON.parse into runtime values, for the game's asset tables (fonts.json, matchset.json, sounds...). Strings are
   kept as Latin-1 bytes like the rest of the runtime: \u escapes above 0xff become '?'. NULL on a syntax error. */
#include <stdlib.h>
#include <string.h>
#include "js.h"

typedef struct { const char *p, *end; int err; } JP;

static void ws(JP *j) { while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++; }

static V value(JP *j);

static Str *string(JP *j) {
    j->p++;   /* opening quote */
    size_t cap = 64, n = 0;
    char *b = malloc(cap);
    while (j->p < j->end && *j->p != '"') {
        char ch = *j->p++;
        if (ch == '\\' && j->p < j->end) {
            char e = *j->p++;
            switch (e) {
            case 'n': ch = '\n'; break;
            case 't': ch = '\t'; break;
            case 'r': ch = '\r'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'u': {
                unsigned u = 0;
                for (int i = 0; i < 4 && j->p < j->end; i++) {
                    char h = *j->p++;
                    u = u * 16 + (unsigned)(h >= '0' && h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                }
                ch = u <= 0xff ? (char)u : '?';
                break;
            }
            default: ch = e;
            }
        }
        if (n + 1 >= cap) b = realloc(b, cap *= 2);
        b[n++] = ch;
    }
    if (j->p < j->end) j->p++;
    else j->err = 1;
    Str *s = rt_atom(b, n);
    free(b);
    return s;
}

static V value(JP *j) {
    ws(j);
    if (j->p >= j->end) { j->err = 1; return UNDEF; }
    char c = *j->p;
    if (c == '{') {
        j->p++;
        Obj *o = rt_obj_new(rt_object_proto);
        ws(j);
        if (j->p < j->end && *j->p == '}') { j->p++; return vobj(o); }
        while (!j->err) {
            ws(j);
            if (j->p >= j->end || *j->p != '"') { j->err = 1; break; }
            Str *k = string(j);
            ws(j);
            if (j->p >= j->end || *j->p != ':') { j->err = 1; break; }
            j->p++;
            rt_set(vobj(o), k, value(j));
            ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == '}') { j->p++; break; }
            j->err = 1;
        }
        return vobj(o);
    }
    if (c == '[') {
        j->p++;
        Obj *a = rt_array_new(0);
        int32_t n = 0;
        ws(j);
        if (j->p < j->end && *j->p == ']') { j->p++; return vobj(a); }
        while (!j->err) {
            rt_set_v(vobj(a), vint(n++), value(j));
            ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == ']') { j->p++; break; }
            j->err = 1;
        }
        return vobj(a);
    }
    if (c == '"') return vstr(string(j));
    if (!strncmp(j->p, "true", 4)) { j->p += 4; return vbool(1); }
    if (!strncmp(j->p, "false", 5)) { j->p += 5; return vbool(0); }
    if (!strncmp(j->p, "null", 4)) { j->p += 4; return VNULL; }
    const char *s = j->p;
    while (j->p < j->end && strchr("+-0123456789.eE", *j->p)) j->p++;
    if (j->p == s) { j->err = 1; return UNDEF; }
    return vnum(rt_strnum(rt_atom(s, (size_t)(j->p - s))));
}

int js_json_parse(const char *text, size_t len, V *out) {
    JP j = {text, text + len, 0};
    *out = value(&j);
    return !j.err;
}
