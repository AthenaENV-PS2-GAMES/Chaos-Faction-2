/* Memory card backend of save.c (game/save.js): mc0:/BREW-00004-CF2/<name>.json, written atomically on a worker job.
   The directory name contains the disc serial (BREW-00004) so PCSX2/AetherSX2/NetherSX2 Folder Memory Cards include it
   under per-game filtering. Legacy saves under /CHAOSFAC2 are still read for migration.
   The first write also creates the directory and its icon (assets/save/icon.ico, icon.sys). */
#ifndef CF2_HOST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../modules/memcard/include/athena/memcard.h"
#include "clip.h"

#define DIR "/BREW-00004-CF2"
#define LEGACY_DIR "/CHAOSFAC2"
#define ICON "icon.ico"
#define LEGACY_ICON_BYTES 33688u

static AthenaMemcardJob *job;
static int active_port = -1;
static int format_tried[ATHENA_MEMCARD_PORTS];

int save_hw_connected(void) {
    if (athena_memcard_prepare() != ATHENA_MEMCARD_OK) return 0;
    for (int p = 0; p < ATHENA_MEMCARD_PORTS; p++) {
        AthenaMemcardInfo info;
        if (athena_memcard_get_info(p, &info) == ATHENA_MEMCARD_OK &&
            info.type == ATHENA_MEMCARD_TYPE_PS2 && info.formatted) {
            active_port = p;
            return 1;
        }
    }
    for (int p = 0; p < ATHENA_MEMCARD_PORTS; p++) {
        if (format_tried[p]) continue;
        AthenaMemcardInfo info;
        if (athena_memcard_get_info(p, &info) == ATHENA_MEMCARD_OK &&
            info.type == ATHENA_MEMCARD_TYPE_PS2 && !info.formatted) {
            format_tried[p] = 1;
            printf("CF2_SAVE formatting mc%d:\n", p);
            int r = athena_memcard_format(p);
            if (r == ATHENA_MEMCARD_OK) {
                active_port = p;
                printf("CF2_SAVE formatted mc%d:\n", p);
                return 1;
            }
            printf("CF2_SAVE format mc%d: failed %s\n", p, athena_memcard_error_code(r));
        }
    }
    active_port = -1;
    return 0;
}

static char *read_from_dir(int port, const char *dir, const char *name, size_t *len) {
    char path[128];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    AthenaMemcardEntry e;
    if (athena_memcard_stat(port, path, &e) != ATHENA_MEMCARD_OK) return NULL;
    void *data = NULL;
    size_t size = 0;
    int r = athena_memcard_read_file(port, path, &data, &size, NULL, NULL);
    if (r != ATHENA_MEMCARD_OK) {
        printf("CF2_SAVE load mc%d:%s %s\n", port, path, athena_memcard_error_code(r));
        free(data);
        return NULL;
    }
    char *text = realloc(data, size + 1);
    if (!text) { free(data); return NULL; }
    text[size] = 0;
    *len = size;
    return text;
}

char *save_hw_read(const char *name, size_t *len) {
    int port = active_port >= 0 ? active_port : 0;
    char *text = read_from_dir(port, DIR, name, len);
    if (text) return text;
    return read_from_dir(port, LEGACY_DIR, name, len);
}

static void ensure_dir(int port) {
    AthenaMemcardEntry e;
    if (athena_memcard_stat(port, DIR, &e) != ATHENA_MEMCARD_OK) athena_memcard_mkdir(port, DIR, false);
    AthenaMemcardWriteOptions o = { .create_dirs = true, .atomic = true };
    /* The r19 tile can be replaced at the same path, keeping the existing icon.sys and save data. */
    if (athena_memcard_stat(port, DIR "/" ICON, &e) != ATHENA_MEMCARD_OK || e.size == LEGACY_ICON_BYTES) {
        size_t n;
        uint8_t *ico = cf2_read_file("assets/save/" ICON, &n);
        if (!ico) return;
        int result = athena_memcard_write_file(port, DIR "/" ICON, ico, n, &o);
        free(ico);
        if (result < 0) return;
    }
    if (athena_memcard_stat(port, DIR "/icon.sys", &e) == ATHENA_MEMCARD_OK) return;
    AthenaMemcardIconSys sys;
    athena_memcard_icon_sys_defaults(&sys);
    sys.title = "Chaos Faction 2";
    sys.icon = ICON;
    uint8_t out[ATHENA_MEMCARD_ICON_SYS_SIZE];
    if (athena_memcard_build_icon_sys(&sys, out) == ATHENA_MEMCARD_OK) athena_memcard_write_file(port, DIR "/icon.sys", out, sizeof out, &o);
}

int save_hw_write_async(const char *name, const char *json, size_t len) {
    if (job) return 0;
    int port = active_port >= 0 ? active_port : 0;
    ensure_dir(port);
    char path[128];
    snprintf(path, sizeof path, DIR "/%s", name);
    AthenaMemcardWriteOptions o = {0};
    o.create_dirs = true;
    o.atomic = true;
    job = athena_memcard_job_write(port, path, json, len, &o);
    return job != NULL;
}

int save_hw_poll(void) {
    if (!job) return 1;
    AthenaMemcardJobStatus st;
    athena_memcard_job_status(job, &st);
    if (st.state == ATHENA_MEMCARD_JOB_RUNNING) return 0;
    athena_memcard_job_destroy(job);
    job = NULL;
    if (st.state != ATHENA_MEMCARD_JOB_DONE) {
        printf("CF2_SAVE job failed mc%d: %s\n", active_port, athena_memcard_error_code(st.result));
        return -1;
    }
    return 1;
}
#endif
