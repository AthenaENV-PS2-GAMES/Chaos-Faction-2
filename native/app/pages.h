/* Atlas page cache and stage render (pages.c) */
#ifndef CF2_PAGES_H
#define CF2_PAGES_H
#include <stdint.h>

typedef struct {
    uint32_t load, hit, disc, disc_ms, unpack_ms, trim, trim_kb, flush, flush_kb, evict_kb, fail;
} PageIO;
extern PageIO pio;
extern const float view_m[6];

int page_is_level(int p);
int page_dbg_group(int p);
int pages_init(const char *base, void (*progress)(float));
uint32_t render_stage(void (*clear)(void));
int evict_pages(uint32_t idle);
uint32_t page_load_count(void);
uint32_t packed_kb(void);
uint32_t page_fail_count(void);
uint32_t pages_resident(void);
uint32_t cf2_now_ms(void);
#endif
