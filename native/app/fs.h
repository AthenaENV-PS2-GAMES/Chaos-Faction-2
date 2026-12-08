/* FlashStage core for the native app. On the host (tests, -DCF2_HOST -I tests/host -I native/flashstage/native) the
   same fs_core.c builds against stub graphics headers: geometry and hit tests are real, drawing is a no-op. */
#ifndef CF2_FS_H
#define CF2_FS_H
#ifdef CF2_HOST
#include "fs_core.h"
#else
#include "../modules/flashstage/native/fs_core.h"
#endif
#endif
