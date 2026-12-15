/* Atlas page cache and render (game/flash.js: pakOpen/pakRead, packedRead/Trim/Flush, imageFromPacked, loadPage,
   warmMatch, ensurePages, render, capPages, evictPages). Pages come from assets/pages.pak: per page a 24-byte
   header (magic 'CF2P', w|h<<16, bpp, raw size, clut size, packed size), the CLUT, then the LZ4-packed indices. */
#include <fcntl.h>
#include <malloc.h>
#include <unistd.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clip.h"
#include "fs.h"
#include "pages.h"

/* Full pages (256x256, 8-bit: 64 KB) live in a fixed pool allocated once at boot: in the shared heap their
   buffers and the runtime's small blocks fragmented each other until a page no longer fit with 12 MB free. */
#define PAGE_BYTES 65536u
#define PAGE_SLOTS 72
#ifdef CF2_HOST
static uint8_t *slot_base;
static uint8_t slot_used[PAGE_SLOTS];

static uint8_t *slot_alloc(void) {
    if (!slot_base) slot_base = memalign(128, (size_t)PAGE_SLOTS * PAGE_BYTES);
    if (!slot_base) return NULL;
    for (int i = 0; i < PAGE_SLOTS; i++)
        if (!slot_used[i]) { slot_used[i] = 1; return slot_base + (size_t)i * PAGE_BYTES; }
    return NULL;
}
static int slot_of(const void *p) {
    if (!slot_base || (const uint8_t *)p < slot_base || (const uint8_t *)p >= slot_base + (size_t)PAGE_SLOTS * PAGE_BYTES) return -1;
    return (int)(((const uint8_t *)p - slot_base) / PAGE_BYTES);
}
static void px_free(void *p) {
    int i = slot_of(p);
    if (i >= 0) slot_used[i] = 0;
    else free(p);
}

#define cf2_tour_log printf
static uint32_t free_memory(void) { return 1u << 30; }
static void cd_lock(void) {}
static void cd_unlock(void) {}
static AthenaImage *image_from(uint32_t w, uint32_t h, int bpp, uint8_t *px, uint8_t *clut, uint32_t clut_size) {
    (void)w; (void)h; (void)bpp; (void)clut_size;
    px_free(px);
    free(clut);
    return (AthenaImage *)malloc(64);
}
static void image_free(AthenaImage *im) { free(im); }
#else
#include <athena/graphics.h>
#include <athena/page_archive.h>
#include <athena/disc_io.h>
static const char *base_dir;
static bool disc_locked;
static void cd_lock(void) { disc_locked = athena_disc_io_begin(athena_disc_io_path(base_dir)); }
static void cd_unlock(void) { athena_disc_io_end(disc_locked); }
void cf2_tour_log(const char *format, ...);
uint32_t athena_system_get_free_memory_native(void);
static uint32_t free_memory(void) { return athena_system_get_free_memory_native(); }
/* Full pages decode into the engine's image pool (slots reserved at boot, partial VRAM upload on); smaller pages
   into one heap block each (athena_image_decode_page). The engine owns both: destroy returns slot/block. */
static AthenaImagePool *page_pool;
static void image_free(AthenaImage *im) { athena_image_destroy(im); }
#endif

const float view_m[6] = {0.8f, 0, 0, 448.0f / 600.0f, 0, 0};

static const char *base_dir;
static char **page_names;
static uint32_t n_pages;
static AthenaImage *images[FS_MAX_PAGES];
static uint32_t page_last[FS_MAX_PAGES], page_retry[FS_MAX_PAGES], page_backoff[FS_MAX_PAGES];
static uint32_t pages_loaded, page_loads, page_fails, render_frame;
#define PAGE_CAP 60
#define PAGE_MAX 104   /* full pages are also bounded by PAGE_SLOTS */
#define PAGE_IDLE 45
#define PAGE_FREE_FLOOR (2u * 1048576u)
/* C build: no QuickJS heap to keep room for. At 3 MB the cache was thrown away mid-match (free memory dips below that
   as the heap grows) and every level page came back from the disc, ~120 ms each from an ISO. It is under 1.2 MB, and
   a failed allocation still drops it (rt_low_memory_hook, pak_read). */
#define PACKED_FREE_FLOOR (1800u << 10)
#define PACKED_BUDGET (1536u * 1024u)
static uint32_t page_max = PAGE_MAX, page_fail_frame;
PageIO pio;

/* ---------- pages.pak ---------- */
static void packed_drop(uint32_t i);
static uint32_t n_packed;
#ifdef CF2_HOST
static FILE *pak;
static uint32_t *pak_idx, pak_n;

static int pak_open(void) {
    char path[256];
    snprintf(path, sizeof path, "%spages.pak", base_dir);
    pak = fopen(path, "rb");
    if (!pak) return 0;
    uint32_t h[2];
    if (fread(h, 4, 2, pak) != 2 || h[0] != 0x4b324643u) { fclose(pak); pak = NULL; return 0; }
    pak_n = h[1];
    free(pak_idx);
    pak_idx = malloc(pak_n * 8);
    if (fread(pak_idx, 8, pak_n, pak) != pak_n) { fclose(pak); pak = NULL; return 0; }
    return 1;
}

static uint8_t *pak_read(uint32_t p, uint32_t *size) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!pak && !pak_open()) return NULL;
        if (p >= pak_n) return NULL;
        uint32_t off = pak_idx[p * 2], n = pak_idx[p * 2 + 1];
        uint8_t *b = malloc(n ? n : 1);
        /* out of memory (seen on the console after retrying a Zone 3 match: fread into NULL): the packed pages
           are only a cache, drop the oldest until the read fits; none left: a memory failure, not a disc one */
        while (!b && n_packed) {
            packed_drop(0);
            b = malloc(n ? n : 1);
        }
        if (!b) {
            printf("CF2_PAGEFAIL pak page=%u bytes=%u oom\n", (unsigned)p, (unsigned)n);
            return NULL;
        }
        cd_lock();
        int ok = fseek(pak, (long)off, SEEK_SET) == 0 && fread(b, 1, n, pak) == n;
        cd_unlock();
        if (ok && n >= 24 && *(uint32_t *)b == 0x50324643u) { *size = n; return b; }
        free(b);
        fclose(pak);
        pak = NULL;
    }
    return NULL;
}
#else
static AthenaPageArchive *pak;

static uint8_t *pak_read(uint32_t p, uint32_t *size) {
    char path[256];
    snprintf(path, sizeof path, "%spages.pak", base_dir);
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!pak && !(pak = athena_page_archive_open(path, NULL))) return NULL;
        void *bytes;
        size_t length;
        AthenaPageResult r = athena_page_archive_read(pak, p, &bytes, &length);
        /* out of memory (seen on the console after retrying a Zone 3 match): the packed pages are only a cache,
           drop the oldest until the read fits */
        while (r == ATHENA_PAGE_MEMORY && n_packed) {
            packed_drop(0);
            r = athena_page_archive_read(pak, p, &bytes, &length);
        }
        if (r == ATHENA_PAGE_OK) {
            *size = (uint32_t)length;
            return bytes;
        }
        if (r == ATHENA_PAGE_MEMORY) {
            cf2_tour_log("CF2_PAGEFAIL pak page=%u oom\n", (unsigned)p);
            return NULL;
        }
        if (r != ATHENA_PAGE_IO) return NULL;
        athena_page_archive_close(pak);
        pak = NULL;
    }
    return NULL;
}
#endif

/* ---------- the shared pages of pages.pak in EE RAM ---------- */
/* On the console any disc read inside a drawn frame cost ~25-30 ms per page or more (USB, ~600 KB/s): scene changes
   stalled for 150-600 ms. Every page but the level art (lvNN groups, ~2.7 MB) is read once at boot, behind the
   loading bar; it is then only an LZ4 decode. A level's art goes through the packed cache below, filled in the match
   loading step (warm_start). With the levels resident too the match ran out of memory (PCSX2, 24-byte malloc).
   Pages not resident (levels, or no room for the buffer) are read from the disc as before. */
static const uint8_t *ram_ptr[FS_MAX_PAGES];
static uint32_t ram_len[FS_MAX_PAGES];

static void pak_load(void (*progress)(float)) {
    char path[256];
    snprintf(path, sizeof path, "%spages.pak", base_dir);
    uint32_t t0 = cf2_now_ms(), head[2], total = 0, done = 0, count = 0;
    uint32_t *idx = NULL;
    uint8_t *buf = NULL, *chunk = memalign(64, 65536);
    cd_lock();
    int fd = open(path, O_RDONLY);
    int ok = chunk && fd >= 0 && read(fd, head, 8) == 8 && head[0] == 0x4b324643u && head[1] >= n_pages;
    if (ok) ok = (idx = malloc(head[1] * 8)) != NULL && read(fd, idx, head[1] * 8) == (int)(head[1] * 8);
    cd_unlock();
    for (uint32_t p = 0; ok && p < n_pages; p++)
        if (!page_is_level((int)p)) total += (idx[p * 2 + 1] + 15) & ~15u;
    if (ok) ok = (buf = memalign(64, total)) != NULL;
    /* pages are stored in index order: one forward pass through a 64 KB window, level art skipped by seeking */
    uint32_t have_at = 0, have = 0;
    for (uint32_t p = 0; ok && p < n_pages; p++) {
        if (page_is_level((int)p)) continue;
        uint32_t off = idx[p * 2], len = idx[p * 2 + 1], got = 0;
        while (ok && got < len) {
            uint32_t at = off + got;
            if (at < have_at || at >= have_at + have) {
                cd_lock();
                ok = lseek(fd, (off_t)at, SEEK_SET) == (off_t)at;
                int r = ok ? (int)read(fd, chunk, 65536) : 0;
                cd_unlock();
                ok = r > 0;
                have_at = at;
                have = ok ? (uint32_t)r : 0;
                if (progress && (++count & 7) == 0) progress((float)done / (float)total);
                continue;
            }
            uint32_t n = have_at + have - at;
            if (n > len - got) n = len - got;
            memcpy(buf + done + got, chunk + (at - have_at), n);
            got += n;
        }
        if (!ok) break;
        ram_ptr[p] = buf + done;
        ram_len[p] = len;
        done += (len + 15) & ~15u;
    }
    if (!ok) {
        memset(ram_ptr, 0, sizeof ram_ptr);
        free(buf);
    }
    if (fd >= 0) close(fd);
    free(idx);
    free(chunk);
    cf2_tour_log("CF2_PAKRAM ok=%d KB=%u ms=%u free=%u\n", ok, (unsigned)(total >> 10), (unsigned)(cf2_now_ms() - t0),
                 (unsigned)free_memory());
}

/* ---------- packed LRU (insertion order = age; a hit moves to the end) ---------- */
typedef struct { uint32_t page; uint8_t *b; uint32_t n; } Packed;
static Packed *packed;
static uint32_t cap_packed, packed_total;

static int packed_find(uint32_t p) {
    for (uint32_t i = 0; i < n_packed; i++) if (packed[i].page == p) return (int)i;
    return -1;
}
static void packed_drop(uint32_t i) {
    packed_total -= packed[i].n;
    free(packed[i].b);
    memmove(packed + i, packed + i + 1, sizeof(Packed) * (n_packed - i - 1));
    n_packed--;
}

extern int cf2_diag;
static int match_loaded;   /* this match already had its loading step */

static const uint8_t *packed_read(uint32_t p, uint32_t *size) {
    if (ram_ptr[p]) { pio.hit++; *size = ram_len[p]; return ram_ptr[p]; }
    int i = packed_find(p);
    if (i >= 0) {
        pio.hit++;
        Packed e = packed[i];
        memmove(packed + i, packed + i + 1, sizeof(Packed) * (n_packed - (uint32_t)i - 1));
        packed[n_packed - 1] = e;
        *size = e.n;
        return e.b;
    }
    uint32_t t0 = cf2_now_ms();
    uint32_t n;
    if (cf2_diag && match_loaded) printf("CF2_MATCHREAD page=%u %s flush=%u trim=%u free=%u\n", (unsigned)p, page_names[p], (unsigned)pio.flush, (unsigned)pio.trim, (unsigned)free_memory());
    uint8_t *b = pak_read(p, &n);
    pio.disc++;
    pio.disc_ms += cf2_now_ms() - t0;
    if (!b) return NULL;
    if (n_packed == cap_packed) {
        Packed *np = realloc(packed, sizeof(Packed) * (cap_packed ? cap_packed * 2 : 128));
        if (!np) { free(b); return NULL; }
        packed = np;
        cap_packed = cap_packed ? cap_packed * 2 : 128;
    }
    packed[n_packed++] = (Packed){p, b, n};
    packed_total += n;
    while (packed_total > PACKED_BUDGET && n_packed > 1) {
        pio.evict_kb += packed[0].n >> 10;
        packed_drop(0);
    }
    *size = n;
    return packed[n_packed - 1].b;
}

static void packed_trim(void) {
    while (n_packed && free_memory() < PACKED_FREE_FLOOR) {
        pio.trim++;
        pio.trim_kb += packed[0].n >> 10;
        packed_drop(0);
    }
}

static int packed_flush(void);
/* rt.c out-of-memory relief: the packed page cache is only a cache (pages are read again from the disc) */
size_t rt_low_memory_hook(void) {
    size_t t = packed_total;
    return packed_flush() ? (t ? t : 1) : 0;
}

static int packed_flush(void) {
    if (!n_packed) return 0;
    pio.flush++;
    pio.flush_kb += packed_total >> 10;
    while (n_packed) packed_drop(n_packed - 1);
    return 1;
}

#ifdef CF2_HOST
/* LZ4 block decoder (FlashStage.unpack) */
static int lz4_unpack(const uint8_t *ip, uint32_t len, uint8_t *dst, uint32_t dsize) {
    const uint8_t *iend = ip + len;
    uint8_t *op = dst, *oend = dst + dsize;
    while (ip < iend) {
        unsigned tok = *ip++;
        size_t n = tok >> 4;
        if (n == 15) { unsigned b; do { if (ip >= iend) return -1; b = *ip++; n += b; } while (b == 255); }
        if ((size_t)(iend - ip) < n || (size_t)(oend - op) < n) return -1;
        memcpy(op, ip, n);
        op += n; ip += n;
        if (ip >= iend) break;
        if (iend - ip < 2) return -1;
        size_t mo = ip[0] | ((size_t)ip[1] << 8);
        ip += 2;
        size_t m = tok & 15;
        if (m == 15) { unsigned b; do { if (ip >= iend) return -1; b = *ip++; m += b; } while (b == 255); }
        m += 4;
        if (!mo || mo > (size_t)(op - dst) || (size_t)(oend - op) < m) return -1;
        const uint8_t *mp = op - mo;
        if (mo == 1) { memset(op, op[-1], m); op += m; continue; }
        if (mo >= 8) for (; m >= 8; m -= 8, op += 8, mp += 8) memcpy(op, mp, 8);
        while (m--) *op++ = *mp++;
    }
    return (int)(op - dst);
}

/* imageFromPacked; 0 read failure, -1 memory failure */
static int image_from_packed(uint32_t p, AthenaImage **out) {
    uint32_t n;
    const uint8_t *b = packed_read(p, &n);
    if (!b) return 0;
    const uint32_t *h = (const uint32_t *)b;
    uint32_t w = h[1] & 0xffff, ht = h[1] >> 16, bpp = h[2] & 255, raw = h[3], clut = h[4], pk = h[5];
    if (24 + clut + pk > n) return 0;
    uint8_t *px = raw == PAGE_BYTES ? slot_alloc() : memalign(128, (raw + 15) & ~15u);
    uint8_t *cl = memalign(128, (clut + 15) & ~15u);
    if (!px || !cl) {
        if (px) px_free(px);
        free(cl);
        return -1;
    }
    uint32_t t1 = cf2_now_ms();
    int got = lz4_unpack(b + 24 + clut, pk, px, raw);
    pio.unpack_ms += cf2_now_ms() - t1;
    if (got != (int)raw) { px_free(px); free(cl); return 0; }
    memcpy(cl, b + 24, clut);
    AthenaImage *im = image_from(w, ht, (int)bpp, px, cl, clut);
    if (!im) return -1;
    *out = im;
    return 1;
}
#else
/* imageFromPacked; 0 read failure, -1 memory failure (pool full / no heap block: the caller evicts and retries) */
static int image_from_packed(uint32_t page, AthenaImage **out) {
    uint32_t size;
    const void *data = packed_read(page, &size);
    if (!data) return 0;
    uint32_t start = cf2_now_ms();
    AthenaPackedPage info;
    AthenaPageResult result = athena_packed_page_parse(data, size, &info);
    if (result == ATHENA_PAGE_OK)
        result = info.pixel_bytes == PAGE_BYTES ? athena_image_pool_decode_page(page_pool, data, size, out)
                                                : athena_image_decode_page(data, size, out);
    pio.unpack_ms += cf2_now_ms() - start;
    if (result != ATHENA_PAGE_OK) return result == ATHENA_PAGE_MEMORY ? -1 : 0;
    (*out)->surface->Filter = GS_FILTER_LINEAR;
    return 1;
}
#endif

static void drop_page(uint32_t p) {
    fs_page_img[p] = NULL;
    image_free(images[p]);
    images[p] = NULL;
    pages_loaded--;
}

static AthenaImage *page_later(uint32_t p, const char *why) {
    uint32_t wait = page_backoff[p] ? page_backoff[p] * 2 : 8;
    if (wait > 240) wait = 240;
    page_backoff[p] = wait;
    page_retry[p] = render_frame + wait;
    if (page_fails++ < 20) cf2_tour_log("CF2_PAGEFAIL %s %s retry+%u\n", page_names[p], why, (unsigned)wait);
    return NULL;
}

static AthenaImage *load_page(uint32_t p, const uint8_t *keep) {
    int flushed = 0;
    for (;;) {
        AthenaImage *im = NULL;
        int r = image_from_packed(p, &im);
        if (r > 0) { page_backoff[p] = 0; return im; }
        if (r == 0) return page_later(p, "io");
        int victim = -1;
        for (uint32_t q = 0; q < n_pages; q++)
            if (images[q] && !keep[q] && (victim < 0 || page_last[q] < page_last[victim])) victim = (int)q;
        if (victim < 0) {
            if (!flushed && packed_flush()) { flushed = 1; continue; }
            return page_later(p, "mem");
        }
        pio.fail++;
        drop_page((uint32_t)victim);
        uint32_t m = page_max < pages_loaded ? page_max : pages_loaded;
        page_max = m > PAGE_CAP ? m : PAGE_CAP;
        page_fail_frame = render_frame;
    }
}

/* ---------- match sets (assets/matchset.json) ---------- */
static V match_sets;
static int match_sets_read;
static int32_t game_frame = -2;
static uint32_t warmed_at[64];
static Str *warmed_name[64];
static int n_warmed;
int js_json_parse(const char *s, size_t n, V *out);
__attribute__((weak)) int audio_warm_sounds(V sids, int extra) { (void)sids; (void)extra; return 0; }
void audio_warm_music(const char *set_name);
int audio_warm_music_track(const char *set_name, int index);
int audio_warm_music_step(const char *set_name, int index, uint32_t deadline);
void audio_warm_music_reset(void);

/* A level's warm (its match set: packed pages, sounds into SPU2/EE RAM, the music's prefetch) runs in steps of a few
   ms per frame: in one go it froze the screen ~0.55 s in PCSX2 (seconds from the console's disc/HDD) right while
   the players spawned. It starts on the screens between level select and the match (controls), from
   _root.levelID, so it is mostly done before the match starts; a match entered another way starts it there. */
static struct { Str *g; int stage; int32_t *want; uint32_t nw, i; uint32_t t0, ms; int pages, sounds, music; } wq;
static V wq_set = UNDEF;
static int level_select_frame = -2;

__attribute__((weak)) void audio_warm_begin(V sids, int extra) { (void)sids; (void)extra; }
__attribute__((weak)) int audio_warm_waiting(void) { return 0; }
__attribute__((weak)) int audio_warm_continue(uint32_t deadline, int *done) { (void)deadline; *done = 1; return 0; }

static void read_match_sets(void) {
    if (match_sets_read) return;
    match_sets_read = 1;
    char path[256];
    snprintf(path, sizeof path, "%smatchset.json", base_dir);
    size_t len;
    char *t = (char *)cf2_read_file(path, &len);
    if (!t || !js_json_parse(t, len, &match_sets)) match_sets = vobj(rt_obj_new(rt_object_proto));
    free(t);
    rt_root(&match_sets);
    rt_root(&wq_set);
}

static int label_frame(const char *name) {
    V labels = vobj(sprite_labels(CL(player.root)->sp));
    V f = rt_get(labels, rt_atomz(name));
    return f.tag == V_INT ? f.i : -1;
}

/* queue the warm of group g (no-op when it ran recently or is running) */
static void warm_start(Str *g) {
    if (wq.g == g) return;
    if (rt_get(match_sets, g).tag != V_OBJ) return;
    int w = -1;
    for (int i = 0; i < n_warmed; i++) if (warmed_name[i] == g) w = i;
    if (w >= 0 && render_frame - warmed_at[w] < 1800) return;
    if (w < 0 && n_warmed < 64) { w = n_warmed++; warmed_name[w] = g; }
    if (w >= 0) warmed_at[w] = render_frame;
    audio_warm_music_reset();
    free(wq.want);
    memset(&wq, 0, sizeof wq);
    wq.g = g;
    wq_set = rt_get(match_sets, g);
    wq.t0 = cf2_now_ms();
    /* the level art its matches draw, in pack order (everything else is resident since boot): its own group, the
       shared one (lv08, the backdrop frames) and the other levels' pages the match set recorded. A shared page read
       when first drawn was a ~120 ms frame from disc. A page already decoded (level select thumbnail) is wanted too:
       its image can be dropped during the match. */
    wq.want = malloc(sizeof(int32_t) * (n_pages ? n_pages : 1));
    uint8_t *mark = calloc(n_pages ? n_pages : 1, 1);
    V list = rt_get(wq_set, rt_atomz("pages"));
    if (mark && list.tag == V_OBJ) {
        for (uint32_t i = 0; i < list.o->len; i++) {
            V name = list.o->elems[i];
            if (name.tag != V_STR || strncmp(name.s->s, "lv", 2)) continue;
            for (uint32_t p = 0; p < n_pages; p++) if (!strcmp(page_names[p], name.s->s)) { mark[p] = 1; break; }
        }
    }
    for (uint32_t p = 0; wq.want && p < n_pages; p++)
        if (((mark && mark[p]) || !strncmp(page_names[p], "lv08_", 5) ||
                           (!strncmp(page_names[p], g->s, g->len) && page_names[p][g->len] == '_')))
            wq.want[wq.nw++] = (int32_t)p;
    free(mark);
}

/* runs the queued warm until the deadline */
extern int fs_dbg;
static void warm_step(uint32_t budget_ms) {
    if (!wq.g || (fs_dbg & 256)) return;   /* r6 bench: tour `dbg 256` skips the whole warm */
    uint32_t t = cf2_now_ms(), deadline = t + budget_ms;
    int done;
    while ((int32_t)(cf2_now_ms() - deadline) < 0) {
        if (wq.music >= 0) {
            /* the level's music first (intro track, then its loop): needed at the very start of the match; read a
               chunk at a time within the frame's budget */
            if (wq.music > 1) wq.music = -1;
            else if (!audio_warm_music_step(wq.g->s, wq.music, deadline)) wq.music++;
        } else if (wq.stage == 0) {
            if (wq.i >= wq.nw || free_memory() < PACKED_FREE_FLOOR + 1048576) { wq.stage = 1; continue; }
            uint32_t p = (uint32_t)wq.want[wq.i++], sz;
            if (!ram_ptr[p] && packed_find(p) < 0 && packed_read(p, &sz)) wq.pages++;
        } else if (wq.stage == 1) {
            audio_warm_begin(rt_get(wq_set, rt_atomz("sfx")), 0);
            wq.stage = 2;
        } else if (wq.stage == 2) {
            wq.sounds += audio_warm_continue(deadline, &done);
            if (done) wq.stage = 3;
            else if (audio_warm_waiting()) break;   /* the reads run on the job pool: nothing to do until one finishes */
        } else if (wq.stage == 3) {
            V extra = rt_get(wq_set, rt_atomz("extra"));
            if (extra.tag != V_OBJ) { wq.stage = 5; continue; }
            audio_warm_begin(extra, 1);
            wq.stage = 4;
        } else if (wq.stage == 4) {
            wq.sounds += audio_warm_continue(deadline, &done);
            if (done) wq.stage = 5;
            else if (audio_warm_waiting()) break;
        } else {
            cf2_tour_log("CF2_WARM %s pages=%d sfx=%d ms=%u packedKB=%u free=%u\n", wq.g->s, wq.pages, wq.sounds, (unsigned)(wq.ms + cf2_now_ms() - t),
                   (unsigned)(packed_total >> 10), (unsigned)free_memory());
            free(wq.want);
            memset(&wq, 0, sizeof wq);
            wq_set = UNDEF;
            return;
        }
    }
    wq.ms += cf2_now_ms() - t;
}

/* the level picked at level select; its music/sfx/pages are read in one blocking loading step at match start: any
   disc read inside a drawn frame costs ~25-30 ms on the console (r7/r8), the whole 30 fps frame */
static Str *pending_warm;
static int match_loaded;   /* this match already had its loading step */
__attribute__((weak)) void audio_process(void) {}

__attribute__((weak)) float audio_warm_music_fraction(void) { return 0; }
__attribute__((weak)) float audio_warm_sfx_fraction(void) { return 0; }
extern unsigned cf2_warm_flags;
__attribute__((weak)) void cf2_loading_progress(float f) { (void)f; }

/* Loading bar: the level's music 40% (two tracks), the pages 20%, the sounds 40%. */
static float warm_fraction(void) {
    if (!wq.g) return 1.0f;
    if (wq.music >= 0) return 0.2f * (float)wq.music + 0.2f * audio_warm_music_fraction();
    if (wq.stage == 0) return 0.4f + 0.2f * (wq.nw ? (float)wq.i / (float)wq.nw : 1.0f);
    if (wq.stage <= 2) return 0.6f + 0.25f * audio_warm_sfx_fraction();
    return wq.stage < 5 ? 0.85f + 0.15f * audio_warm_sfx_fraction() : 1.0f;
}

static void warm_block(void) {
    uint32_t t0 = cf2_now_ms(), drawn = 0;
    match_loaded = 1;
    cf2_tour_log("CF2_LOADING begin %s\n", wq.g->s);
    if (!(cf2_warm_flags & 2)) cf2_loading_progress(0.0f);
    while (wq.g && cf2_now_ms() - t0 < 30000) {
        warm_step(120);
        audio_process();
        if (audio_warm_waiting()) usleep(1000);
        /* each draw is two flips: not more than four a second */
        if (wq.g && cf2_now_ms() - drawn >= 250) {
            float f = warm_fraction();
            cf2_tour_log("CF2_LOADING bar=%.2f stage=%d music=%d t=%u\n", f, wq.stage, wq.music, (unsigned)(cf2_now_ms() - t0));
            if (!(cf2_warm_flags & 2)) cf2_loading_progress(f);
            drawn = cf2_now_ms();
        }
    }
    if (wq.g) { free(wq.want); memset(&wq, 0, sizeof wq); wq_set = UNDEF; audio_warm_music_reset(); }
    cf2_tour_log("CF2_LOADING end ms=%u\n", (unsigned)(cf2_now_ms() - t0));
}

/* before the match: the level picked at level select (controls screen) */
static void warm_ahead(void) {
    read_match_sets();
    if (game_frame == -2) game_frame = label_frame("game");
    if (level_select_frame == -2) level_select_frame = label_frame("level select");
    int fr = CL(player.root)->fr;
    if (level_select_frame < 0 || fr < level_select_frame || fr >= game_frame) return;
    V id = rt_get(vobj(player.root), rt_atomz("levelID"));
    if (id.tag != V_INT || id.i < 1 || id.i > 99) return;
    char g[8];
    snprintf(g, sizeof g, "lv%02d", (int)id.i);
    pending_warm = rt_atom(g, strlen(g));   /* loaded as one loading step when the match starts (warm_block) */
}

static void warm_match(const uint8_t *missing) {
    read_match_sets();
    if (game_frame == -2) game_frame = label_frame("game");
    /* never a second warm during play: it read sounds for seconds while the match ran */
    if (CL(player.root)->fr != game_frame || match_loaded) return;
    /* groups of the missing pages ("lv03_12" -> "lv03") that have a set */
    Str *gs[16], *best = NULL;
    int cnt[16], ng = 0, bc = 0;
    for (uint32_t p = 0; p < n_pages; p++) {
        if (!missing[p]) continue;
        const char *name = page_names[p], *us = strrchr(name, '_');
        if (!us) continue;
        Str *g = rt_atom(name, (size_t)(us - name));
        /* lv08 pages show in other levels' matches too: they do not name the level */
        if (!strcmp(g->s, "lv08") || rt_get(match_sets, g).tag != V_OBJ) continue;
        int i;
        for (i = 0; i < ng && gs[i] != g; i++) {}
        if (i == ng) { if (ng == 16) continue; gs[ng] = g; cnt[ng++] = 0; }
        if (++cnt[i] > bc) { bc = cnt[i]; best = g; }
    }
    if (!best) return;
    warm_start(best);
    /* a match entered without the level select (survival) loads here, before its first frame: left to the per-frame
       warm, its music and sounds were read during play (r16 console: 8-27 fps for 20 s) */
    if (wq.g && !match_loaded) warm_block();
}

__attribute__((weak)) void audio_disk_quiet(void) {}
__attribute__((weak)) void audio_warm_music(const char *set_name) { (void)set_name; }
__attribute__((weak)) int audio_warm_music_track(const char *set_name, int index) { (void)set_name; (void)index; return 0; }
__attribute__((weak)) int audio_warm_music_step(const char *set_name, int index, uint32_t deadline) { (void)set_name; (void)index; (void)deadline; return 0; }
__attribute__((weak)) void audio_warm_music_reset(void) {}

static uint8_t keep_buf[FS_MAX_PAGES];

static int ensure_pages(void) {
    int any = 0;
    for (uint32_t p = 0; p < n_pages; p++) if (page_missing[p]) { any = 1; break; }
    if (!any) return 0;
    audio_disk_quiet();
    warm_match(page_missing);
    for (uint32_t p = 0; p < n_pages; p++) keep_buf[p] = page_used[p] | page_missing[p];
    int loaded = 0;
    for (uint32_t p = 0; p < n_pages; p++) {
        if (!page_missing[p] || images[p] || page_retry[p] > render_frame) continue;
        AthenaImage *im = load_page(p, keep_buf);
        if (!im) continue;
        images[p] = im;
        pages_loaded++;
        page_last[p] = render_frame;
        fs_page_img[p] = im;
        page_loads++;
        pio.load++;
        loaded++;
    }
    return loaded;
}

static void cap_pages(void) {
    uint32_t loaded = pages_loaded;
    if (loaded <= PAGE_CAP) {
        if (packed_total && (render_frame & 7) == 0 && free_memory() < PACKED_FREE_FLOOR) packed_trim();
        return;
    }
    uint32_t fr = free_memory();
    if (loaded <= page_max) {
        if (fr < PACKED_FREE_FLOOR && packed_total) packed_trim();
        return;
    }
    uint32_t order[FS_MAX_PAGES], no = 0;
    for (uint32_t p = 0; p < n_pages; p++) if (images[p] && !page_used[p]) order[no++] = p;
    for (uint32_t i = 1; i < no; i++)
        for (uint32_t j = i; j > 0 && page_last[order[j - 1]] > page_last[order[j]]; j--) { uint32_t t = order[j]; order[j] = order[j - 1]; order[j - 1] = t; }
    for (uint32_t i = 0; i < no && loaded > PAGE_CAP && loaded > page_max; i++, loaded--) {
        drop_page(order[i]);
        fr = free_memory();
    }
    if (fr < PACKED_FREE_FLOOR && packed_total) packed_trim();
}

int evict_pages(uint32_t idle) {
    int n = 0;
    for (uint32_t p = 0; p < n_pages; p++)
        if (images[p] && render_frame - page_last[p] > idle) { drop_page(p); n++; }
    return n;
}

uint32_t render_stage(void (*clear)(void)) {
    render_frame++;
    warm_ahead();
    if (game_frame >= 0 && CL(player.root)->fr < game_frame) match_loaded = 0;
    if (pending_warm && !(fs_dbg & 256) && game_frame >= 0 && CL(player.root)->fr >= game_frame) {
        Str *g = pending_warm;
        pending_warm = NULL;
        warm_start(g);
        if (wq.g) warm_block();
    }
    warm_step(8);
    fs_mat m = {view_m[0], view_m[1], view_m[2], view_m[3], view_m[4], view_m[5]};
    uint32_t root = (uint32_t)CL(player.root)->n;
    uint32_t quads = fs_core_render(root, &m);
    if (ensure_pages()) {
        if (clear) clear();
        quads = fs_core_render(root, &m);
    }
    for (uint32_t p = 0; p < n_pages; p++) if (page_used[p]) page_last[p] = render_frame;
    if ((render_frame & 15) == 0 && free_memory() < PAGE_FREE_FLOOR + 1048576) evict_pages(PAGE_IDLE);
    if (page_max < PAGE_MAX && render_frame - page_fail_frame > 300 && (render_frame & 63) == 0) page_max++;
    cap_pages();
    return quads;
}

uint32_t page_load_count(void) { return page_loads; }
void page_stats(uint32_t *used, uint32_t *miss, uint32_t *slots, uint32_t *retry) {
    *used = *miss = *slots = *retry = 0;
    for (uint32_t p = 0; p < n_pages; p++) {
        *used += page_used[p] != 0;
        *miss += page_missing[p] != 0;
        *retry += page_retry[p] > render_frame;
    }
#ifdef CF2_HOST
    for (int i = 0; i < PAGE_SLOTS; i++) *slots += slot_used[i];
#else
    AthenaImagePoolStats pool;
    athena_image_pool_stats(page_pool, &pool);
    *slots = pool.used;
#endif
}
uint32_t packed_kb(void) { return packed_total >> 10; }
uint32_t page_fail_count(void) { return page_fails; }
uint32_t pages_resident(void) { return pages_loaded; }

/* pages.txt: one page name per line (lib.pages) */
int pages_init(const char *base, void (*progress)(float)) {
    base_dir = base;
#ifndef CF2_HOST
    page_pool = athena_image_pool_create(PAGE_SLOTS, PAGE_BYTES);
    if (!page_pool) return 0;
#endif
    char path[256];
    snprintf(path, sizeof path, "%spages.txt", base);
    size_t len;
    char *t = (char *)cf2_read_file(path, &len);
    if (!t) return 0;
    uint32_t cap = 1;
    for (size_t i = 0; i < len; i++) if (t[i] == '\n') cap++;
    page_names = calloc(cap, sizeof(char *));
    char *line = t;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || t[i] == '\n') {
            size_t n = (size_t)(t + i - line);
            if (n && line[n - 1] == '\r') n--;
            char *s = malloc(n + 1);
            memcpy(s, line, n);
            s[n] = 0;
            page_names[n_pages++] = s;
            line = t + i + 1;
        }
    }
    free(t);
    if (n_pages > FS_MAX_PAGES) n_pages = FS_MAX_PAGES;
    pak_load(progress);
    return 1;
}

int page_is_level(int p) {
    return p >= 0 && (uint32_t)p < n_pages && page_names[p][0] == 'l' && page_names[p][1] == 'v';
}

/* GS bench (tour "dbg"): the group of an atlas page as a bit, 1 menu 2 export 4 font 8 player 16 anything else */
int page_dbg_group(int p) {
    if (p < 0 || (uint32_t)p >= n_pages) return 16;
    const char *n = page_names[p];
    if (!strncmp(n, "menu", 4)) return 1;
    if (!strncmp(n, "export", 6)) return 2;
    if (!strncmp(n, "font", 4)) return 4;
    if (!strncmp(n, "player", 6)) return 8;
    return 16;
}

extern float page_texels[], page_screen[];
/* diagnostics: the pages drawn by the last frame, by group (name up to the last '_') */
void pages_used_dump(const char *tag) {
    char groups[64][24];
    int counts[64], ng = 0, total = 0;
    for (uint32_t p = 0; p < n_pages; p++) {
        if (!page_used[p]) continue;
        total++;
        char g[24];
        snprintf(g, sizeof g, "%s", page_names[p]);
        char *u = strrchr(g, '_');
        if (u) *u = 0;
        int i;
        for (i = 0; i < ng && strcmp(groups[i], g); i++) {}
        if (i == ng && ng < 64) { strcpy(groups[ng], g); counts[ng++] = 0; }
        if (i < 64) counts[i]++;
    }
    {
        float tot = 0; int small = 0;
        for (uint32_t p = 0; p < n_pages; p++) if (page_used[p]) { tot += page_texels[p]; small += page_texels[p] < 65536 * 0.25f; }
        printf("CF2_PAGECOVER %s usedTexels=%.0fK pageTexels=%uK smallUse(<25%%)=%d\n", tag, tot / 1024, total * 64, small);
    }
    {
        /* per group: texels drawn vs screen pixels they cover (scale of use; < 1: rasterized bigger than shown) */
        for (int pass = 0; pass < 1; pass++) {
            char gl[16][24]; float tx[16], sc[16]; int ng2 = 0;
            for (uint32_t p = 0; p < n_pages; p++) {
                if (!page_used[p]) continue;
                char g[24]; snprintf(g, sizeof g, "%s", page_names[p]); char *u = strrchr(g, '_'); if (u) *u = 0;
                int i; for (i = 0; i < ng2 && strcmp(gl[i], g); i++) {}
                if (i == ng2) { if (ng2 == 16) continue; strcpy(gl[ng2], g); tx[ng2] = sc[ng2] = 0; ng2++; }
                tx[i] += page_texels[p]; sc[i] += page_screen[p];
            }
            printf("CF2_PAGESCALE %s:", tag);
            for (int i = 0; i < ng2; i++) printf(" %s=%.0fK/%.0fK", gl[i], tx[i] / 1024, sc[i] / 1024);
            printf("\n");
        }
    }
#ifdef CF2_HOST
    {
        extern float char_screen[8192];
        float cp[8192]; memcpy(cp, char_screen, sizeof cp);
        printf("CF2_CHARAREA %s:", tag);
        for (int r = 0; r < 14; r++) {
            int bi = 0; for (int c = 1; c < 8192; c++) if (cp[c] > cp[bi]) bi = c;
            if (cp[bi] <= 0) break;
            printf(" %d=%.0fK", bi, cp[bi] / 1024); cp[bi] = 0;
        }
        printf("\n");
    }
#endif
    printf("CF2_PAGESUSED %s total=%d:", tag, total);
    for (int i = 0; i < ng; i++) printf(" %s=%d", groups[i], counts[i]);
    printf("\n");
}
