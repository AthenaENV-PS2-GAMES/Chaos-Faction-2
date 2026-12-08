/* SharedObject persistence (game/save.js): mc0:/CHAOSFAC2/<name>.json */
#ifndef CF2_SAVE_H
#define CF2_SAVE_H
#include "clip.h"

void save_load(V so);
void save_write(V so);
void save_update(void);
Str *json_stringify(V v);   /* JSON.stringify; NULL for undefined/functions */
#endif
