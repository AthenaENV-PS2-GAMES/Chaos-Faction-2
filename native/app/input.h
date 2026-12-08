/* Buttons, keyboard and mouse dispatch of the native runtime (game/flash.js "input dispatch"). */
#ifndef CF2_INPUT_H
#define CF2_INPUT_H
#include "clip.h"

extern uint8_t key_state[256];
extern int last_key, last_ascii;
extern V key_listeners, mouse_listeners;

void input_init(void);
void init_buttons(void);
void set_button_state(Obj *o, int state);
Obj *button_at(float x, float y);
void button_event(Obj *o, const char *name);
void key_down(int code, int ascii);
void key_up(int code);
void mouse_move(float x, float y);
Obj *update_hover(void);
int mouse_targets(Obj ***list, float **boxes);
int focus_update(int dx, int dy, float box[4]);
int focus_back(float box[4]);
int focus_cid(int cid, float box[4]);
void focus_set_at(float x, float y);
void mouse_down(void);
void mouse_up(void);
#endif
