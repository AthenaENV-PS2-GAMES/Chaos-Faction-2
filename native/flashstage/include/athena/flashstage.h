#ifndef ATHENA_FLASHSTAGE_H
#define ATHENA_FLASHSTAGE_H
#include <stdint.h>
/* Node record: 8 int32 words then 16 float words (96 bytes). */
#define FS_NODE_WORDS 24
enum { FS_PARENT, FS_FIRST, FS_NEXT, FS_KIND, FS_REF, FS_FLAGS, FS_CLIP, FS_DEPTH };
enum { FS_A = 8, FS_B, FS_C, FS_D, FS_TX, FS_TY, FS_MR, FS_MG, FS_MB, FS_MA, FS_AR, FS_AG, FS_AB, FS_AA, FS_RATIO, FS_EXTRA };
enum { FS_KIND_CLIP = 0, FS_KIND_SHAPE = 1, FS_KIND_MORPH = 2, FS_KIND_GLYPHS = 3, FS_KIND_RECT = 4 };
enum { FS_VISIBLE = 1, FS_ADD = 2, FS_MASK = 4, FS_HASCX = 8, FS_MASKED = 16, FS_HIDDEN_MASK = 32 };
int flashstage_native_version(void);
#endif
