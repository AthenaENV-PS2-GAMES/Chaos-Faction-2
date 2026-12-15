/* game/audio.js: Flash sound semantics on the game clock. Instances, loops, onSoundComplete, SyncStop/NoMultiple,
   per-clip {vol, pan} transforms. The hardware side (SPU2 samples, music stream) goes through audio_hw_* below;
   the weak defaults are silent, so the timing behaves the same without audio output. */
extern int cf2_diag;
#include "audio.h"
#include "pages.h"

#include <fcntl.h>
#include <limits.h>
#include <unistd.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int js_json_parse(const char *s, size_t n, V *out);
extern unsigned cf2_warm_flags;   /* cf2_main.c: assets/cf2_flags.txt */

extern float player_clock;

#ifndef CF2_HOST
#include <athena/disc_io.h>
#include <athena/iop_manager.h>
#include <athena/job.h>
#include <athena/sound.h>
#define HAS_AUDIO 1
void cf2_tour_log(const char *format, ...);
#else
#define HAS_AUDIO 0
#endif

typedef struct {
    int ms, music, bytes, voice;   /* voice: a character voice (pinned bank, game/audio.js voiceNames) */
    uint32_t pak_off, pak_size;    /* in audio/sfx.pak (sfx_index.json) */
    char ogg;                      /* the music has an .ogg (music_ogg.json) */
} SoundInfo;

typedef struct {
    V snd, clip;   /* Sound object (or undefined), clip (or undefined) */
    int sid;
    float start, dur;
    int loops, played, channel, done, music;
    int real, ended;   /* music following the real stream (its end and loops come from the stream) */
} Inst;

#define MAX_SID 4096
static SoundInfo info[MAX_SID];
static Inst **active;
static int n_active, cap_active;
static V global_tf;
static Str *k_snd, *k_vol, *k_pan, *k_inst_id, *k_on_complete, *k_target, *k_cid;

/* hardware hooks (audio_hw.c overrides) */
static float now(void) { return player_clock; }

/* ---------- PS2 side (game/audio.js): SPU2 sample cache, music stream, root stream sound ---------- */
#define LATE_MS 250   /* a sample that cannot play within this long is dropped instead of playing late */
#define STALE_MS 5000
static char base_dir[128];
static int has_pak;
typedef struct { int sid; char file[32]; int from, to; } StreamRun;
static StreamRun streams[16];
static int n_streams;
static int root_stream = -1;
static struct { int plays, busy, late, loads, evicted, music, dropped; } count;
static Inst **waiting;
static int n_waiting, cap_waiting;
static int loaded_this_tick;
static int bank_queue[256], n_bank;
/* Map each intro to its companion loop. */
static struct { int sid, intro; char key[16]; } tracks[64];
static int n_tracks;
static int next_track[4096];
#if HAS_AUDIO
/* ee: the engine keeps the sample's data in EE RAM, so it can leave SPU2 memory on its own (the engine drops it from
   the top to make room) and go back at its next play without the disc. wanted: the last match load that listed it. */
typedef struct { AthenaSfx *sfx; float used; int pinned, ee, wanted; } CacheE;
static int warm_gen;
static CacheE *cache[4096];
static int order[512], n_order;   /* load order of the file-backed samples: audsrv reclaims SPU2 memory only from the
                                     top (the EE-backed ones are not listed: the engine manages their SPU2 copy) */
static AthenaSoundStream *stream;
static char stream_key[32];
static int stream_vol = -1;
static uint32_t seen_ends, seen_loops;
static AthenaSoundStream *prepared_tracks[2];
static int prepared_sids[2];
static AthenaSoundPreparation *pending_track;
static int pending_sid;
/* the prepared slot (and sid) the playing stream came from, -1 when it was opened from the disc */
static int stream_slot = -1, stream_sid;

static void clear_prepared_tracks(void) {
    athena_sound_prepare_destroy(pending_track);
    pending_track = NULL;
    pending_sid = 0;
    for (int index = 0; index < 2; index++) {
        athena_sound_stream_destroy(prepared_tracks[index]);
        prepared_tracks[index] = NULL;
        prepared_sids[index] = 0;
    }
}

static void music_path(int sid, const char *file, char *path, size_t capacity) {
    if (sid > 0 && sid < MAX_SID && info[sid].ogg)
        snprintf(path, capacity, "%saudio/m%d.ogg", base_dir, sid);
    else
        snprintf(path, capacity, "%saudio/%s", base_dir, file);
}

static void track_path(int sid, char *path, size_t capacity) {
    char file[32];
    snprintf(file, sizeof file, "m%d.wav", sid);
    music_path(sid, file, path, capacity);
}

static AthenaSoundStream *take_track(int sid) {
    for (int index = 0; index < 2; index++) {
        if (!prepared_tracks[index] || prepared_sids[index] != sid)
            continue;
        AthenaSoundStream *result = prepared_tracks[index];
        prepared_tracks[index] = NULL;
        prepared_sids[index] = 0;
        return result;
    }
    return NULL;
}

static uint32_t spu_free(void) {
    AthenaSoundMemoryStats st;
    athena_sfx_get_memory_stats(&st);
    return st.free;
}
#endif

static void audio_mark(void) {
    for (int i = 0; i < n_active; i++) {
        rt_gc_mark_value(active[i]->snd);
        rt_gc_mark_value(active[i]->clip);
    }
}

void audio_init(const char *base) {
    k_snd = rt_atomz("$snd");
    k_vol = rt_atomz("vol");
    k_pan = rt_atomz("pan");
    k_inst_id = rt_atomz("$inst");
    k_on_complete = rt_atomz("onSoundComplete");
    k_target = rt_atomz("target");
    k_cid = rt_atomz("cid");
    Obj *g = rt_obj_new(rt_object_proto);
    global_tf = vobj(g);
    rt_set(global_tf, k_vol, vint(100));
    rt_set(global_tf, k_pan, vint(0));
    rt_root(&global_tf);
    gc_add_mark(audio_mark);
    char path[256];
    snprintf(path, sizeof path, "%saudio/sounds.json", base);
    size_t len;
    char *text = (char *)cf2_read_file(path, &len);
    if (!text) {
        printf("CF2_AUDIO no manifest %s\n", path);
        return;
    }
    V m;
    if (js_json_parse(text, len, &m)) {
        V sounds = rt_get(m, rt_atomz("sounds"));
        Obj *keys = rt_keys_all(sounds);
        for (uint32_t i = 0; i < keys->len; i++) {
            int sid = atoi(keys->elems[i].s->s);
            if (sid < 0 || sid >= MAX_SID) continue;
            V e = rt_get(sounds, keys->elems[i].s);
            info[sid].ms = rt_toint32(rt_get(e, rt_atomz("ms")));
            Str *kind = rt_tostr(rt_get(e, rt_atomz("kind")));
            info[sid].music = !strcmp(kind->s, "music");
            if (!info[sid].ms && !info[sid].music) info[sid].ms = 1;
            if (info[sid].music && !info[sid].ms) info[sid].ms = 1;
            info[sid].bytes = rt_toint32(rt_get(e, rt_atomz("bytes")));
            Str *nm = rt_tostr(rt_get(e, rt_atomz("name")));
            static const char *voices[] = {"male ", "kid ", "gruff ", "snide ", "animal "};
            for (int k = 0; k < 5; k++) if (!strncmp(nm->s, voices[k], strlen(voices[k]))) info[sid].voice = 1;
            int intro = !strncmp(nm->s, "intro ", 6);
            if (info[sid].music && n_tracks < 64 && (intro || !strncmp(nm->s, "loop ", 5))) {
                tracks[n_tracks].sid = sid;
                tracks[n_tracks].intro = intro;
                snprintf(tracks[n_tracks].key, sizeof tracks[n_tracks].key, "%s", nm->s + (intro ? 6 : 5));
                n_tracks++;
            }
        }
        V st = rt_get(m, rt_atomz("streams"));
        if (st.tag == V_OBJ)
            for (uint32_t i = 0; i < st.o->len && n_streams < 16; i++) {
                V e = st.o->elems[i];
                StreamRun *r = &streams[n_streams++];
                snprintf(r->file, sizeof r->file, "%s", rt_tostr(rt_get(e, rt_atomz("file")))->s);
                r->from = rt_toint32(rt_get(e, rt_atomz("from")));
                r->to = rt_toint32(rt_get(e, rt_atomz("to")));
            }
    }
    free(text);
    for (int i = 0; i < n_tracks; i++)
        if (tracks[i].intro)
            for (int j = 0; j < n_tracks; j++)
                if (!tracks[j].intro && !strcmp(tracks[i].key, tracks[j].key)) next_track[tracks[i].sid] = tracks[j].sid;
    snprintf(base_dir, sizeof base_dir, "%s", base);
    snprintf(path, sizeof path, "%saudio/sfx_index.json", base);
    text = (char *)cf2_read_file(path, &len);
    if (text && js_json_parse(text, len, &m)) {
        Obj *keys = rt_keys_all(m);
        for (uint32_t i = 0; i < keys->len; i++) {
            int sid = atoi(keys->elems[i].s->s);
            V e = rt_get(m, keys->elems[i].s);
            if (sid < 0 || sid >= MAX_SID || e.tag != V_OBJ) continue;
            if (e.o->len < 2) continue;
            info[sid].pak_off = (uint32_t)rt_tonum(e.o->elems[0]);
            info[sid].pak_size = (uint32_t)rt_tonum(e.o->elems[1]);
            has_pak = 1;
        }
    }
    free(text);
    snprintf(path, sizeof path, "%saudio/music_ogg.json", base);
    text = (char *)cf2_read_file(path, &len);
    if (text && js_json_parse(text, len, &m) && m.tag == V_OBJ)
        for (uint32_t i = 0; i < m.o->len; i++) {
            Str *f = rt_tostr(m.o->elems[i]);
            int sid = f->s[0] == 'm' ? atoi(f->s + 1) : -1;
            if (sid >= 0 && sid < MAX_SID) info[sid].ogg = 1;
        }
    free(text);
#if HAS_AUDIO
    athena_sound_set_volume(100);
    athena_sfx_set_master_volume(100);
#endif
}

static int known(int sid) { return sid >= 0 && sid < MAX_SID && info[sid].ms > 0; }

static V transform_of(V target) {
    if (!is_clip(target)) return global_tf;
    V t = rt_get(target, k_snd);
    if (t.tag != V_OBJ) {
        t = vobj(rt_obj_new(rt_object_proto));
        rt_set(t, k_vol, vint(100));
        rt_set(t, k_pan, vint(0));
        rt_set(target, k_snd, t);
    }
    return t;
}

static float effective_volume(V clip) {
    float v = rt_tonum(rt_get(global_tf, k_vol)) / 100;
    for (Obj *c = is_clip(clip) ? clip.o : NULL; c; c = CL(c)->parent) {
        V t = rt_get(vobj(c), k_snd);
        if (t.tag == V_OBJ) v *= rt_tonum(rt_get(t, k_vol)) / 100;
    }
    return fmaxf(0, fminf(100, v * 100));
}

static float effective_pan(V clip) {
    for (Obj *c = is_clip(clip) ? clip.o : NULL; c; c = CL(c)->parent) {
        V t = rt_get(vobj(c), k_snd);
        if (t.tag == V_OBJ) {
            float p = rt_tonum(rt_get(t, k_pan));
            if (p != 0 && !isnan(p)) return p;
        }
    }
    return rt_tonum(rt_get(global_tf, k_pan));
}

static Inst *music;

#if HAS_AUDIO
static int sfx_pack = -1;
static unsigned sfx_pack_session;

static void sfx_pack_path(char *path, size_t capacity) {
    snprintf(path, capacity, "%saudio/sfx.pak", base_dir);
}

static int open_sfx_pack(void) {
    unsigned session = iopman_reset_count();
    if (sfx_pack >= 0 && sfx_pack_session == session)
        return sfx_pack;
    /* The old IOP discarded its descriptors. Closing one here could close a reused descriptor. */
    sfx_pack_session = session;
    char path[160];
    sfx_pack_path(path, sizeof path);
    bool locked = athena_disc_io_begin(athena_disc_io_path(path));
    sfx_pack = open(path, O_RDONLY);
    athena_disc_io_end(locked);
    return sfx_pack;
}

static int read_sfx_range(int pack, uint32_t offset, uint8_t *data, size_t size) {
    if (offset > LONG_MAX) return 0;
    bool optical = athena_disc_io_path(base_dir);
    bool locked = athena_disc_io_begin(optical);
    bool positioned = lseek(pack, (off_t)offset, SEEK_SET) == (off_t)offset;
    athena_disc_io_end(locked);
    if (!positioned) return 0;
    while (size) {
        size_t count = size;
        if (count > ATHENA_DISC_READ_CHUNK) count = ATHENA_DISC_READ_CHUNK;
        locked = athena_disc_io_begin(optical);
        ssize_t received = read(pack, data, count);
        athena_disc_io_end(locked);
        if (received <= 0) return 0;
        data += received;
        size -= (size_t)received;
    }
    return 1;
}

static int keep_sample(int sid, AthenaSfx *sfx, int pinned, int ee) {
    if (!ee && n_order == sizeof(order) / sizeof(order[0])) {
        athena_sfx_destroy(sfx);
        return 0;
    }
    CacheE *e = calloc(1, sizeof(*e));
    if (!e) {
        athena_sfx_destroy(sfx);
        return 0;
    }
    e->sfx = sfx;
    e->used = now();
    e->pinned = pinned;
    e->ee = ee;
    e->wanted = warm_gen;
    cache[sid] = e;
    if (!ee) order[n_order++] = sid;
    count.loads++;
    return 1;
}

static int sfx_playing(int sid);

/* drops the longest unused EE copy that the current match did not list; 0 when there is none */
static int drop_unwanted(void) {
    int victim = -1;
    for (int sid = 0; sid < MAX_SID; sid++) {
        CacheE *e = cache[sid];
        if (!e || !e->ee || e->wanted == warm_gen || sfx_playing(sid)) continue;
        if (victim < 0 || e->used < cache[victim]->used) victim = sid;
    }
    if (victim < 0) return 0;
    athena_sfx_destroy(cache[victim]->sfx);
    free(cache[victim]);
    cache[victim] = NULL;
    count.evicted++;
    return 1;
}

/* An EE-backed sample from a read buffer: uploaded now (upload) when SPU2 has room, otherwise at its first play. When
   the EE budget is full, older levels' effects make room if `replace`. */
static int keep_memory(int sid, const void *data, size_t size, int upload, int replace) {
    for (;;) {
        int result = ATHENA_SOUND_OK;
        AthenaSfx *sfx = upload ? athena_sfx_load_memory(data, size, &result) : athena_sfx_cache_memory(data, size, &result);
        if (sfx) return keep_sample(sid, sfx, 0, 1);
        if (upload && result == ATHENA_SOUND_ERR_SPU_MEMORY) { upload = 0; continue; }
        if (result != ATHENA_SOUND_ERR_MEMORY || !replace || !drop_unwanted()) return 0;
    }
}

static int load_sample(int sid, int pinned) {
    if (cache[sid]) return 1;
    if (n_order == sizeof(order) / sizeof(order[0])) return 0;
    int result = ATHENA_SOUND_ERR_OPEN;
    uint32_t t0 = cf2_now_ms();
    AthenaSfx *sfx = NULL;
    char path[160];
    if (has_pak && info[sid].pak_size) {
        sfx_pack_path(path, sizeof path);
        int pack = open_sfx_pack();
        if (pack >= 0)
            sfx = athena_sfx_load_file_range(path, pack, info[sid].pak_off, info[sid].pak_size, &result);
    } else {
        snprintf(path, sizeof path, "%saudio/s%d.adp", base_dir, sid);
        sfx = athena_sfx_load(path, &result);
    }
    uint32_t dt = cf2_now_ms() - t0;
    if (cf2_diag && dt > 20) printf("CF2_SLOWSND load %d %ums pinned=%d\n", sid, (unsigned)dt, pinned);
    /* r6 probe: how much of a slow load is the disc read? Re-read the same range (16 KB max) into a scratch buffer. */
    static int probes;
    if (dt > 40 && probes < 16 && has_pak && info[sid].pak_size && sfx) {
        probes++;
        static unsigned char scratch[ATHENA_DISC_READ_CHUNK];
        size_t want = info[sid].pak_size < sizeof scratch ? info[sid].pak_size : sizeof scratch;
        int pk = open_sfx_pack();
        uint32_t r0 = cf2_now_ms();
        bool optical = athena_disc_io_path(base_dir);
        bool lk = athena_disc_io_begin(optical);
        long got = -1;
        if (pk >= 0 && lseek(pk, (off_t)info[sid].pak_off, SEEK_SET) == (off_t)info[sid].pak_off) got = (long)read(pk, scratch, want);
        athena_disc_io_end(lk);
        cf2_tour_log("CF2_SNDPROBE sid=%d bytes=%u load_ms=%u raw16k_ms=%u got=%ld\n", sid, (unsigned)info[sid].pak_size, (unsigned)dt,
                     (unsigned)(cf2_now_ms() - r0), got);
    }
    if (!sfx) {
        printf("CF2_AUDIO load %d %s %s\n", sid, athena_sound_result_code(result), athena_sound_error_detail());
        return 0;
    }
    return keep_sample(sid, sfx, pinned, 0);
}

static int sfx_playing(int sid) {
    for (int i = 0; i < n_active; i++) if (active[i]->sid == sid && active[i]->channel >= 0) return 1;
    return 0;
}

static void evict_top(void) {
    int sid = order[--n_order];
    athena_sfx_destroy(cache[sid]->sfx);
    free(cache[sid]);
    cache[sid] = NULL;
    count.evicted++;
}

/* audsrv frees SPU2 memory only from the top of its stack; a sounding or pinned sample blocks everything below it.
   A stale sample (unused for STALE_MS) in the evictable run pops the stack down to it (game/audio.js evictFor). */
static int evict_for(uint32_t bytes) {
    int low = n_order;
    while (low > 0) {
        CacheE *e = cache[order[low - 1]];
        if (e->pinned || sfx_playing(order[low - 1])) break;
        low--;
    }
    int stale = -1;
    float oldest = now() - STALE_MS;
    for (int i = low; i < n_order; i++) {
        float used = cache[order[i]]->used;
        if (used <= oldest) { oldest = used; stale = i; }
    }
    if (stale >= 0) while (n_order > stale) evict_top();
    while (n_order > low && spu_free() < bytes) evict_top();
    return spu_free() >= bytes;
}
#endif

#if HAS_AUDIO
static int read_on_pool(int sid);
#endif

/* The cached sample of sid, or 0. A sample of the pack is then read on the job pool (a synchronous read was a
   60-130 ms hitch on the console) and the sound waits for it (dropped after LATE_MS); loose files (no pack) are
   loaded here, one per tick. */
static int request_sample(int sid) {
#if HAS_AUDIO
    CacheE *e = cache[sid];
    if (e) { e->used = now(); return 1; }
    if (loaded_this_tick || n_bank || info[sid].music || !info[sid].bytes) return 0;
    if (has_pak && info[sid].pak_size) return read_on_pool(sid);
    if (spu_free() < (uint32_t)info[sid].bytes + 64 && !evict_for((uint32_t)info[sid].bytes + 64)) return 0;
    loaded_this_tick = 1;
    return load_sample(sid, 0);
#else
    (void)sid;
    return 0;
#endif
}

static void voice_on_now(Inst *in);
static void voice_on(Inst *in) {
    uint32_t t0 = cf2_now_ms();
    voice_on_now(in);
    uint32_t dt = cf2_now_ms() - t0;
    if (cf2_diag && dt > 8) printf("CF2_SLOWPLAY sid=%d ms=%u\n", in->sid, (unsigned)dt);
}
static void voice_on_now(Inst *in) {
#if HAS_AUDIO
    CacheE *e = cache[in->sid];
    if (!e) return;
    athena_sfx_set_volume(e->sfx, (int)lroundf(effective_volume(in->clip)));
    athena_sfx_set_pan(e->sfx, (int)lroundf(fmaxf(-100, fminf(100, effective_pan(in->clip)))));
    in->channel = athena_sfx_play(e->sfx, -1);
    if (cf2_diag && in->channel < -1) printf("CF2_PLAYFAIL sid=%d %s\n", in->sid, athena_sound_result_code(in->channel));
    if (in->channel >= 0) count.plays++;
    else { count.busy++; in->channel = -1; }
#else
    in->channel = 0;
#endif
}

static void voice_off(Inst *in) {
#if HAS_AUDIO
    if (in->channel >= 0 && cache[in->sid]) athena_sfx_stop(cache[in->sid]->sfx, in->channel);
#endif
    in->channel = -1;
}

/* ---------- music stream ---------- */
static void close_stream(void) {
#if HAS_AUDIO
    if (!stream) return;
    athena_sound_stream_stop(stream, 0);
    if (stream_slot >= 0 && !prepared_tracks[stream_slot]) {
        /* a track read into RAM goes back to its slot: destroyed here, a match restart read ~2.8 MB of music from
           USB again, a 16 KB step per tick (r12 console: 6-14 fps for several seconds) */
        athena_sound_stream_rewind(stream);
        prepared_tracks[stream_slot] = stream;
        prepared_sids[stream_slot] = stream_sid;
    } else
        athena_sound_stream_destroy(stream);
    stream_slot = -1;
    stream = NULL;
    stream_key[0] = 0;
#endif
}

static void open_stream(const char *file, int loop, float offset_ms) {
#if HAS_AUDIO
    if (stream && strcmp(stream_key, file)) close_stream();
    if (!stream) {
        char path[160];
        int sid = file[0] == 'm' ? atoi(file + 1) : -1;
        music_path(sid, file, path, sizeof path);
        int r = 0;
        uint32_t t0 = cf2_now_ms();
        stream_slot = -1;
        for (int i = 0; i < 2; i++)
            if (prepared_tracks[i] && prepared_sids[i] == sid) { stream_slot = i; stream_sid = sid; break; }
        stream = take_track(sid);
        bool prepared = stream != NULL;
        if (!stream && pending_track) {
            athena_sound_prepare_destroy(pending_track);
            pending_track = NULL;
            pending_sid = 0;
        }
        if (!stream) stream = athena_sound_stream_open(path, &r);
        uint32_t dt = cf2_now_ms() - t0;
        if (cf2_diag && sid > 0)
            cf2_tour_log("CF2_TRACK %s prepared=%d ms=%u\n", path, prepared, (unsigned)dt);
        if (cf2_diag && dt > 20) printf("CF2_SLOWSND open %s %ums\n", path, (unsigned)dt);
        if (!stream) {
            printf("CF2_AUDIO stream %s %s\n", path, athena_sound_result_code(r));
            stream_key[0] = 0;
            return;
        }
        snprintf(stream_key, sizeof stream_key, "%s", file);
    }
    athena_sound_stream_set_loop(stream, loop);
    if (offset_ms > 0) athena_sound_stream_set_position(stream, (uint32_t)offset_ms);
    else athena_sound_stream_rewind(stream);
    stream_vol = -1;
    athena_sound_stream_play(stream, 0);
    seen_ends = seen_loops = 0;
    athena_sound_stream_get_events(stream, &seen_ends, &seen_loops);
    count.music++;
#else
    (void)file; (void)loop; (void)offset_ms;
#endif
}

static Inst *start_instance(V snd, int sid, V clip, float offset_ms, int loops) {
    if (!known(sid)) return NULL;
    Inst *in = calloc(1, sizeof(Inst));
    in->snd = snd;
    in->sid = sid;
    in->clip = clip;
    in->start = now() - offset_ms;
    in->dur = (float)(info[sid].ms > 1 ? info[sid].ms : 1);
    in->loops = loops > 1 ? loops : 1;
    in->played = 1;
    in->channel = -1;
    in->music = info[sid].music;
    if (n_active == cap_active) {
        cap_active = cap_active ? cap_active * 2 : 32;
        active = realloc(active, sizeof(Inst *) * (size_t)cap_active);
    }
    active[n_active++] = in;
    if (in->music) {
        if (music && music != in) {
            Inst *m = music;
            m->done = 1;   /* finish(music, false) */
            music = NULL;
            for (int i = 0; i < n_active; i++)
                if (active[i] == m) { memmove(active + i, active + i + 1, sizeof(Inst *) * (size_t)(n_active - i - 1)); n_active--; break; }
            free(m);
        }
        music = in;
        char file[32];
        snprintf(file, sizeof file, "m%d.wav", sid);
        open_stream(file, in->loops > 1, offset_ms);
#if HAS_AUDIO
        /* the music ends when the stream really ends (the game clock can lag behind, game/audio.js) */
        if (stream && !strcmp(stream_key, file)) in->real = 1;
        int nx = next_track[sid];
        if (nx && !pending_track && (!prepared_tracks[1] || prepared_sids[1] != nx)) {
            char path[160];
            track_path(nx, path, sizeof path);
            pending_track = athena_sound_prepare_begin(path, NULL);
            pending_sid = nx;
        }
#endif
    } else if (HAS_AUDIO) {
        if (request_sample(sid)) voice_on(in);
        else {
            if (n_waiting == cap_waiting) {
                cap_waiting = cap_waiting ? cap_waiting * 2 : 32;
                waiting = realloc(waiting, sizeof(Inst *) * (size_t)cap_waiting);
            }
            waiting[n_waiting++] = in;
        }
    } else voice_on(in);
    return in;
}

/* finish: removes the instance; complete runs onSoundComplete */
static void finish(Inst *in, int complete) {
    if (in->done) return;
    in->done = 1;
    if (in->music) {
        if (music == in) {
            music = NULL;
            close_stream();
        }
    } else voice_off(in);
    for (int i = 0; i < n_waiting; i++)
        if (waiting[i] == in) { memmove(waiting + i, waiting + i + 1, sizeof(Inst *) * (size_t)(n_waiting - i - 1)); n_waiting--; break; }
    for (int i = 0; i < n_active; i++)
        if (active[i] == in) {
            memmove(active + i, active + i + 1, sizeof(Inst *) * (size_t)(n_active - i - 1));
            n_active--;
            break;
        }
    V snd = in->snd;
    free(in);
    if (complete && snd.tag == V_OBJ) {
        V f = rt_get(snd, k_on_complete);
        if (f.tag == V_OBJ && f.o->kind == O_FUNC) {
            JsTry t;
            t.prev = js_try_top;
            js_try_top = &t;
            js_loop_reset();
            if (!setjmp(t.jb)) js_call(f, snd, 0, NULL);
            else report_error("onSoundComplete", -1, 0, t.msg);
            js_try_top = t.prev;
        }
    }
}

/* the Sound object's current instance: kept as an opaque index-free pointer check */
static Inst *inst_of(V snd) {
    for (int i = 0; i < n_active; i++) if (active[i]->snd.tag == V_OBJ && snd.tag == V_OBJ && active[i]->snd.o == snd.o) {
        /* the newest instance started by this Sound is the one snd.$inst names */
        Inst *last = active[i];
        for (int j = i + 1; j < n_active; j++) if (active[j]->snd.tag == V_OBJ && active[j]->snd.o == snd.o) last = active[j];
        return last;
    }
    return NULL;
}

V audio_sound_duration(int sid) { return sid >= 0 && sid < MAX_SID && info[sid].ms ? vint(info[sid].ms) : UNDEF; }

void audio_sound_start(V snd, float offset_sec, float loops) {
    V cid = rt_get(snd, k_cid);
    if (cid.tag == V_UNDEF) return;
    int sid = rt_toint32(cid);
    if (!known(sid)) return;
    start_instance(snd, sid, rt_get(snd, k_target), fmaxf(0, offset_sec * 1000), isnan(loops) ? 0 : (int)loops);
}

void audio_sound_stop(V snd, V id) {
    int sid = -1;
    if (id.tag != V_UNDEF) {
        Prop *p = rt_own(lib.export_map, rt_intern(rt_tostr(id)));
        if (!p) return;
        sid = rt_toint32(p->v);
    }
    V target = rt_get(snd, k_target);
    for (int i = n_active - 1; i >= 0; i--) {
        if (i >= n_active) continue;
        Inst *in = active[i];
        if (sid >= 0 && in->sid != sid) continue;
        if (is_clip(target)) {
            int inside = 0;
            for (Obj *c = is_clip(in->clip) ? in->clip.o : NULL; c; c = CL(c)->parent) if (c == target.o) inside = 1;
            if (!inside) continue;
        }
        finish(in, 0);
    }
}

V audio_sound_position(V snd) {
    Inst *in = inst_of(snd);
    if (!in) return vint(0);
#if HAS_AUDIO
    if (in->real && stream) return vint((int32_t)athena_sound_stream_get_position(stream));
#endif
    return vnum(fmaxf(0, fmodf(now() - in->start, in->dur)));
}

V audio_transform(V snd) { return transform_of(rt_get(snd, k_target)); }

void audio_stop_all(void) {
    for (int i = n_active - 1; i >= 0; i--) if (i < n_active) finish(active[i], 0);
    if (root_stream < 0) close_stream();
}

void sound_stop_clip(V sound) { rt_call_method(sound, rt_atomz("stop"), 0, NULL); }

void audio_frame_sound(int32_t enc, Obj *clip) {
    int sid = enc & 0xffff, sync_stop = (enc >> 16) & 1, no_multiple = (enc >> 17) & 1;
    int loops = (int)((uint32_t)enc >> 18);
    if (sync_stop) {
        for (int i = n_active - 1; i >= 0; i--) if (i < n_active && active[i]->sid == sid) finish(active[i], 0);
        return;
    }
    if (no_multiple)
        for (int i = 0; i < n_active; i++) if (active[i]->sid == sid && !active[i]->done) return;
    start_instance(UNDEF, sid, vobj(clip), 0, loops);
}

/* The root timeline's stream sound follows the root playhead (tools/build_audio.py cut it into runs). */
static void sync_root_stream(void) {
    Clip *r = player.root ? CL(player.root) : NULL;
    int want = -1;
    if (r && r->playing)
        for (int i = 0; i < n_streams; i++) if (r->fr >= streams[i].from && r->fr <= streams[i].to) want = i;
    const float rate = 38;   /* the SWF frame rate (player.rate) */
    if (want == root_stream) {
#if HAS_AUDIO
        if (want >= 0 && stream && !strcmp(stream_key, streams[want].file)) {
            float expect = (float)(r->fr - streams[want].from) * 1000 / rate;
            if (fabsf((float)athena_sound_stream_get_position(stream) - expect) > 400) athena_sound_stream_set_position(stream, (uint32_t)expect);
        }
#endif
        return;
    }
    root_stream = want;
    if (want < 0) {
        if (!music) close_stream();
        return;
    }
    if (music) finish(music, 0);
    open_stream(streams[want].file, 0, (float)(r->fr - streams[want].from) * 1000 / rate);
}

static void pump_bank(void) {
#if HAS_AUDIO
    /* one pinned voice per tick, while nothing else loaded on it */
    while (n_bank && !loaded_this_tick) {
        int sid = bank_queue[0];
        memmove(bank_queue, bank_queue + 1, sizeof(int) * (size_t)--n_bank);
        if (cache[sid]) continue;
        loaded_this_tick = 1;
        load_sample(sid, 1);
    }
#endif
}

void audio_update(void) {
    float t = now();
    loaded_this_tick = 0;
#if HAS_AUDIO
    if (pending_track) {
        uint32_t t0 = cf2_now_ms();
        int result = athena_sound_prepare_step(pending_track, ATHENA_DISC_READ_CHUNK);
        uint32_t dt = cf2_now_ms() - t0;
        if (cf2_diag && dt > 30) printf("CF2_SLOWSND prefetch %ums\n", (unsigned)dt);
        if (result) {
            athena_sound_stream_destroy(prepared_tracks[1]);
            prepared_tracks[1] = athena_sound_prepare_take(pending_track);
            prepared_sids[1] = prepared_tracks[1] ? pending_sid : 0;
            athena_sound_prepare_destroy(pending_track);
            pending_track = NULL;
            pending_sid = 0;
        }
        loaded_this_tick = 1;
    }
#endif
    pump_bank();
    for (int i = n_waiting - 1; i >= 0; i--) {
        if (i >= n_waiting) continue;
        Inst *in = waiting[i];
        int drop = in->done || t - in->start > LATE_MS;
        if (!in->done && drop) count.dropped++;
        if (drop || request_sample(in->sid)) {
            memmove(waiting + i, waiting + i + 1, sizeof(Inst *) * (size_t)(n_waiting - i - 1));
            n_waiting--;
            if (!drop) voice_on(in);
        }
    }
#if HAS_AUDIO
    if (stream && music && music->real) {
        uint32_t ends = seen_ends, loops = seen_loops;
        athena_sound_stream_get_events(stream, &ends, &loops);
        if (loops != seen_loops && ++music->played >= music->loops) athena_sound_stream_set_loop(stream, 0);
        if (ends != seen_ends) music->ended = 1;
        seen_ends = ends;
        seen_loops = loops;
    }
#endif
    for (int i = n_active - 1; i >= 0; i--) {
        if (i >= n_active) continue;
        Inst *in = active[i];
        if (in->done) continue;
        if (is_clip(in->clip) && CL(in->clip.o)->removed && !in->music) in->clip = UNDEF;
        if (in->real) {
            if (in->ended) finish(in, 1);
            continue;
        }
        float end = in->start + in->dur * (float)in->played;
        if (t < end) continue;
        if (in->played < in->loops) {
            in->played++;
            if (!in->music && in->channel >= 0) voice_on(in);
            continue;
        }
        finish(in, 1);
    }
    sync_root_stream();
#if HAS_AUDIO
    if (stream) {
        int v = (int)lroundf(music ? effective_volume(music->clip) : effective_volume(UNDEF));
        if (v != stream_vol) {
            stream_vol = v;
            athena_sound_set_volume(v);
        }
    }
#endif
}

void audio_process(void) {}

/* Boot preload (main.js preloadAudio, once pad 1 negotiated): the interface sounds heard on every screen at the
   bottom of the SPU2 stack, then the character voices pinned, one per tick. */
void audio_preload_boot(void) {
#if HAS_AUDIO
    static const char *ui[] = {"flick", "button hover", "select", "back", "next", "beepy", "Flop"};
    for (int i = 0; i < 7; i++) {
        Prop *p = rt_own(lib.export_map, rt_atomz(ui[i]));
        if (!p) continue;
        int sid = rt_toint32(p->v);
        if (sid < 0 || sid >= MAX_SID || cache[sid] || info[sid].music || !info[sid].bytes) continue;
        load_sample(sid, 1);
    }
    for (int sid = 0; sid < MAX_SID && n_bank < 256; sid++)
        if (info[sid].voice && !info[sid].music && info[sid].bytes && !cache[sid]) bank_queue[n_bank++] = sid;
#endif
}

/* the queued boot sounds in one go (boot screen) */
void audio_preload_flush(void (*progress)(float)) {
#if HAS_AUDIO
    int total = n_bank, k = 0;
    while (n_bank) {
        loaded_this_tick = 0;
        pump_bank();
        if (progress && (++k & 7) == 0) progress((float)(total - n_bank) / (float)total);
    }
    loaded_this_tick = 0;
#else
    (void)progress;
#endif
}

#if HAS_AUDIO
#define RAM_EXTRA_MAX (40u << 10)   /* a longer effect outside the level's lists is not worth its RAM */
#define SFX_EE_BUDGET (2304u << 10)
#define RAM_FREE_FLOOR (3300u << 10)
#define SFX_READ_WINDOW (64u << 10)
#define SFX_READ_GAP (8u << 10)
uint32_t athena_system_get_free_memory_native(void);
static int unfit[256], n_unfit;
static int ram_cache_step(uint32_t deadline);
static struct {
    int todo[1024], m, i, count, active, wanted, missed, reads;
    uint32_t used, t0;
} rq;
static int cmp_pak(const void *a, const void *b) {
    uint32_t x = info[*(const int *)a].pak_off, y = info[*(const int *)b].pak_off;
    return x < y ? -1 : x > y;
}

/* A level's match sounds (matchset.json) loaded while the match loads, in pack order (game/audio.js warmSet). */
/* Warming a set of sounds, in steps (a match's set took ~0.5 s in one go, a freeze while the players spawned):
   audio_warm_begin() picks the sounds, audio_warm_continue() loads them until a deadline. */
static struct { int todo[1024], n, i, extra; V sids; } wq;
static int wq_rooted;

/* The match set's sound reads run on the job pool (athena/job.h): on the console a 16 KB read from USB took ~27 ms and a
   whole sample 60-130 ms (r6 CF2_SNDPROBE), all of it on the drawing thread, so every warm frame ran at 8-15 fps. A worker
   now reads up to WRING samples ahead; the drawing thread only uploads the ones already read (athena_sfx_load_memory). */
#define WRING 4
typedef struct { char path[160]; uint32_t off, size; uint8_t *buf; } WRead;
static struct { AthenaJob *job; int sid; } wring[WRING];
static int wring_n, wq_sub, warm_waiting;

static int wread_run(AthenaJob *job, void *data) {
    WRead *r = data;
    bool optical = athena_disc_io_path(r->path);
    bool lk = athena_disc_io_begin(optical);
    int fd = open(r->path, O_RDONLY);
    bool ok = fd >= 0 && lseek(fd, (off_t)r->off, SEEK_SET) == (off_t)r->off;
    athena_disc_io_end(lk);
    uint8_t *b = ok ? malloc(r->size) : NULL;
    uint32_t done = 0;
    while (b && done < r->size) {
        if (athena_job_should_stop(job)) { ok = false; break; }
        size_t n = r->size - done;
        if (n > ATHENA_DISC_READ_CHUNK) n = ATHENA_DISC_READ_CHUNK;
        lk = athena_disc_io_begin(optical);
        ssize_t g = read(fd, b + done, n);
        athena_disc_io_end(lk);
        if (g <= 0) { ok = false; break; }
        done += (uint32_t)g;
    }
    if (fd >= 0) {
        lk = athena_disc_io_begin(optical);
        close(fd);
        athena_disc_io_end(lk);
    }
    if (!b || !ok || done < r->size) { free(b); return -1; }
    athena_job_lock(job);
    r->buf = b;
    athena_job_unlock(job);
    return 0;
}
static void wread_release(void *data) { WRead *r = data; free(r->buf); free(r); }
static const AthenaJobType wread_type = { "CF2SfxRead", wread_run, wread_release, -2, ATHENA_JOB_PRIORITY_IO };

/* One on-demand read at a time. Collects a finished one (whatever its sid) before starting the next. */
static int read_on_pool(int sid) {
    static AthenaJob *job;
    static int job_sid;
    if (job) {
        int res = 0;
        AthenaJobState st = athena_job_state(job, &res);
        if (st == ATHENA_JOB_RUNNING) return 0;
        int s = job_sid;
        if (st == ATHENA_JOB_DONE && !cache[s]) {
            WRead *r = athena_job_data(job);
            uint32_t t0 = cf2_now_ms();
            keep_memory(s, r->buf, r->size, 1, 1);
            if (cf2_diag) printf("CF2_ONDEMAND sid=%d bytes=%u upload_ms=%u\n", s, (unsigned)r->size, (unsigned)(cf2_now_ms() - t0));
            loaded_this_tick = 1;
        }
        athena_job_release(job);
        job = NULL;
        if (cache[sid]) return 1;
        if (loaded_this_tick) return 0;
    }
    WRead *r = calloc(1, sizeof *r);
    if (!r) return 0;
    sfx_pack_path(r->path, sizeof r->path);
    r->off = (uint32_t)info[sid].pak_off;
    r->size = (uint32_t)info[sid].pak_size;
    job = athena_job_submit(&wread_type, r);
    job_sid = sid;
    return 0;
}

static void wring_reset(void) {
    for (int i = 0; i < wring_n; i++) if (wring[i].job) athena_job_release(wring[i].job);
    wring_n = 0;
    wq_sub = 0;
    rq.m = rq.i = 0;
}
int audio_warm_waiting(void) { return warm_waiting; }

void audio_warm_begin(V sids, int extra) {
    if (!wq_rooted) { wq.sids = UNDEF; rt_root(&wq.sids); wq_rooted = 1; }
    wring_reset();
    warm_waiting = 0;
    wq.n = wq.i = 0;
    rq.active = rq.m = rq.i = 0;   /* a new warm drops a RAM pass still running */
    wq.extra = extra;
    wq.sids = sids;
    if (!extra) warm_gen++;
    athena_sfx_set_ee_budget(SFX_EE_BUDGET);
    if (sids.tag != V_OBJ) return;
    for (uint32_t i = 0; i < sids.o->len; i++) {
        int sid = rt_toint32(sids.o->elems[i]);
        if (sid >= 0 && sid < MAX_SID && cache[sid]) cache[sid]->wanted = warm_gen;
    }
    if (!extra) {
        /* pop every unpinned silent sample on top of the stack so the match set gets their room */
        while (n_order) {
            int top = order[n_order - 1];
            if (cache[top]->pinned || sfx_playing(top)) break;
            evict_top();
        }
    }
    int64_t room = (int64_t)spu_free() - 160 * 1024;
    for (uint32_t i = 0; i < sids.o->len && wq.n < 1024; i++) {
        int sid = rt_toint32(sids.o->elems[i]);
        if (sid < 0 || sid >= MAX_SID || cache[sid] || info[sid].music || !info[sid].bytes) continue;
        if (extra) {
            if (room - info[sid].bytes < 0) continue;
            room -= info[sid].bytes;
        }
        wq.todo[wq.n++] = sid;
    }
    if (has_pak) qsort(wq.todo, (size_t)wq.n, sizeof(int), cmp_pak);
}

/* Engine B10: this match's effects that are only in EE RAM go to SPU2 now, behind the loading bar, instead of at their
   first play in the fight (a DMA to the IOP). Only when the room is clear of the reserve: an upload never has to drop
   another sample, so a failure just leaves the copy to its first play as before. */
static int uploaded_early;
static void upload_wanted(void) {
    if (cf2_warm_flags & 4) return;
    for (int sid = 0; sid < MAX_SID; sid++) {
        CacheE *e = cache[sid];
        if (!e || !e->ee || e->wanted != warm_gen || athena_sfx_is_resident(e->sfx)) continue;
        if (spu_free() < (uint32_t)info[sid].bytes + 160u * 1024u) continue;
        if (athena_sfx_upload(e->sfx) == ATHENA_SOUND_OK) uploaded_early++;
    }
    cf2_tour_log("CF2_SFXUPLOAD early=%d spuFree=%u\n", uploaded_early, (unsigned)spu_free());
}

/* Loads until cf2_now_ms() reaches deadline; returns the samples loaded, and sets *done when the set is complete. */
int audio_warm_continue(uint32_t deadline, int *done) {
    int loaded = 0;
    *done = 0;
    warm_waiting = 0;
    while (wq.i < wq.n) {
        /* keep the workers WRING samples ahead */
        while (wring_n < WRING && wq_sub < wq.n) {
            int sid = wq.todo[wq_sub++];
            AthenaJob *job = NULL;
            if (!cache[sid] && has_pak && info[sid].pak_size && info[sid].pak_size <= INT_MAX) {
                WRead *r = calloc(1, sizeof *r);
                if (r) {
                    sfx_pack_path(r->path, sizeof r->path);
                    r->off = (uint32_t)info[sid].pak_off;
                    r->size = (uint32_t)info[sid].pak_size;
                    job = athena_job_submit(&wread_type, r);   /* frees r on failure */
                }
            }
            wring[wring_n].job = job;   /* NULL: read synchronously when it is its turn */
            wring[wring_n].sid = sid;
            wring_n++;
        }
        if (!wring_n) break;
        int sid = wring[0].sid;
        int room = spu_free() >= (uint32_t)info[sid].bytes + 96 * 1024;   /* else kept in EE RAM only */
        if (wring[0].job) {
            int res = 0;
            AthenaJobState st = athena_job_state(wring[0].job, &res);
            if (st == ATHENA_JOB_RUNNING) { warm_waiting = 1; return loaded; }
            if (st == ATHENA_JOB_DONE && !cache[sid]) {
                WRead *r = athena_job_data(wring[0].job);
                loaded += keep_memory(sid, r->buf, r->size, room, 1);
            }
            athena_job_release(wring[0].job);
        } else {
            loaded += load_sample(sid, 0);
        }
        for (int i = 1; i < wring_n; i++) wring[i - 1] = wring[i];
        wring_n--;
        wq.i++;
        if (wq.i < wq.n && (int32_t)(cf2_now_ms() - deadline) >= 0) return loaded;
    }
    V sids = wq.sids;
    if (wq.extra && sids.tag == V_OBJ) {
        /* Keep the level's overflow in EE RAM first, then other short effects, in pack order within each pass. */
        if (!rq.active) {
            int m = 0;
            for (uint32_t i = 0; i < sids.o->len && m < 1024; i++) {
                int sid = rt_toint32(sids.o->elems[i]);
                if (sid >= 0 && sid < MAX_SID && !cache[sid] && !info[sid].music && info[sid].pak_size) rq.todo[m++] = sid;
            }
            for (int i = 0; i < n_unfit && m < 1024; i++) if (!cache[unfit[i]]) rq.todo[m++] = unfit[i];
            qsort(rq.todo, (size_t)m, sizeof(int), cmp_pak);
            /* then every effect not in the level's lists (voices are pinned since boot), in pack order */
            int wanted = m;
            for (int sid = 0; sid < MAX_SID && m < 1024; sid++) {
                if (cache[sid] || info[sid].music || info[sid].voice || !info[sid].bytes || !info[sid].pak_size ||
                    info[sid].pak_size > RAM_EXTRA_MAX) continue;
                int k = 0;
                while (k < wanted && rq.todo[k] != sid) k++;
                if (k == wanted) rq.todo[m++] = sid;
            }
            qsort(rq.todo + wanted, (size_t)(m - wanted), sizeof(int), cmp_pak);
            rq.wanted = wanted;
            rq.m = m; rq.i = 0; rq.count = 0; rq.missed = 0; rq.reads = 0;
            rq.used = 0; rq.t0 = cf2_now_ms(); rq.active = 1;
        }
        if (!ram_cache_step(deadline)) return loaded;
        rq.active = 0;
        n_unfit = 0;
        upload_wanted();
    } else {
        /* the set's own sounds that did not fit: kept for the RAM pass of the extra call */
        n_unfit = 0;
        for (int i = 0; i < wq.n; i++) if (!cache[wq.todo[i]] && n_unfit < 256) unfit[n_unfit++] = wq.todo[i];
    }
    wq.sids = UNDEF;
    *done = 1;
    return loaded;
}

int audio_warm_sounds(V sids, int extra) {
    int done;
    audio_warm_begin(sids, extra);
    return audio_warm_continue(cf2_now_ms() + 0x7fffffff, &done);
}

static void ram_cache_miss(int sid) {
    if (cf2_diag) printf("CF2_SFXMISS %d %u %d\n", sid, (unsigned)info[sid].pak_size, rq.i < rq.wanted);
    rq.missed++;
}

/* This pass runs behind match loading. Reuse the pack descriptor and read nearby samples in one range,
 * avoiding an open/seek/close for each effect. The engine accounts for the total EE SFX budget. */
static int ram_cache_step(uint32_t deadline) {
    int pack = rq.i < rq.m ? open_sfx_pack() : -1;
    while (rq.i < rq.m) {
        int sid = rq.todo[rq.i];
        if (cache[sid]) {
            rq.i++;
            continue;
        }
        uint32_t start = info[sid].pak_off, size = info[sid].pak_size;
        if (pack < 0 || (rq.i >= rq.wanted && athena_system_get_free_memory_native() <= RAM_FREE_FLOOR + size)) {
            ram_cache_miss(sid);
            rq.i++;
            continue;
        }
        uint64_t end = (uint64_t)start + size;
        int next = rq.i + 1, limit = rq.i < rq.wanted ? rq.wanted : rq.m;
        while (next < limit) {
            const SoundInfo *entry = &info[rq.todo[next]];
            uint64_t next_end = (uint64_t)entry->pak_off + entry->pak_size;
            if (entry->pak_off > end + SFX_READ_GAP || next_end > (uint64_t)start + SFX_READ_WINDOW) break;
            if (next_end > end) end = next_end;
            next++;
        }
        uint8_t *data = malloc((size_t)(end - start));
        int ready = data && read_sfx_range(pack, start, data, (size_t)(end - start));
        rq.reads++;
        for (; rq.i < next; rq.i++) {
            sid = rq.todo[rq.i];
            if (cache[sid]) continue;
            size = info[sid].pak_size;
            if (ready && (rq.i < rq.wanted || athena_system_get_free_memory_native() > RAM_FREE_FLOOR + size)) {
                if (keep_memory(sid, data + (info[sid].pak_off - start), size, 0, rq.i < rq.wanted)) {
                    rq.used += size;
                    rq.count++;
                    continue;
                }
            }
            ram_cache_miss(sid);
        }
        free(data);
        if (rq.i < rq.m && (int32_t)(cf2_now_ms() - deadline) >= 0) return 0;
    }
    if (rq.m) cf2_tour_log("CF2_SFXRAM n=%d KB=%u ms=%u missed=%d reads=%d\n", rq.count, (unsigned)(rq.used >> 10),
                         (unsigned)(cf2_now_ms() - rq.t0), rq.missed, rq.reads);
    rq.m = rq.i = 0;
    return 1;
}

void audio_disk_quiet(void) {
    if (sfx_pack >= 0 && sfx_pack_session == iopman_reset_count())
        close(sfx_pack);
    sfx_pack = -1;
}

/* The level's intro track (index 0) and its loop (index 1), from the music table; 0 when the set has none. */
static int level_music(const char *set_name, int sids[2]) {
    if (strncmp(set_name, "lv", 2)) return 0;
    char key[16];
    snprintf(key, sizeof key, "%d", atoi(set_name + 2));
    for (int i = 0; i < n_tracks; i++) {
        if (!tracks[i].intro || strcmp(tracks[i].key, key)) continue;
        sids[0] = tracks[i].sid;
        sids[1] = next_track[tracks[i].sid];
        return 1;
    }
    return 0;
}

/* Prepares (reads into RAM) the level's track `index` a chunk at a time until the deadline; returns 1 while that
   track is still being read, 0 when it is done or there is none. On the console one track took 0.5-3.6 s read whole
   (2.1 MB of PCM from USB), a freeze on the controls screen or, when the warm was late, at the match start. */
static AthenaSoundPreparation *warm_prep;
static uint32_t warm_prep_t0;
static int warm_prep_job;   /* the read runs on a job thread */

void audio_warm_music_reset(void) {
    athena_sound_prepare_destroy(warm_prep);
    warm_prep = NULL;
    warm_prep_job = 0;
}

int audio_warm_music_step(const char *set_name, int index, uint32_t deadline) {
    int sids[2];
    if (index < 0 || index > 1 || !level_music(set_name, sids) || !sids[index]) { audio_warm_music_reset(); return 0; }
    if (!warm_prep) {
        char path[160];
        if (index == 0) clear_prepared_tracks();
        track_path(sids[index], path, sizeof path);
        warm_prep_t0 = cf2_now_ms();
        warm_prep = athena_sound_prepare_begin(path, NULL);
        if (!warm_prep) {
            cf2_tour_log("CF2_WARMMUSIC sid=%d index=%d ok=0\n", sids[index], index);
            return 0;
        }
        /* The read runs on a job thread (engine B11), so the loading bar keeps drawing. ERR_THREAD leaves the
           old behaviour: every step() reads a chunk itself. */
        warm_prep_job = !(cf2_warm_flags & 1) && athena_sound_prepare_start(warm_prep) == ATHENA_SOUND_OK;
    }
    for (;;) {
        /* the 16 KB maximum: this runs behind the loading screen, where the cost is one USB round trip per read (with
           8 KB, from the time this ran during play, the music took 40% longer on the console: r8) */
        int r = athena_sound_prepare_step(warm_prep, ATHENA_DISC_READ_CHUNK);
        if (r) {
            athena_sound_stream_destroy(prepared_tracks[index]);
            prepared_tracks[index] = athena_sound_prepare_take(warm_prep);
            prepared_sids[index] = prepared_tracks[index] ? sids[index] : 0;
            athena_sound_prepare_destroy(warm_prep);
            warm_prep = NULL;
            warm_prep_job = 0;
            cf2_tour_log("CF2_WARMMUSIC sid=%d index=%d ok=%d ms=%u\n", sids[index], index, prepared_tracks[index] != NULL,
                         (unsigned)(cf2_now_ms() - warm_prep_t0));
            return 0;
        }
        if ((int32_t)(cf2_now_ms() - deadline) >= 0) return 1;
        if (warm_prep_job) {
            /* a job that has not finished in 20 s is abandoned (the track then streams from the disc in the match) */
            if (cf2_now_ms() - warm_prep_t0 > 20000) {
                cf2_tour_log("CF2_WARMMUSIC sid=%d index=%d TIMEOUT\n", sids[index], index);
                audio_warm_music_reset();
                return 0;
            }
            usleep(1000);   /* the job is reading: nothing to do until it finishes */
        }
    }
}

/* Fraction (0..1) of the music track being read; 0 when none. For the loading bar. */
float audio_warm_music_fraction(void) {
    size_t loaded = 0, total = 0;
    if (!warm_prep) return 0.0f;
    athena_sound_prepare_progress(warm_prep, &loaded, &total);
    return total ? (float)loaded / (float)total : 0.0f;
}

/* Fraction (0..1) of the sound passes (the level's set, then the RAM pass). */
float audio_warm_sfx_fraction(void) {
    if (rq.active && rq.m) return (float)rq.i / (float)rq.m;
    return wq.n ? (float)wq.i / (float)wq.n : 0.0f;
}

int audio_warm_music_track(const char *set_name, int index) {
    if (index > 1) return 0;
    int sids[2];
    if (!level_music(set_name, sids) || !sids[index]) return 0;
    while (audio_warm_music_step(set_name, index, cf2_now_ms() + 0x7fffffff)) {}
    return 1;
}

void audio_warm_music(const char *set_name) {
    for (int i = 0; audio_warm_music_track(set_name, i); i++) {}
}

#endif

void audio_stats(char *out, size_t cap) {
#if HAS_AUDIO
    AthenaSoundMemoryStats st;
    athena_sfx_get_memory_stats(&st);
    snprintf(out, cap, "{\"active\":%d,\"cached\":%d,\"bank\":%d,\"spuFree\":%u,\"spuWasted\":%u,\"stream\":\"%s\",\"plays\":%d,\"busy\":%d,\"loads\":%d,\"evicted\":%d,\"music\":%d,\"dropped\":%d}",
             n_active, n_order, n_bank, (unsigned)st.free, (unsigned)st.wasted, stream_key, count.plays, count.busy, count.loads, count.evicted, count.music, count.dropped);
#else
    snprintf(out, cap, "{\"active\":%d}", n_active);
#endif
}

static void frame_sound_adapter(int enc, Obj *clip) { audio_frame_sound(enc, clip); }
__attribute__((constructor)) static void audio_bind(void) { frame_sound_hook = frame_sound_adapter; }
