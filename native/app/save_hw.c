/* Memory card backend of save.c (game/save.js): mc0:/CHAOSFAC2/<name>.json, written atomically on a worker job.
   The first write also creates the directory and its icon (assets/save/icon.ico, icon.sys). */
#ifndef CF2_HOST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../modules/memcard/include/athena/memcard.h"
#include "clip.h"

#define DIR "/CHAOSFAC2"
#define ICON "icon.ico"
#define LEGACY_ICON_BYTES 33688u

static AthenaMemcardJob *job;
static int prepared;

int save_hw_connected(void) {
    if (!prepared) prepared = athena_memcard_prepare() == ATHENA_MEMCARD_OK ? 1 : -1;
    if (prepared < 0) return 0;
    AthenaMemcardInfo info;
    return athena_memcard_get_info(0, &info) == ATHENA_MEMCARD_OK && info.type == ATHENA_MEMCARD_TYPE_PS2 && info.formatted;
}

char *save_hw_read(const char *name, size_t *len) {
    char path[128];
    snprintf(path, sizeof path, DIR "/%s", name);
    AthenaMemcardEntry e;
    if (athena_memcard_stat(0, path, &e) != ATHENA_MEMCARD_OK) return NULL;
    void *data = NULL;
    size_t size = 0;
    int r = athena_memcard_read_file(0, path, &data, &size, NULL, NULL);
    if (r != ATHENA_MEMCARD_OK) {
        printf("CF2_SAVE load %s %s\n", path, athena_memcard_error_code(r));
        free(data);
        return NULL;
    }
    char *text = realloc(data, size + 1);
    if (!text) { free(data); return NULL; }
    text[size] = 0;
    *len = size;
    return text;
}

static void ensure_dir(void) {
    AthenaMemcardEntry e;
    if (athena_memcard_stat(0, DIR, &e) != ATHENA_MEMCARD_OK) athena_memcard_mkdir(0, DIR, false);
    AthenaMemcardWriteOptions o = { .atomic = true };
    /* The r19 tile can be replaced at the same path, keeping the existing icon.sys and save data. */
    if (athena_memcard_stat(0, DIR "/" ICON, &e) != ATHENA_MEMCARD_OK || e.size == LEGACY_ICON_BYTES) {
        size_t n;
        uint8_t *ico = cf2_read_file("assets/save/" ICON, &n);
        if (!ico) return;
        int result = athena_memcard_write_file(0, DIR "/" ICON, ico, n, &o);
        free(ico);
        if (result < 0) return;
    }
    if (athena_memcard_stat(0, DIR "/icon.sys", &e) == ATHENA_MEMCARD_OK) return;
    AthenaMemcardIconSys sys;
    athena_memcard_icon_sys_defaults(&sys);
    sys.title = "Chaos Faction 2";
    sys.icon = ICON;
    uint8_t out[ATHENA_MEMCARD_ICON_SYS_SIZE];
    if (athena_memcard_build_icon_sys(&sys, out) == ATHENA_MEMCARD_OK) athena_memcard_write_file(0, DIR "/icon.sys", out, sizeof out, &o);
}

int save_hw_write_async(const char *name, const char *json, size_t len) {
    if (job) return 0;
    ensure_dir();
    char path[128];
    snprintf(path, sizeof path, DIR "/%s", name);
    AthenaMemcardWriteOptions o = {0};
    o.atomic = true;
    job = athena_memcard_job_write(0, path, json, len, &o);
    return job != NULL;
}

int save_hw_poll(void) {
    if (!job) return 1;
    AthenaMemcardJobStatus st;
    athena_memcard_job_status(job, &st);
    if (st.state == ATHENA_MEMCARD_JOB_RUNNING) return 0;
    athena_memcard_job_destroy(job);
    job = NULL;
    return st.state == ATHENA_MEMCARD_JOB_DONE ? 1 : -1;
}
#endif
