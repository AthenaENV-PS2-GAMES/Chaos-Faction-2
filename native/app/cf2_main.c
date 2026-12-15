/*
 * Chaos Faction 2, native runtime (RUNTIME=native, no QuickJS): entry point. See analysis/PLANO_C.md.
 * main.js + game/input.js in C: boot, the 38 ticks/s loop (up to 3 ticks per presented frame, draw at least every
 * 66 ms when behind), the DualShock 2 mapped to the keys and mouse the game reads, CF2_PERF lines.
 * A tour (assets/cf2_tour.txt, tests/tour/*.txt) drives the same scripted runs as tests/tour_plan.js + flow_plan.js.
 */
#include <debug.h>
#include <kernel.h>
#include <libpad.h>
#include <math.h>
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <athena.h>
#include <athena/job.h>
#include <athena/disc_io.h>
#include <athena/gamepad.h>
#include <athena/graphics.h>
#include <athena/graphics/sync.h>
#include <athena/graphics/texture_manager.h>
#include <athena/memory.h>
#include <athena/sound.h>
#include <athena/screen.h>
#include <athena/thread.h>
#include <athena/video.h>

#include "audio.h"
#include "clip.h"
#include "fs.h"
#include "input.h"
#include "pages.h"
#include "save.h"
#include "text.h"

void js_runtime_init(void);
void globals_init(void);
void bitmap_init(void);
void input_init(void);
extern float player_clock;
extern int cursor_hidden;
uint32_t athena_system_get_free_memory_native(void);

static const char *BASE = "assets/";
#define RATE 38
#define STEP (1000.0f / RATE)
#define MIN_FRAME_MS 66
#define GAME_FRAME 903

uint32_t cf2_now_ms(void) { return (uint32_t)(clock() / (CLOCKS_PER_SEC / 1000)); }

/* ---------- tour (tests/tour_plan.js + tests/flow_plan.js) ---------- */
enum { P_MOVE, P_CLICK, P_VIEW, P_PAD, P_PROFRESET, P_DONE, P_KEYDOWN, P_KEYUP, P_DBG, P_ARM };
typedef struct { int t, op, a, b; char name[32]; } Step;
static Step plan[256];
static int n_plan, plan_idx, hold;
static uint32_t hold_until;
/* "blurviews" line: views blur0..5 on the first frames drawn with a capture blur (stomp tour only: they hold ticks) */
static int tour_blurviews;
/* "realtime" line in the tour: no fast-forward (12 ticks a frame while the next step is far) and views do not hold
   the game, so intro/menus are measured as the player sees them */
static int tour_realtime, tour_videotest;
extern int fs_dbg;
#define fs_dbg_cur fs_dbg
/* Tour log on the console's media (USB): a file only gets its size at fclose there, so every line closes it and
   opens it again for append (a hang must not leave a 0-byte log). */
static const char *tour_log_path;
static int tour_log;

/* The log file is written on the game thread, one open/write/close per line, so it survives a freeze. A writer job
   (r14-r16) did the I/O alongside the other readers of the drive, and both console freezes came with it (suspected,
   not proven). A line costs ~40 ms on a USB drive: the 2 s window writes only one. */
#define LOG_Q 32768
static char log_q[LOG_Q];
static size_t log_len;
/* set while the intro video plays: nothing is written then, the lines wait in log_q */
static int log_hold;

static void log_pump(void) {
    if (log_hold || !log_len) return;
    for (const char *text = log_q; *text;) {
        const char *nl = strchr(text, '\n');
        size_t n = nl ? (size_t)(nl - text + 1) : strlen(text);
        int fd = open(tour_log_path, O_WRONLY | O_APPEND | O_CREAT, 0644);
        if (fd < 0) break;
        write(fd, text, n);
        close(fd);
        text += n;
    }
    log_len = 0;
}

void cf2_tour_log(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    if (tour_log && tour_log_path) {
        va_start(args, format);
        int n = vsnprintf(log_q + log_len, LOG_Q - log_len, format, args);
        va_end(args);
        if (n < 0) log_q[log_len] = 0;
        else log_len = log_len + (size_t)n < LOG_Q ? log_len + (size_t)n : LOG_Q - 1;
        log_pump();
    }
}
static int have_tour;
extern uint32_t fs_blur_captures, fs_blur_captures_alpha;
extern uint32_t rs_quads, rs_batches, rs_render_cyc, rs_submit_cyc, rs_frames, rs_brk_page, rs_brk_add, rs_brk_full;
unsigned cf2_warm_flags;
int cf2_diag;   /* periodic CF2_PERF/AUDIO/PAGES and CF2_SLOWSND lines: test runs (cf2_tour.txt) only */
static struct { int pads[CF2_LOCAL_PLAYERS]; float mx, my; int click, release; } inj;

static void plan_add(int t, int op, int a, int b, const char *name) {
    if (n_plan == 256) return;
    Step *s = &plan[n_plan++];
    s->t = t; s->op = op; s->a = a; s->b = b;
    snprintf(s->name, sizeof s->name, "%s", name ? name : "");
}

static int load_tour(void) {
    char path[128];
    snprintf(path, sizeof path, "%scf2_tour.txt", BASE);
    size_t len;
    char *txt = (char *)cf2_read_file(path, &len);
    if (!txt) return 0;
    plan_add(478, P_MOVE, 565, 215, NULL);
    plan_add(480, P_CLICK, 0, 0, NULL);
    int t = 1345;
    plan_add(t, P_VIEW, 0, 0, "menu-main");
    for (char *line = strtok(txt, "\n"); line; line = strtok(NULL, "\n")) {
        int dt, a = 0, b = 0;
        char op[16] = "", arg[32] = "";
        if (!strncmp(line, "realtime", 8)) { tour_realtime = 1; continue; }
        if (!strncmp(line, "blurviews", 9)) { tour_blurviews = 1; continue; }
        if (!strncmp(line, "videotest", 9)) { tour_videotest = 1; continue; }
        if (line[0] == '#' || sscanf(line, "%d %15s %31s %d", &dt, op, arg, &b) < 2) continue;
        t += dt;
        if (!strcmp(op, "click")) {
            a = atoi(arg);
            plan_add(t, P_MOVE, a, b, NULL);
            plan_add(t + 5, P_CLICK, 0, 0, NULL);
            t += 5;
        } else if (!strcmp(op, "view")) plan_add(t, P_VIEW, 0, 0, arg);
        else if (!strcmp(op, "pad")) plan_add(t, P_PAD, (int)strtol(arg, NULL, 0), b > 0 ? b - 1 : 0, NULL);
        else if (!strcmp(op, "key")) { plan_add(t, P_KEYDOWN, atoi(arg), 0, NULL); plan_add(t + 4, P_KEYUP, atoi(arg), 0, NULL); }
        else if (!strcmp(op, "dbg")) plan_add(t, P_DBG, atoi(arg), 0, NULL);
        else if (!strcmp(op, "arm")) plan_add(t, P_ARM, atoi(arg), 0, NULL);
        else if (!strcmp(op, "profreset")) plan_add(t, P_PROFRESET, 0, 0, NULL);
    }
    plan_add(t + 2, P_DONE, 0, 0, NULL);
    free(txt);
    /* stable sort by tick */
    for (int i = 1; i < n_plan; i++)
        for (int j = i; j > 0 && plan[j - 1].t > plan[j].t; j--) { Step s = plan[j]; plan[j] = plan[j - 1]; plan[j - 1] = s; }
    inj.mx = 400;
    inj.my = 300;
    return 1;
}

/* profile of the match ticks (CF2_SUMMARY) */
static struct { double ms; int n; double max; int on; } cum;
static int done_flag;
#define TOUR_TICK_BUCKETS 256
static unsigned tick_ms_histogram[TOUR_TICK_BUCKETS];

/* returns the max ticks for this frame (12 to fast-forward), or -1 for no change */
static int tour_frame(void) {
    /* a view holds the ticks ~100 TV frames of wall time (the PCSX2 harness's screenshot lands in it): the loop spins
       at ~1 ms an iteration when it has nothing to draw, so a count of iterations was ~0.1 s */
    if (hold > 0) {
        if ((int32_t)(cf2_now_ms() - hold_until) < 0) return 0;
        hold = 0;
    }
    int t = player.frame_count;
    while (plan_idx < n_plan && plan[plan_idx].t <= t) {
        Step *p = &plan[plan_idx++];
        switch (p->op) {
        case P_VIEW:
            cf2_tour_log("CF2_VIEW %s\n", p->name);
            printf("CF2_TOUR_STAT {\"view\":\"%s\",\"tick\":%d,\"frame\":%d,\"free\":%u,\"pages\":%u}\n", p->name, t,
                   CL(player.root)->fr, (unsigned)athena_system_get_free_memory_native(), (unsigned)pages_resident());
            hold = tour_realtime ? 0 : 100;
            hold_until = cf2_now_ms() + 1700;
            break;
        case P_MOVE: inj.mx = (float)p->a; inj.my = (float)p->b; break;
        case P_CLICK: inj.click = 1; inj.release = t + 3; break;
        case P_KEYDOWN: key_down(p->a, p->a); break;
        case P_KEYUP: key_up(p->a); break;
        case P_PAD: {
            static const int map[][2] = {{1, PAD_LEFT}, {2, PAD_RIGHT}, {4, PAD_UP}, {8, PAD_DOWN}, {0x10, PAD_CROSS},
                                         {0x20, PAD_SQUARE}, {0x40, PAD_CIRCLE}};
            int m = 0;
            for (int k = 0; k < 7; k++) if (p->a & map[k][0]) m |= map[k][1];
            if ((unsigned)p->b < CF2_LOCAL_PLAYERS) inj.pads[p->b] = m;
            break;
        }
        case P_DBG: {
            extern int fs_dbg;
            fs_dbg = p->a;
            cf2_tour_log("CF2_DBG %d tick=%d\n", p->a, t);
            break;
        }
        case P_ARM: {   /* every player holds weapon p->a (the game's ids; 9 = RPG, wType as timeline 779) */
            V all = rt_get(vobj(player.root), rt_atomz("all"));
            for (int k = 1; k <= 4; k++) {
                char name[4];
                snprintf(name, sizeof name, "p%d", k);
                V pl = rt_get(all, rt_atomz(name));
                if (pl.tag != V_OBJ) continue;
                rt_set(pl, rt_atomz("weapon"), vint(p->a));
                rt_set(pl, rt_atomz("ammo"), vint(99));
                rt_set(pl, rt_atomz("wType"), vstr(rt_atomz("project")));
            }
            cf2_tour_log("CF2_ARM %d tick=%d\n", p->a, t);
            break;
        }
        case P_PROFRESET:
            cum.on = 1;
            cum.ms = cum.max = 0;
            cum.n = 0;
            memset(tick_ms_histogram, 0, sizeof tick_ms_histogram);
            break;
        case P_DONE:
            rt_gc();
            if (cum.n) cf2_tour_log("CF2_SUMMARY {\"ticks\":%d,\"avgTickMs\":%.2f,\"maxTickMs\":%.1f}\n", cum.n, cum.ms / cum.n, cum.max);
            if (cum.n) {
                unsigned last = cum.max < TOUR_TICK_BUCKETS ? (unsigned)cum.max : TOUR_TICK_BUCKETS - 1;
                char histogram[3072];
                size_t count = 0;
                for (unsigned bucket = 0; bucket <= last; bucket++)
                    count += snprintf(histogram + count, sizeof histogram - count,
                        "%s%u", bucket ? "," : "", tick_ms_histogram[bucket]);
                cf2_tour_log("CF2_TICK_HIST [%s]\n", histogram);
            }
            cf2_tour_log("CF2_DONE\n");
            done_flag = 1;
            break;
        }
        if (hold) return 0;
    }
    if (inj.release && t >= inj.release) { inj.click = 0; inj.release = 0; }
    int next = plan_idx < n_plan ? plan[plan_idx].t : 1000000000;
    if (tour_realtime) return -1;
    return next - t > 40 && t < 1800 ? 12 : -1;
}

/* ---------- game/input.js ---------- */
static const int PLAY_MAP[][2] = {{PAD_LEFT, 1}, {PAD_RIGHT, 2}, {PAD_UP, 3}, {PAD_CROSS, 3}, {PAD_DOWN, 4}, {PAD_SQUARE, 5},
                                  {PAD_CIRCLE, 6}, {PAD_START, 7}, {PAD_TRIANGLE, 8}, {PAD_R1, 9}, {PAD_L1, 10}};
#define CURSOR_SPEED 9
static int cursor_on = 1, moved;
static float cur_x = 400, cur_y = 300;
static uint8_t held[CF2_INPUT_KEYS];

static int pad_btn(int i, int b) { return have_tour ? (inj.pads[i] & b) != 0 : athena_gamepad_core_pressed(i, (uint16_t)b); }

static int playing(void) {
    Obj *r = player.root;
    V rv = vobj(r);
    if (CL(r)->fr != GAME_FRAME || rt_truthy(rt_get(rv, rt_atomz("paused")))) return 0;
    V w = rt_get(rv, rt_atomz("w"));
    if (is_clip(w) && !CL(w.o)->removed) {
        V vis = rt_get(w, rt_atomz("_visible"));
        if (!(vis.tag == V_BOOL && !vis.i)) return 0;
    }
    return 1;
}

/* Console menus (PS2 adaptation of the mouse UI): D-pad / left stick move a focus between the buttons on screen
   (input.c focus_update), the virtual mouse sits on the focused one so the game's rollovers and clicks run as
   they are; X clicks (held: drags, for the sliders), O clicks the screen's back / close button, the right stick
   still moves a free cursor for anything the focus cannot reach. */
static AthenaVideo *intro_video;
static int intro_lo = -2, intro_hi, intro_missing;
static int nav_dir, nav_wait, nav_click, nav_free, nav_refresh, focus_ok, start_edge;
static float focus_box[4];

static void snap_to(const float b[4]) {
    cur_x = (b[0] + b[2]) * 0.5f;
    cur_y = (b[1] + b[3]) * 0.5f;
}

static void menu_nav(void) {
    AthenaGamepadStick st = athena_gamepad_core_stick(0, false), rs = athena_gamepad_core_stick(0, true);
    int dx = (pad_btn(0, PAD_RIGHT) || st.x > 0.5f) - (pad_btn(0, PAD_LEFT) || st.x < -0.5f);
    int dy = (pad_btn(0, PAD_DOWN) || st.y > 0.5f) - (pad_btn(0, PAD_UP) || st.y < -0.5f);
    if (dx && dy) dy = 0;
    if (fabsf(rs.x) > 0.25f || fabsf(rs.y) > 0.25f) {   /* free cursor */
        cur_x = fmaxf(0, fminf(800, cur_x + rs.x * CURSOR_SPEED * 1.5f));
        cur_y = fmaxf(0, fminf(600, cur_y + rs.y * CURSOR_SPEED * 1.5f));
        nav_free = 90;
        focus_ok = 0;
        focus_set_at(cur_x, cur_y);
        return;
    }
    if (nav_free > 0) { nav_free--; if (!dx && !dy) return; nav_free = 0; }
    if (pad_btn(0, PAD_CROSS) && player.mouse_down) {   /* dragging (sliders): the pad moves the mouse */
        cur_x = fmaxf(0, fminf(800, cur_x + (float)dx * 4));
        cur_y = fmaxf(0, fminf(600, cur_y + (float)dy * 4));
        focus_ok = 0;
        nav_refresh = 1;
        return;
    }
    if (player.mouse_down) return;
    int dir = dx ? 2 + dx : dy ? 5 + dy : 0, step = 0;
    if (dir && dir != nav_dir) { step = 1; nav_wait = 12; }
    else if (dir && --nav_wait <= 0) { step = 1; nav_wait = 4; }
    nav_dir = dir;
    /* START on the pause screen: RESUME (the game only pauses with its key; it resumes from the button) */
    if (start_edge && !nav_click && rt_truthy(rt_get(vobj(player.root), rt_atomz("paused")))) {
        float b[4];
        if (focus_cid(1402, b)) {
            snap_to(b);
            nav_click = 3;
        }
    }
    /* the intro skips on a click anywhere (full-stage button 3801: gotoAndPlay("root2")); START or X does it here */
    if ((start_edge || pad_btn(0, PAD_CROSS)) && !nav_click && intro_lo > 0) {
        int fr = CL(player.root)->fr;
        if (fr >= intro_lo && fr <= intro_hi) {
            cur_x = 400;
            cur_y = 300;
            nav_click = 3;
            return;
        }
    }
    if (pad_btn(0, PAD_CIRCLE) && !nav_click) {
        float b[4];
        if (focus_back(b)) {
            snap_to(b);
            nav_click = 3;
        }
        return;
    }
    if (!step && --nav_refresh > 0) {
        /* the focused button can slide (menu transitions): follow it every few ticks */
        return;
    }
    nav_refresh = 6;
    focus_ok = focus_update(step ? dx : 0, step ? dy : 0, focus_box);
    if (focus_ok) snap_to(focus_box);
}

static void input_poll(void) {
    athena_gamepad_core_update();
    unsigned connected = 0;
    if (athena_gamepad_core_multitap(0) || athena_gamepad_core_multitap(1)) {
        for (int i = 0; i < CF2_LOCAL_PLAYERS; i++)
            if (athena_gamepad_core_connected(i)) connected |= 1u << i;
    }
    if (cf2_diag && multitap_players != connected) printf("CF2_MULTITAP mask=%u\n", connected);
    multitap_players = connected;
    Obj *r = player.root;
    {
        static int start_was;   /* START's press edge, tracked in play too (the press that pauses must not resume) */
        int start = pad_btn(0, PAD_START);
        start_edge = start && !start_was;
        start_was = start;
    }
    uint8_t want[CF2_INPUT_KEYS] = {0};
    cursor_on = !playing();
    if (!cursor_on) {
        unsigned joined = (unsigned)rt_toint32(rt_get(vobj(r), rt_atomz("multitapPlayers")));
        joined &= multitap_players;
        for (int i = 0; i < CF2_LOCAL_PLAYERS; i++) {
            if (i == 1 && rt_truthy(rt_get(vobj(r), rt_atomz("single")))) continue;
            if (i >= 2 && !(joined & (1u << i))) continue;
            AthenaGamepadStick st = {0, 0};
            if (!have_tour) st = athena_gamepad_core_stick(i, false);
            for (unsigned k = 0; k < sizeof PLAY_MAP / sizeof PLAY_MAP[0]; k++) {
                int slot = PLAY_MAP[k][1], on = pad_btn(i, PLAY_MAP[k][0]);
                if (!on && slot == 1) on = st.x < -0.5f;
                if (!on && slot == 2) on = st.x > 0.5f;
                if (!on && slot == 3) on = st.y < -0.6f;
                if (!on && slot == 4) on = st.y > 0.6f;
                if (on) {
                    int code = player_key_code(i + 1, slot);
                    if (code) want[code] = 1;
                }
            }
        }
    } else {
        if (have_tour) {
            cur_x = inj.mx;
            cur_y = inj.my;
        } else menu_nav();
        if (pad_btn(0, PAD_START)) want[13] = 1;
    }
    /* releases in press order is what the JS Map gives; held codes are few, ascending order is close enough */
    for (int c = 0; c < CF2_INPUT_KEYS; c++) if (held[c] && !want[c]) { held[c] = 0; key_up(c); }
    for (int c = 0; c < CF2_INPUT_KEYS; c++) if (want[c] && !held[c]) {
        held[c] = 1;
        key_down(c, c < CF2_KEYBOARD_KEYS ? c : 0);
    }
    float nx = roundf(cur_x), ny = roundf(cur_y);
    moved = nx != player.mouse_x || ny != player.mouse_y;
    mouse_move(nx, ny);
    int click = (cursor_on && (pad_btn(0, PAD_CROSS) || nav_click > 0)) || (have_tour && inj.click);
    if (nav_click > 0) nav_click--;
    if (click && !player.mouse_down) mouse_down();
    else if (!click && player.mouse_down) mouse_up();
}

static void draw_cursor(void) {
    if (!cursor_on) return;
    if (!have_tour && !nav_free && focus_ok) {
        /* focus frame: corner brackets round the focused button */
        float x0 = focus_box[0] * 0.8f - 3, y0 = focus_box[1] * 448.0f / 600.0f - 3;
        float x1 = focus_box[2] * 0.8f + 3, y1 = focus_box[3] * 448.0f / 600.0f + 3;
        float L = fminf(10, fminf((x1 - x0) * 0.3f, (y1 - y0) * 0.4f));
        int pulse = 160 + (int)(95 * fabsf(sinf((float)player.frame_count * 0.12f)));
        Color c = GS_SETREG_RGBAQ(pulse, pulse, 64, 0x80, 0), k = GS_SETREG_RGBAQ(0, 0, 0, 0x80, 0);
        for (int pass = 0; pass < 2; pass++) {
            float o = pass ? 0 : 1, w = 2;
            Color col = pass ? c : k;
            for (int i = 0; i < 4; i++) {
                float X = (i & 1) ? x1 - L : x0, Y = (i & 2) ? y1 - w : y0;           /* horizontal arm */
                draw_rect_f(X - o, Y - o, L + 2 * o, w + 2 * o, col);
                X = (i & 1) ? x1 - w : x0; Y = (i & 2) ? y1 - L : y0;                 /* vertical arm */
                draw_rect_f(X - o, Y - o, w + 2 * o, L + 2 * o, col);
            }
        }
        return;
    }
    if (cursor_hidden || (!have_tour && !nav_free)) return;
    float x = cur_x * 0.8f, y = cur_y * 448.0f / 600.0f;
    draw_triangle(x - 1, y - 2, x - 1, y + 19, x + 14, y + 14, GS_SETREG_RGBAQ(0, 0, 0, 0x80, 0));
    draw_triangle(x + 1, y + 1, x + 1, y + 15, x + 11, y + 12, GS_SETREG_RGBAQ(255, 255, 255, 0x80, 0));
}

static void clear_bg(void) { clearScreen(GS_SETREG_RGBAQ(0, 0, 0, 0x80, 0)); }

/* Boot progress, before the SWF's own preloader can run (the console loads the library, fonts and pages first): its
   grey box and yellow bar, at the preloader bar's place on the black stage. Twice: both framebuffers. */
static void boot_progress(float f) {
    for (int i = 0; i < 2; i++) {
        clear_bg();
        draw_rect_f(190, 337, 260, 22, GS_SETREG_RGBAQ(0x55, 0x55, 0x55, 0x80, 0));
        draw_rect_f(194, 341, 252, 14, GS_SETREG_RGBAQ(0x22, 0x22, 0x22, 0x80, 0));
        draw_rect_f(194, 341, 252 * f, 14, GS_SETREG_RGBAQ(0xF0, 0xE0, 0x10, 0x80, 0));
        flipScreen();
    }
}

/* The loading bar before a match (pages.c warm_block), in the boot bar's style. */
void cf2_loading_progress(float f) { boot_progress(f); }

/* the boot bar's two long steps: the page pack (0.2-0.75) and the boot sounds (0.75-1) */
static void boot_pak_progress(float f) { boot_progress(0.2f + 0.55f * f); }
static void boot_sound_progress(float f) { boot_progress(0.75f + 0.25f * f); }

/* Intro as a video (assets/intro.m2v, tools/build_intro_video.py), when that file ships: root frames 4..803 (after
   the PLAY! click, up to label root2). The timeline still runs (its sounds, the music stream, the full-stage click that
   skips to root2); only the picture is the video's, picked from the root frame. Opened on the PLAY! screen (frame 3)
   so its first decode is not a hitch. */

/* The main thread outranks the engine's video decoder thread (priority ATHENA_THREAD_DEFAULT_PRIORITY + 1), which
   then only decodes while the main loop waits. On the console the intro got only to the "Ragin Brain" logo (half
   way) with the game drawing 15-18 frames/s: probably the decoder starved (CF2_INTRO_POS logs picture vs due to
   confirm). While the intro video plays the main thread runs one step below the decoder; its normal priority comes
   back when the video is closed. */
static int intro_prio = -1;

static void intro_close(void) {
    if (intro_video) { athena_video_destroy(intro_video); intro_video = NULL; }
    log_hold = 0;
    log_pump();
    if (intro_prio >= 0) { ChangeThreadPriority(GetThreadId(), intro_prio); intro_prio = -1; }
}

static int intro_draw(void) {
    if (intro_lo == -2) {
        V f = rt_get(vobj(sprite_labels(CL(player.root)->sp)), rt_atomz("root2"));
        intro_lo = f.tag == V_INT && f.i > 800 ? f.i - 800 : -1;
        intro_hi = intro_lo + 799;
    }
    if (intro_lo < 0 || intro_missing) return 0;
    int fr = CL(player.root)->fr;
    if (fr < intro_lo - 1 || fr > intro_hi) {
        if (intro_video) {
            cf2_tour_log("CF2_INTRO_CLOSE fr=%d picture=%d ended=%d\n", fr, athena_video_get_current_frame(intro_video),
                         (int)athena_video_is_ended(intro_video));
            intro_close();
        }
        return 0;
    }
    if (!intro_video) {
        char path[160];
        AthenaVideoError err;
        ee_thread_status_t st;
        snprintf(path, sizeof path, "%sintro.m2v", BASE);
        cf2_tour_log("CF2_INTRO_BEGIN\n");
        log_hold = 1;
        intro_video = athena_video_create(path, &err);
        if (!intro_video) {
            log_hold = 0;
            intro_missing = 1;
            cf2_tour_log("CF2_INTRO_VIDEO off (%s)\n", athena_video_error_name(err));
            return 0;
        }
        athena_video_set_synced(intro_video, true);
        if (ReferThreadStatus(GetThreadId(), &st) >= 0 && st.current_priority <= ATHENA_THREAD_DEFAULT_PRIORITY + 1) {
            intro_prio = st.current_priority;
            ChangeThreadPriority(GetThreadId(), ATHENA_THREAD_DEFAULT_PRIORITY + 2);
        }
        cf2_tour_log("CF2_INTRO_VIDEO %dx%d %.1f fps main_prio=%d\n", athena_video_get_width(intro_video),
                     athena_video_get_height(intro_video), athena_video_get_fps(intro_video), intro_prio);
    }
    if (fr < intro_lo) return 0;   /* the PLAY! screen: drawn by the stage */
    if (!athena_video_is_playing(intro_video) && !athena_video_is_ended(intro_video)) athena_video_play(intro_video);
    uint32_t clock = (uint32_t)((fr - intro_lo) * 1000 / 38);
    athena_video_update_synced(intro_video, clock, false);
    {
        static uint32_t last_pos;
        uint32_t now = cf2_now_ms();
        if (now - last_pos >= 2000) {   /* how far the decoder is behind the game's clock */
            last_pos = now;
            cf2_tour_log("CF2_INTRO_POS picture=%d due=%d ended=%d\n", athena_video_get_current_frame(intro_video),
                         (int)(clock * athena_video_get_fps(intro_video) / 1000.0f), (int)athena_video_is_ended(intro_video));
        }
    }
    athena_video_draw(intro_video, 0, 0, 640, 448);
    return 1;
}


/* Video decoder bench (tour line "videotest"): assets/vt1.m2v .. vt6.m2v each play free-running for 8 s alone on the
   screen (no game ticks); CF2_VT lines give how far the decoder is behind the clock (picture vs due) every second. */
static void video_bench(void) {
    for (int i = 1; i <= 6; i++) {
        char path[160];
        AthenaVideoError err;
        snprintf(path, sizeof path, "%svt%d.m2v", BASE, i);
        AthenaVideo *v = athena_video_create(path, &err);
        if (!v) { cf2_tour_log("CF2_VT %d off (%s)\n", i, athena_video_error_name(err)); continue; }
        cf2_tour_log("CF2_VT %d open %dx%d %.1f fps\n", i, athena_video_get_width(v), athena_video_get_height(v), athena_video_get_fps(v));
        athena_video_play(v);
        uint32_t t0 = cf2_now_ms(), last_log = t0;
        int frames = 0;
        while (cf2_now_ms() - t0 < 8000 && !athena_video_is_ended(v)) {
            athena_screen_wait_present();
            clear_bg();
            athena_video_update(v);
            athena_video_draw(v, 0, 0, 640, 448);
            flipScreen();
            frames++;
            uint32_t now = cf2_now_ms();
            if (now - last_log >= 1000) {
                last_log = now;
                cf2_tour_log("CF2_VT %d t=%u picture=%d due=%u drawn=%d\n", i, (unsigned)(now - t0), athena_video_get_current_frame(v),
                             (unsigned)((now - t0) * 30 / 1000), frames);
            }
        }
        cf2_tour_log("CF2_VT %d end t=%u picture=%d ended=%d\n", i, (unsigned)(cf2_now_ms() - t0), athena_video_get_current_frame(v),
                     (int)athena_video_is_ended(v));
        athena_video_destroy(v);
    }
}

int athena_main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    uint32_t t0 = cf2_now_ms();
    graphics_service_init();
    athena_disc_io_set_enabled(true);
    AthenaScreenMode mode;
    /* 16-bit framebuffers (dithered): two CT32 buffers took 2.24 MB of the 4 MB of VRAM, leaving ~29 atlas pages
       for a match that draws from ~52, re-sent to the GS every frame; CT16S frees 1.12 MB more for textures. Masks
       keep working: they only use the 1-bit destination alpha (mask_begin). */
    if (athena_screen_get_mode(&mode) == ATHENA_SCREEN_OK && mode.psm != GS_PSM_CT16S) {
        mode.psm = GS_PSM_CT16S;
        athena_screen_set_mode(&mode, NULL);
    }
    set_register(GS_CACHE_DTHE, 1);
    /* Black screen at once: until the first frame the TV showed whatever the VRAM held (blue streaks on the console,
       several seconds while the boot loads from the disc/HDD). */
    extern void fs_dirty_vram(int lo, int hi, int black);
    /* All 4 MB of VRAM black: on the console the screen before the intro showed garbage tiles and uLaunchELF's
       footer (its old pictures, still in VRAM) */
    fs_dirty_vram(0, 512, 1);
    {   /* test aid (tools: assets/dirtyvram present): console-like dirty VRAM in PCSX2 (fs_core.c fs_dirty_vram) */
        char dvp[64];
        snprintf(dvp, sizeof dvp, "%sdirtyvram", BASE);
        FILE *dv = fopen(dvp, "rb");
        if (dv) {   /* optional "lo hi": only GS pages [lo, hi) (8 KB each) */
            int lo = 0, hi = 512;
            if (fscanf(dv, "%d %d", &lo, &hi) != 2) { lo = 0; hi = 512; }
            fclose(dv);
            fs_dirty_vram(lo, hi, 0);
            printf("CF2_DIRTYVRAM on %d-%d\n", lo, hi);
        }
    }
    boot_progress(0.05f);
    athena_gamepad_core_init();
    athena_gamepad_core_set_drivers((AthenaGamepadDrivers){ .multitap = true });
    js_runtime_init();
    clip_runtime_init();
    uint32_t tb = cf2_now_ms();
    if (!lib_init(BASE)) { printf("CF2_FATAL library\n"); SleepThread(); }
    boot_progress(0.15f);
    uint32_t tl = cf2_now_ms();
    if (!fonts_init(BASE)) { printf("CF2_FATAL fonts\n"); SleepThread(); }
    boot_progress(0.2f);
    uint32_t tf = cf2_now_ms();
    if (!pages_init(BASE, boot_pak_progress)) { printf("CF2_FATAL pages\n"); SleepThread(); }
    boot_progress(0.75f);
    uint32_t tp = cf2_now_ms();
    bitmap_init();
    input_init();
    globals_init();
    audio_init(BASE);
    printf("CF2_BOOTMS init=%u lib=%u fonts=%u pages=%u rest=%u\n", (unsigned)(tb - t0), (unsigned)(tl - tb), (unsigned)(tf - tl),
           (unsigned)(tp - tf), (unsigned)(cf2_now_ms() - tp));
    Obj *root = create_root();
    js_R = vobj(root);
    V settings_frame = rt_get(vobj(sprite_labels(CL(root)->sp)), rt_atomz("settings"));
    have_tour = load_tour();
    cf2_diag = have_tour;
    /* assets/cf2_flags.txt (diagnosis, never shipped): a number, bit 1 = no background music read, 2 = no loading bar,
       4 = no early SFX upload. Its presence also turns on zone3.log (the loading stage is logged there). */
    int have_flags = 0;
    {
        char fpath[128];
        size_t flen;
        snprintf(fpath, sizeof fpath, "%scf2_flags.txt", BASE);
        char *ftxt = (char *)cf2_read_file(fpath, &flen);
        if (ftxt) { cf2_warm_flags = (unsigned)strtoul(ftxt, NULL, 10); have_flags = 1; free(ftxt); }
    }
    if ((have_tour || have_flags) && !athena_disc_io_path(BASE)) {
        FILE *f = fopen("zone3.log", "w");   /* truncate; cf2_tour_log appends line by line */
        if (f) {
            fclose(f);
            tour_log_path = "zone3.log";
            tour_log = 1;
        }
    }
    printf("CF2_BOOT ready %ums native tour=%d\n", (unsigned)(cf2_now_ms() - t0), have_tour);
    if (tour_videotest) {
        graphicWaitVblankStart();
        athena_screen_set_flip_mode(ATHENA_SCREEN_FLIP_VBLANK_ASYNC);
        video_bench();
        cf2_tour_log("CF2_DONE\n");
        return 0;
    }
    /* Boot sounds, all behind the bar, once pad 1 negotiated (loads during padman's negotiation crashed the ISO in
       SIF RPC) or after 4 s without one. */
    {
        uint32_t w0 = cf2_now_ms();
        while (!athena_gamepad_core_port_ready(0) && cf2_now_ms() - w0 < 4000) {
            athena_gamepad_core_update();
            DelayThread(16000);
        }
        audio_preload_boot();
        audio_preload_flush(boot_sound_progress);
        cf2_tour_log("CF2_BOOTSND ms=%u\n", (unsigned)(cf2_now_ms() - w0));
    }
    player_clock = 0;
    start_root();
    init_buttons();

    graphicWaitVblankStart();
    athena_screen_set_flip_mode(ATHENA_SCREEN_FLIP_VBLANK_ASYNC);
    float acc = 0;
    size_t gc_next = rt_heap_bytes() + (2u << 20);
    uint32_t last = cf2_now_ms(), last_draw = 0;
    int undrawn = 0;
    unsigned spikes = 0, rspikes = 0;
    uint32_t spike_max = 0, rspike_max = 0;
    struct { uint32_t t0; int ticks, frames; double tick_ms, render_ms, flip_ms; uint32_t up_kb, up_max, evict, pg_sum, pg_max; } perf = {last, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    for (;;) {
        if (athena_modules_stop_requested()) break;
        uint32_t now = cf2_now_ms();
        float dtl = (float)(now - last);
        acc += dtl < 100 ? dtl : 100;
        last = now;
        int steps = 0, max_steps = 3;
        if (have_tour) {
            int m = tour_frame();
            if (m >= 0) { max_steps = m; acc = m * STEP; }
        }
        while (acc >= STEP && steps < max_steps) {
            uint32_t ts = cf2_now_ms();
            input_poll();
            player_clock += STEP;
            tick();
            audio_update();
            save_update();
            init_buttons();
            if (cursor_on && (moved || player.frame_count % 6 == 0)) update_hover();
            if (rt_heap_bytes() > gc_next || rt_gc_requested) {
                rt_gc();
                rt_gc_requested = 0;
                rt_reserve_refill();
                /* growth allowance: half the heap + 512 KB, but never more than half the free EE memory */
                uint32_t room = athena_system_get_free_memory_native() / 2, grow = (rt_heap_bytes() >> 1) + (512u << 10);
                gc_next = rt_heap_bytes() + (grow < room ? grow : (room > (256u << 10) ? room : (256u << 10)));
            }
            acc -= STEP;
            steps++;
            perf.ticks++;
            double dt = cf2_now_ms() - ts;
            perf.tick_ms += dt;
            if (cum.on) {
                cum.ms += dt;
                cum.n++;
                if (dt > cum.max) cum.max = dt;
                tick_ms_histogram[dt < TOUR_TICK_BUCKETS ? (unsigned)dt : TOUR_TICK_BUCKETS - 1]++;
            }
            if ((cum.on || cf2_diag) && dt > 40) { spikes++; if (dt > spike_max) spike_max = (uint32_t)dt; }
            if (cf2_diag && dt > 30) printf("CF2_SPIKE tick=%d ms=%.0f disc=%u\n", player.frame_count, dt, (unsigned)pio.disc);
        }
        if (done_flag) break;
        if (acc > 2 * STEP) acc = 2 * STEP;
        uint32_t t1 = cf2_now_ms();
        if (steps > 0 && acc + (float)(t1 - last) >= STEP && t1 - last_draw < MIN_FRAME_MS) { undrawn = 1; continue; }
        /* No tick since the last drawn frame: the picture would be the same (the game runs at 38 ticks/s, the TV at
           60 Hz), so keep showing it instead of drawing and uploading it again; on the console that GS/GIF time is
           what the frame rate is short of. */
        /* ...unless the last ticks were never drawn (skipped above while behind): a tour view holding the ticks then
           showed a picture some ticks old */
        if (steps == 0 && last_draw != 0 && !undrawn) {
            audio_process();
            usleep(1000);
            continue;
        }
        uint32_t rs = cf2_now_ms();
        last_draw = rs;
        undrawn = 0;
        athena_screen_wait_present();
        clear_bg();
        if (!intro_draw()) {
            fs_reduce_glow = settings_frame.tag == V_INT && CL(root)->fr == settings_frame.i;
            render_stage(clear_bg);
        }
        draw_cursor();
        uint32_t fs = cf2_now_ms();
        perf.render_ms += fs - rs;
        if (have_tour && tour_blurviews) {
            /* tours: the first frames drawn with a capture blur (stomp, punch4, chain) are views of their own */
            extern uint32_t fs_blur_captures_alpha;
            static uint32_t seen_caps;
            static int blur_views;
            if (fs_blur_captures_alpha != seen_caps && blur_views < 6 && CL(player.root)->fr > 860) {
                char name[16];
                snprintf(name, sizeof name, "blur%d", blur_views++);
                cf2_tour_log("CF2_VIEW %s\n", name);
                hold = tour_realtime ? 0 : 100;
            hold_until = cf2_now_ms() + 1700;
            }
            seen_caps = fs_blur_captures_alpha;
        }
        if (cf2_diag && fs - rs > 30) printf("CF2_RSPIKE tick=%d ms=%u disc=%u\n", player.frame_count, (unsigned)(fs - rs), (unsigned)pio.disc);
        if (cf2_diag && fs - rs > 40) {   /* summed up in the 2 s window: a line per slow frame was disc traffic */
            rspikes++;
            if (fs - rs > rspike_max) rspike_max = fs - rs;
        }
        flipScreen();
        perf.flip_ms += cf2_now_ms() - fs;
        audio_process();
        perf.frames++;
        if (cf2_diag) {
            /* VRAM uploads (free in PCSX2, ~150 MB/s of GIF time on the console) */
            /* VRAM uploads of the last frame (free in PCSX2; real GIF time on the console) */
            uint32_t ev = texture_manager_uploaded_memory() >> 10;
            {
                static int shown;
                if (!shown) {
                    static AthenaVramStats vs;
                    texture_manager_stats_read(&vs);
                    printf("CF2_VRAM total=%u fb=%u depth=%u tex=%u clut=%u target=%u free=%u largest=%u\n", vs.total, vs.framebuffer,
                           vs.depth, vs.texture, vs.clut, vs.target, vs.free, vs.largest_block);
                    shown = 1;
                }
            }
            perf.up_kb += ev;
            if (ev > perf.up_max) perf.up_max = ev;
            {
                uint32_t pu, pm, ps, pr;
                page_stats(&pu, &pm, &ps, &pr);
                perf.pg_sum += pu;
                if (pu > perf.pg_max) perf.pg_max = pu;
            }
            perf.evict += ev;
        }
        if (now - perf.t0 >= 2000 && cf2_diag) {
            double sec = (now - perf.t0) / 1000.0;
            int n = perf.ticks ? perf.ticks : 1, m = perf.frames ? perf.frames : 1;
            cf2_tour_log("CF2_PERF {\"tps\":%.1f,\"fps\":%.1f,\"tickMs\":%.1f,\"renderMs\":%.1f,\"flipMs\":%.1f,\"frame\":%d,\"heapKB\":%u,"
                   "\"pageLoads\":%u,\"packedKB\":%u,\"freeKB\":%u,\"blurCaps\":%u,\"blurCapsA\":%u,\"upKB\":%u,\"upMaxKB\":%u,\"upTotKB\":%u,\"cpuRenderMs\":%.2f,\"submitMs\":%.2f,\"quads\":%u,\"batches\":%u,\"brk\":[%u,%u,%u],\"pages\":%u,\"pagesMax\":%u,\"discPages\":%u,\"unpackMs\":%u,\"spikes\":%u,\"spikeMax\":%u,\"rspikes\":%u,\"rspikeMax\":%u,\"dbg\":%d}\n",
                   perf.ticks / sec, perf.frames / sec, perf.tick_ms / n, perf.render_ms / m, perf.flip_ms / m, CL(root)->fr,
                   (unsigned)(rt_heap_bytes() >> 10), (unsigned)page_load_count(), (unsigned)packed_kb(),
                   (unsigned)(athena_system_get_free_memory_native() >> 10), (unsigned)fs_blur_captures, (unsigned)fs_blur_captures_alpha,
                   (unsigned)(perf.up_kb / m), (unsigned)perf.up_max, (unsigned)perf.evict,
                   rs_render_cyc / 294912.0 / (rs_frames ? rs_frames : 1), rs_submit_cyc / 294912.0 / (rs_frames ? rs_frames : 1),
                   (unsigned)(rs_quads / (rs_frames ? rs_frames : 1)), (unsigned)(rs_batches / (rs_frames ? rs_frames : 1)), (unsigned)(rs_brk_page / (rs_frames ? rs_frames : 1)),
                   (unsigned)(rs_brk_add / (rs_frames ? rs_frames : 1)), (unsigned)(rs_brk_full / (rs_frames ? rs_frames : 1)), (unsigned)(perf.pg_sum / m), (unsigned)perf.pg_max, (unsigned)pio.disc, (unsigned)pio.unpack_ms, spikes, (unsigned)spike_max, rspikes, (unsigned)rspike_max, fs_dbg_cur);
            spikes = rspikes = 0;
            spike_max = rspike_max = 0;
            {
                extern uint32_t rs_addpair[8][8];
                printf("CF2_ADDP");
                for (int a = 0; a < 8; a++)
                    for (int b = 0; b < 8; b++)
                        if (rs_addpair[a][b]) printf(" %d>%d:%u", a, b, (unsigned)(rs_addpair[a][b] / (rs_frames ? rs_frames : 1)));
                printf("\n");
                memset(rs_addpair, 0, sizeof rs_addpair);
            }
            rs_quads = rs_batches = rs_render_cyc = rs_submit_cyc = rs_frames = rs_brk_page = rs_brk_add = rs_brk_full = 0;
            {
                void page_stats(uint32_t *, uint32_t *, uint32_t *, uint32_t *);
                uint32_t pu, pm, ps, pr;
                page_stats(&pu, &pm, &ps, &pr);
                char ast[320];
                audio_stats(ast, sizeof ast);
                printf("CF2_AUDIO %s\n", ast);
                AthenaVramStats vram;
                AthenaDiscIoStats disc;
                texture_manager_stats_read(&vram);
                athena_disc_io_stats(&disc);
                printf("CF2_RUNTIME {\"allocationFailures\":%u,\"uploadedLastFrame\":%u,\"evictions\":%llu,"
                       "\"residentTextures\":%u,\"discAcquisitions\":%u,\"discWaitTicks\":%llu,\"partialRuns\":%llu,"
                       "\"partialBandsReused\":%llu,\"pageFails\":%u,\"freeKB\":%u}\n",
                       (unsigned)get_allocation_failures(), vram.uploaded_bytes_last_frame, vram.evictions,
                       vram.resident_textures, disc.acquisitions, disc.wait_ticks, (unsigned long long)vram.partial_runs,
                       (unsigned long long)vram.partial_bands_reused, (unsigned)page_fail_count(),
                       (unsigned)(athena_system_get_free_memory_native() >> 10));
                printf("CF2_PAGES used=%u miss=%u slots=%u retry=%u resident=%u\n", (unsigned)pu, (unsigned)pm, (unsigned)ps, (unsigned)pr,
                       (unsigned)pages_resident());
            }
        }
        if (now - perf.t0 >= 2000) {
            perf.t0 = now;
            perf.ticks = perf.frames = 0;
            perf.tick_ms = perf.render_ms = perf.flip_ms = 0;
            perf.up_kb = perf.up_max = perf.evict = perf.pg_sum = perf.pg_max = 0;
        }
    }
    if (done_flag) {
        bool saved = false;
        if (tour_log) {
            log_hold = 0;
            log_pump();
            FILE *f = fopen(tour_log_path, "a");
            saved = f && fclose(f) == 0;
            tour_log = 0;
        }
        unsigned cutoff = (cum.n * 95 + 99) / 100;
        unsigned p95 = 0, accumulated = tick_ms_histogram[0];
        while (accumulated < cutoff && p95 + 1 < TOUR_TICK_BUCKETS)
            accumulated += tick_ms_histogram[++p95];
        athena_screen_wait_present();
        graphics_wait_idle();
        /* the last frame stays up a while: the PCSX2 harness may still be taking the tour's last views */
        for (int i = 0; i < 10; i++) DelayThread(1000000);
        init_scr();
        scr_printf("ATHENAENV / ROTEIRO CONCLUIDO\n\n");
        scr_printf("%d TICKS / MEDIA %.2f MS / P95 %s%u MS / PICO %.1f MS\n",
            cum.n, cum.n ? cum.ms / cum.n : 0, p95 == TOUR_TICK_BUCKETS - 1 ? ">=" : "", p95, cum.max);
        scr_printf("\n%s\n", saved ? "RELATORIO SALVO EM zone3.log" : "RELATORIO EM TELA");
    }
    SleepThread();
    return 0;
}
