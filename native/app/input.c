/* Buttons and input dispatch: game/flash.js buttonAt, hitBoundsButton, isMouseTarget, buttonEvent, setButtonState,
   initButtons, eachClip, broadcast, keyDown/keyUp, mouseMove, updateHover, mouseDown/mouseUp. */
#include "input.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Btn { int state, cid, idx; };

uint8_t key_state[CF2_INPUT_KEYS];
unsigned multitap_players;
int last_key, last_ascii;
V key_listeners, mouse_listeners;   /* arrays (Key/Mouse.addListener) */
extern V player_drag;

static Obj **buttons;               /* player.buttons (a Set: insertion order) */
static uint32_t n_buttons, cap_buttons;
static Obj **pending;
static uint32_t n_pending, cap_pending;
static V hover_v, pressed_v, focus_v;

/* CF2AS.b: cid -> its handlers */
static EvSet *btn_sets;
static int32_t *btn_cids;
static int n_btn_sets;

static const EvSet *btn_handlers(int cid) {
    for (int i = 0; i < n_btn_sets; i++) if (btn_cids[i] == cid) return &btn_sets[i];
    return NULL;
}

static void push_obj(Obj ***arr, uint32_t *n, uint32_t *cap, Obj *o) {
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 32;
        *arr = realloc(*arr, sizeof(Obj *) * *cap);
    }
    (*arr)[(*n)++] = o;
}

static void input_mark(void) {
    for (uint32_t i = 0; i < n_buttons; i++) rt_gc_mark_value(vobj(buttons[i]));
    for (uint32_t i = 0; i < n_pending; i++) rt_gc_mark_value(vobj(pending[i]));
}

void input_init(void) {
    int total = 0;
    for (int i = 0; js_table_b[i].key; i++) total++;
    btn_sets = calloc((size_t)total + 1, sizeof(EvSet));
    btn_cids = calloc((size_t)total + 1, sizeof(int32_t));
    for (int i = 0; js_table_b[i].key;) {
        int j = i;
        while (js_table_b[j].key && strcmp(js_table_b[j].key, js_table_b[i].key) == 0) j++;
        btn_sets[n_btn_sets] = (EvSet){&js_table_b[i], j - i};
        btn_cids[n_btn_sets++] = atoi(js_table_b[i].key);
        i = j;
    }
    key_listeners = vobj(rt_array_new(0));
    mouse_listeners = vobj(rt_array_new(0));
    rt_root(&key_listeners);
    rt_root(&mouse_listeners);
    rt_root(&hover_v);
    rt_root(&pressed_v);
    rt_root(&focus_v);
    gc_add_mark(input_mark);
}

void btn_init(Obj *o) {
    Clip *c = CL(o);
    c->btn = calloc(1, sizeof(Btn));
    c->btn->state = -1;
    c->btn->cid = c->cid;
    c->btn->idx = char_index(c->cid);
    push_obj(&buttons, &n_buttons, &cap_buttons, o);
    push_obj(&pending, &n_pending, &cap_pending, o);
}

void btn_forget(Obj *o) {
    for (uint32_t i = 0; i < n_buttons; i++)
        if (buttons[i] == o) {
            memmove(buttons + i, buttons + i + 1, sizeof(Obj *) * (n_buttons - i - 1));
            n_buttons--;
            return;
        }
}

int btn_index(Obj *o) { return CL(o)->btn->idx; }

void btn_bounds_world(Obj *clip, float out[4]);

/* state: 1 up, 2 over, 4 down */
void set_button_state(Obj *o, int state) {
    Clip *c = CL(o);
    Btn *b = c->btn;
    if (b->state == state) return;
    b->state = state;
    for (int i = (int)c->nkids - 1; i >= 0; i--) clip_remove(c->kids[i]);
    const int32_t *R = lib.buttonrecs;
    int start = lib.buttons[b->idx * 2], count = lib.buttons[b->idx * 2 + 1];
    for (int i = 0; i < count; i++) {
        const int32_t *r = R + (start + i) * 6;
        if (!(r[0] & state)) continue;
        Obj *ch = create_char(r[1], o, r[2], NULL);
        Clip *k = CL(ch);
        if (r[3] >= 0) { memcpy(NF + k->n * NODE_WORDS + 8, lib.matrices + r[3] * 6, 6 * sizeof(float)); k->dec = 0; }
        if (r[4] >= 0) {
            memcpy(NF + k->n * NODE_WORDS + 14, lib.cx + r[4] * 8, 8 * sizeof(float));
            NI[k->n * NODE_WORDS + 5] |= F_HASCX;
            k->alpha = lib.cx[r[4] * 8 + 3] * 100;
        }
        if (r[5] > 0) NI[k->n * NODE_WORDS + 23] = r[5];
        clip_insert(o, ch);
        construct(ch);
    }
}

void init_buttons(void) {
    while (n_pending) {
        Obj *b = pending[--n_pending];
        if (!CL(b)->removed && CL(b)->btn->state < 0) set_button_state(b, 1);
    }
}

static int fn_prop(Obj *o, const char *name, V *out) {
    *out = rt_get(vobj(o), rt_atomz(name));
    return out->tag == V_OBJ && out->o->kind == O_FUNC;
}

static int is_mouse_target(Obj *o) {
    Clip *c = CL(o);
    if (!c->enabled) return 0;
    if (c->btn) return 1;
    if (c->ev && (ev_get(c->ev, "press") || ev_get(c->ev, "release") || ev_get(c->ev, "rollOver") || ev_get(c->ev, "releaseOutside") ||
                  ev_get(c->ev, "rollOut"))) return 1;
    return rt_truthy(rt_get(vobj(o), rt_atomz("onRelease"))) || rt_truthy(rt_get(vobj(o), rt_atomz("onPress"))) ||
           rt_truthy(rt_get(vobj(o), rt_atomz("onRollOver")));
}

static Obj *best;
static float hx, hy;

static void visit_buttons(Obj *o) {
    Clip *c = CL(o);
    if (c->removed || !c->visible) return;
    if (is_mouse_target(o)) {
        float b[4];
        if (c->btn) btn_bounds_world(o, b);
        else bounds_of_clip(o, 1, b);
        if (hx >= b[0] && hx <= b[2] && hy >= b[1] && hy <= b[3]) best = o;
    }
    for (uint32_t i = 0; i < c->nkids; i++) visit_buttons(c->kids[i]);
}

/* every enabled, visible mouse target with its stage bounds (console focus navigation, diagnostics) */
static Obj **tg_list;
static float *tg_box;
static int tg_n, tg_cap;

static void visit_targets(Obj *o) {
    Clip *c = CL(o);
    if (c->removed || !c->visible) return;
    if (is_mouse_target(o)) {
        float b[4];
        if (c->btn) btn_bounds_world(o, b);
        else bounds_of_clip(o, 1, b);
        if (b[2] > b[0] && b[3] > b[1]) {
            if (tg_n == tg_cap) {
                tg_cap = tg_cap ? tg_cap * 2 : 64;
                tg_list = realloc(tg_list, sizeof(Obj *) * (size_t)tg_cap);
                tg_box = realloc(tg_box, sizeof(float) * 4 * (size_t)tg_cap);
            }
            tg_list[tg_n] = o;
            memcpy(tg_box + 4 * tg_n, b, sizeof b);
            tg_n++;
        }
    }
    for (uint32_t i = 0; i < c->nkids; i++) visit_targets(c->kids[i]);
}

int mouse_targets(Obj ***list, float **boxes) {
    tg_n = 0;
    visit_targets(player.root);
    *list = tg_list;
    *boxes = tg_box;
    return tg_n;
}

Obj *button_at(float x, float y) {
    best = NULL;
    hx = x;
    hy = y;
    visit_buttons(player.root);
    return best;
}

void button_event(Obj *o, const char *name) {
    if (!o || CL(o)->removed) return;
    Clip *c = CL(o);
    if (c->btn) {
        const EvSet *h = btn_handlers(c->cid);
        NativeFn f = ev_get(h, name);
        V pv = vobj(c->parent);
        if (f) queue_action(c->parent, f, UNDEF, "button", pv, 0);
        else if (h && !strcmp(name, "release") && (f = ev_get(h, "release, releaseOutside"))) queue_action(c->parent, f, UNDEF, "button", pv, 0);
    } else {
        NativeFn f = ev_get(c->ev, name);
        if (f) queue_action(o, f, UNDEF, "clip", vobj(o), 0);
    }
    static const char *const names[5][2] = {{"press", "onPress"}, {"release", "onRelease"}, {"rollOver", "onRollOver"},
                                            {"rollOut", "onRollOut"}, {"releaseOutside", "onReleaseOutside"}};
    for (int i = 0; i < 5; i++)
        if (!strcmp(name, names[i][0])) {
            V f;
            if (fn_prop(o, names[i][1], &f)) queue_action(o, NULL, f, names[i][1], vobj(o), 0);
        }
}

/* ---------- broadcast ---------- */
static const char *b_ev, *b_prop;

static void visit_broadcast(Obj *o) {
    Clip *c = CL(o);
    if (c->removed) return;
    if (c->loaded == 1) {
        NativeFn f = ev_get(c->ev, b_ev);
        if (f) queue_action(o, f, UNDEF, b_ev, vobj(o), 0);
        V p;
        if (b_prop && fn_prop(o, b_prop, &p)) queue_action(o, NULL, p, b_prop, vobj(o), 0);
    }
    uint32_t n = c->nkids;
    Obj *stack_kids[32];
    Obj **kids = n <= 32 ? stack_kids : malloc(sizeof(Obj *) * n);   /* c.$kids.slice() */
    memcpy(kids, c->kids, sizeof(Obj *) * n);
    for (uint32_t i = 0; i < n; i++) visit_broadcast(kids[i]);
    if (kids != stack_kids) free(kids);
}

static void broadcast(const char *ev, const char *prop, V listeners, const char *lprop) {
    b_ev = ev;
    b_prop = prop;
    visit_broadcast(player.root);
    Obj *ls = listeners.o;
    uint32_t n = ls->len;
    V *copy = malloc(sizeof(V) * (n ? n : 1));
    memcpy(copy, ls->elems, sizeof(V) * n);
    Str *k = rt_atomz(lprop);
    for (uint32_t i = 0; i < n; i++) {
        if (!rt_truthy(copy[i])) continue;
        V f = rt_get(copy[i], k);
        if (f.tag == V_OBJ && f.o->kind == O_FUNC) queue_action(player.root, NULL, f, lprop, copy[i], 0);
    }
    free(copy);
    run_actions();
}

static int key_press_code(const char *ev) {
    const char *want = ev + 9;   /* "keyPress:" */
    static const struct { const char *n; int c; } map[] = {{"<Enter>", 13}, {"<Space>", 32}, {"<Left>", 37}, {"<Right>", 39},
                                                          {"<Up>", 38}, {"<Down>", 40}, {"<Escape>", 27}};
    size_t len = strlen(want);
    if (len && want[0] == '"') { want++; len--; }
    char w[32];
    if (len >= sizeof w) len = sizeof w - 1;
    memcpy(w, want, len);
    w[len] = 0;
    if (len && w[len - 1] == '"') w[len - 1] = 0;
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++) if (!strcmp(map[i].n, w)) return map[i].c;
    int ch = (uint8_t)w[0];
    return ch >= 'a' && ch <= 'z' ? ch - 32 : ch;
}

void key_down(int code, int ascii) {
    if ((unsigned)code >= CF2_INPUT_KEYS) return;
    key_state[code] = 1;
    last_key = code;
    last_ascii = ascii;
    broadcast("keyDown", NULL, key_listeners, "onKeyDown");
    for (uint32_t i = 0; i < n_buttons; i++) {
        Obj *b = buttons[i];
        if (CL(b)->removed) continue;
        const EvSet *h = btn_handlers(CL(b)->cid);
        if (!h) continue;
        for (int e = 0; e < h->count; e++) {
            const char *k = h->first[e].ev;
            if (strncmp(k, "keyPress", 8)) continue;
            if (key_press_code(k) == code) queue_action(CL(b)->parent, h->first[e].fn, UNDEF, "keyPress", vobj(CL(b)->parent), 0);
        }
    }
    run_actions();
}

void key_up(int code) {
    if ((unsigned)code >= CF2_INPUT_KEYS) return;
    key_state[code] = 0;
    last_key = code;
    broadcast("keyUp", NULL, key_listeners, "onKeyUp");
}

int player_key_code(int player_id, int action) {
    if (player_id < 1 || player_id > CF2_LOCAL_PLAYERS || action < 1 || action > CF2_PLAYER_ACTIONS) return 0;
    if (player_id > 2 && action != 7)
        return CF2_KEYBOARD_KEYS + (player_id - 3) * CF2_PLAYER_ACTIONS + action - 1;
    char name[4];
    snprintf(name, sizeof name, "%c%d", player_id == 2 ? 'm' : 'c', action);
    int code = rt_toint32(rt_get(vobj(player.root), rt_atomz(name)));
    return code > 0 && code < CF2_KEYBOARD_KEYS ? code : 0;
}

void bounds_point_local(Obj *clip, float x, float y, float *ox, float *oy);

void mouse_move(float x, float y) {
    if (x == player.mouse_x && y == player.mouse_y) return;
    player.mouse_x = x;
    player.mouse_y = y;
    if (player_drag.tag == V_OBJ) {
        V cv = rt_get(player_drag, rt_atomz("clip"));
        Obj *c = cv.o;
        if (is_clip(cv) && !CL(c)->removed && CL(c)->parent) {
            float nx, ny;
            bounds_point_local(CL(c)->parent, x, y, &nx, &ny);
            V l = rt_get(player_drag, rt_atomz("l"));
            if (l.tag != V_UNDEF) {
                float L = rt_tonum(l), R = rt_tonum(rt_get(player_drag, rt_atomz("r")));
                float T = rt_tonum(rt_get(player_drag, rt_atomz("t"))), B = rt_tonum(rt_get(player_drag, rt_atomz("b")));
                nx = fmaxf(L, fminf(R, nx));
                ny = fmaxf(T, fminf(B, ny));
            }
            rt_set(cv, rt_atomz("_x"), vnum(nx));
            rt_set(cv, rt_atomz("_y"), vnum(ny));
        }
    }
    broadcast("mouseMove", "onMouseMove", mouse_listeners, "onMouseMove");
}

Obj *update_hover(void) {
    Obj *target = button_at(player.mouse_x, player.mouse_y);
    Obj *hover = hover_v.tag == V_OBJ ? hover_v.o : NULL, *pressed = pressed_v.tag == V_OBJ ? pressed_v.o : NULL;
    if (target != hover) {
        if (hover && !CL(hover)->removed) {
            if (CL(hover)->btn) set_button_state(hover, 1);
            button_event(hover, pressed == hover ? "dragOut" : "rollOut");
        }
        hover = target;
        hover_v = hover ? vobj(hover) : UNDEF;
        if (hover) {
            if (CL(hover)->btn) set_button_state(hover, pressed == hover ? 4 : 2);
            button_event(hover, pressed == hover ? "dragOver" : "rollOver");
        }
        run_actions();
    }
    return hover;
}

void mouse_down(void) {
    player.mouse_down = 1;
    broadcast("mouseDown", "onMouseDown", mouse_listeners, "onMouseDown");
    Obj *t = update_hover();
    if (t) {
        pressed_v = vobj(t);
        if (CL(t)->btn) set_button_state(t, 4);
        button_event(t, "press");
        run_actions();
    }
}

void mouse_up(void) {
    player.mouse_down = 0;
    broadcast("mouseUp", "onMouseUp", mouse_listeners, "onMouseUp");
    Obj *t = update_hover();
    if (pressed_v.tag == V_OBJ) {
        Obj *pressed = pressed_v.o;
        if (t == pressed) {
            if (CL(t)->btn) set_button_state(t, 2);
            button_event(t, "release");
        } else button_event(pressed, "releaseOutside");
        pressed_v = UNDEF;
        run_actions();
    }
}

/* ---------- console focus navigation (PS2 adaptation: the pad moves a focus between the buttons instead of a cursor) ----------
   The focus is one of the visible click targets; the virtual mouse sits on its centre, so the game's own rollOver /
   press / release code runs unchanged. */
static int clickable(Obj *o) {
    Clip *c = CL(o);
    if (c->btn) {
        const EvSet *h = btn_handlers(c->cid);
        if (!h) return 0;
        for (int i = 0; i < h->count; i++)
            if (strstr(h->first[i].ev, "press") || strstr(h->first[i].ev, "release")) return 1;
        return 0;
    }
    if (c->ev && (ev_get(c->ev, "press") || ev_get(c->ev, "release"))) return 1;
    return rt_truthy(rt_get(vobj(o), rt_atomz("onRelease"))) || rt_truthy(rt_get(vobj(o), rt_atomz("onPress")));
}

static int focus_user;
static Obj **fc_list;
static float *fc_box;
static int fc_n, fc_cap;

/* the focusable targets: clickable, on the stage, not a full-screen click blocker, the topmost at their centre;
   the sponsor links (getURL: nothing on a console) are left out */
static int focus_candidates(void) {
    Obj **tl;
    float *tb;
    int nt = mouse_targets(&tl, &tb);
    fc_n = 0;
    for (int i = 0; i < nt; i++) {
        float *b = tb + 4 * i, cx = (b[0] + b[2]) * 0.5f, cy = (b[1] + b[3]) * 0.5f;
        int cid = CL(tl[i])->cid;
        /* 274/275: sponsor links (getURL: nothing on a console); 28, 1389: drag bars of the dialogs */
        if (cid == 274 || cid == 275 || cid == 28 || cid == 1389) continue;
        /* clips whose frame script makes them a click blocker (onPress = function () {}; useHandCursor = false) */
        if (cid == 1981 || cid == 2757 || cid == 2760 || cid == 2942 || cid == 4887) continue;
        if (cx < 0 || cx > 800 || cy < 0 || cy > 600) continue;
        if ((b[2] - b[0]) * (b[3] - b[1]) > 0.3f * 800 * 600) continue;
        /* topmost at its centre: button_at keeps the LAST target of the same traversal holding the point, so a later
           target whose box holds the centre covers this one (box test over the list: no tree walk per candidate,
           which cost ~1 ms on the host / several on the EE for the 40 targets of character select) */
        int covered = 0;
        for (int j = i + 1; j < nt && !covered; j++) {
            float *c = tb + 4 * j;
            covered = cx >= c[0] && cx <= c[2] && cy >= c[1] && cy <= c[3];
        }
        if (covered) continue;
        V hc = rt_get(vobj(tl[i]), rt_atomz("useHandCursor"));   /* click blockers (empty onPress) turn the hand off */
        if (hc.tag == V_BOOL && !hc.i) continue;
        V nm = rt_get(vobj(tl[i]), rt_atomz("_name"));
        if (nm.tag == V_STR && !strcmp(nm.s->s, "fpsDisplay")) continue;
        if (!clickable(tl[i])) continue;
        if (fc_n == fc_cap) {
            fc_cap = fc_cap ? fc_cap * 2 : 64;
            fc_list = realloc(fc_list, sizeof(Obj *) * (size_t)fc_cap);
            fc_box = realloc(fc_box, sizeof(float) * 4 * (size_t)fc_cap);
        }
        fc_list[fc_n] = tl[i];
        memcpy(fc_box + 4 * fc_n, b, sizeof(float) * 4);
        fc_n++;
    }
    int k = fc_n;
    fc_n = k;
    /* a panel that holds other targets (a dialog's body) is not a focus stop of its own */
    k = 0;
    for (int i = 0; i < fc_n; i++) {
        float *b = fc_box + 4 * i;
        int holds = 0;
        for (int j = 0; j < fc_n && !holds; j++) {
            float *c = fc_box + 4 * j, cx = (c[0] + c[2]) * 0.5f, cy = (c[1] + c[3]) * 0.5f;
            holds = j != i && cx > b[0] && cx < b[2] && cy > b[1] && cy < b[3] && (c[2] - c[0]) * (c[3] - c[1]) < (b[2] - b[0]) * (b[3] - b[1]);
        }
        if (holds) continue;
        fc_list[k] = fc_list[i];
        memmove(fc_box + 4 * k, b, sizeof(float) * 4);
        k++;
    }
    return fc_n = k;
}

static int fc_find(Obj *o) {
    for (int i = 0; i < fc_n; i++) if (fc_list[i] == o) return i;
    return -1;
}

/* the first target in reading order (rows of ~24 px) */
static int is_back_arrow(const float *b) { return b[2] < 110 && b[1] > 80 && b[3] < 170; }

static int fc_first(void) {
    int best = -1;
    /* the setup screens (characters, rules) start on their "next" arrow, so X X X goes on with the defaults */
    for (int i = 0; i < fc_n; i++) if (CL(fc_list[i])->cid == 4283 || CL(fc_list[i])->cid == 4326) return i;
    for (int i = 0; i < fc_n; i++) {
        float *b = fc_box + 4 * i, *a = best >= 0 ? fc_box + 4 * best : NULL;
        /* the corner arrows (back: O's; the top right one: random level on the level screen) are not where a
           screen starts */
        if ((is_back_arrow(b) || (b[0] > 690 && b[1] > 80 && b[3] < 170)) && fc_n > 1) continue;
        if (!a || b[1] < a[1] - 24 || (fabsf(b[1] - a[1]) <= 24 && b[0] < a[0])) best = i;
    }
    return best;
}

/* dx,dy: -1/0/1 (one of them 0) to move, 0,0 to keep (or set) the focus. Returns 1 with the focus box. */
int focus_update(int dx, int dy, float box[4]) {
    focus_candidates();
    if (!fc_n) { focus_v = UNDEF; return 0; }
    int cur = focus_v.tag == V_OBJ ? fc_find(focus_v.o) : -1;
    /* until the player moves it, the focus is the screen's default, chosen again as the screen settles (buttons
       that slide in during a transition) */
    if (cur < 0) focus_user = 0;
    if (cur < 0 || (!focus_user && !dx && !dy)) cur = fc_first();
    else if (dx || dy) {
        focus_user = 1;
        float *a = fc_box + 4 * cur, ax = (a[0] + a[2]) * 0.5f, ay = (a[1] + a[3]) * 0.5f;
        float best = 1e30f;
        int bi = -1;
        for (int i = 0; i < fc_n; i++) {
            if (i == cur) continue;
            float *b = fc_box + 4 * i, bx = (b[0] + b[2]) * 0.5f, by = (b[1] + b[3]) * 0.5f;
            /* along: distance in the pressed direction (centre to centre); across: gap between the boxes on the
               other axis (0 when they overlap), weighted so a target in line wins over a nearer diagonal one */
            float along = dx ? (bx - ax) * (float)dx : (by - ay) * (float)dy;
            if (along < 4) continue;
            float across = dx ? fmaxf(0, fmaxf(b[1] - a[3], a[1] - b[3])) : fmaxf(0, fmaxf(b[0] - a[2], a[0] - b[2]));
            float off = dx ? fabsf(by - ay) : fabsf(bx - ax);
            /* in line (the boxes overlap on the other axis) beats everything; then the 45-degree cone; then the rest */
            float score = along + off * 2 + (across > 0 ? 1000 : 0) + (off > along ? 2000 : 0);
            if (score < best) { best = score; bi = i; }
        }
        if (bi >= 0) cur = bi;
    }
    focus_v = vobj(fc_list[cur]);
    memcpy(box, fc_box + 4 * cur, sizeof(float) * 4);
    return 1;
}

/* the "back" target of the screen (O button): a close button, else the back arrow at the top left */
int focus_back(float box[4]) {
    focus_candidates();
    int bi = -1;
    for (int i = 0; i < fc_n; i++) {
        V nm = rt_get(vobj(fc_list[i]), rt_atomz("_name"));
        float *b = fc_box + 4 * i;
        if (nm.tag == V_STR && (!strcmp(nm.s->s, "closebtn") || !strcmp(nm.s->s, "prevbutton"))) { bi = i; break; }
        if (is_back_arrow(b)) bi = i;
    }
    if (bi < 0) return 0;
    focus_user = 1;
    focus_v = vobj(fc_list[bi]);
    memcpy(box, fc_box + 4 * bi, sizeof(float) * 4);
    return 1;
}

void focus_set_at(float x, float y) {
    Obj *o = button_at(x, y);
    focus_user = 1;
    focus_v = o ? vobj(o) : UNDEF;
}

int focus_dump(void) {
    float fb[4];
    focus_candidates();
    /* reachability from the first focus over the four directions */
    int n = fc_n, seen[128] = {0}, q[128], qh = 0, qt = 0;
    Obj *objs[128];
    for (int i = 0; i < n && i < 128; i++) objs[i] = fc_list[i];
    int f = fc_first();
    if (f >= 0 && n <= 128) {
        seen[f] = 1; q[qt++] = f;
        while (qh < qt) {
            int c = q[qh++];
            static const int dd[4][2] = {{0, 1}, {1, 0}, {0, -1}, {-1, 0}};
            for (int d = 0; d < 4; d++) {
                focus_v = vobj(objs[c]);
                focus_update(dd[d][0], dd[d][1], fb);
                for (int j = 0; j < n; j++) if (objs[j] == focus_v.o && !seen[j]) { seen[j] = 1; q[qt++] = j; }
            }
        }
        printf("CF2_REACH %d/%d\n", qt, n);
        focus_candidates();
        for (int i = 0; i < n; i++) if (!seen[i]) printf("CF2_UNREACHED cid=%d box=%.0f,%.0f,%.0f,%.0f\n", CL(objs[i])->cid, fc_box[4*i], fc_box[4*i+1], fc_box[4*i+2], fc_box[4*i+3]);
        return n;
    }
    for (int i = 0; i < fc_n; i++) printf("CF2_FOCUSABLE cid=%d box=%.0f,%.0f,%.0f,%.0f\n", CL(fc_list[i])->cid, fc_box[4 * i], fc_box[4 * i + 1], fc_box[4 * i + 2], fc_box[4 * i + 3]);
    return fc_n;
}

/* focus the target of a character (e.g. the pause screen's RESUME for START); 1 with its box */
int focus_cid(int cid, float box[4]) {
    focus_candidates();
    for (int i = 0; i < fc_n; i++)
        if (CL(fc_list[i])->cid == cid) {
            focus_user = 1;
            focus_v = vobj(fc_list[i]);
            memcpy(box, fc_box + 4 * i, sizeof(float) * 4);
            return 1;
        }
    return 0;
}
