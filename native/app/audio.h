/* Flash sound semantics (game/audio.js): Sound objects, timeline sounds, transforms, onSoundComplete on the game
   clock. The SPU2/stream output sits behind audio_hw_* (audio_hw.c); without it the timing still runs. */
#ifndef CF2_AUDIO_H
#define CF2_AUDIO_H
#include "clip.h"

void audio_init(const char *base);
V audio_sound_duration(int sid);
void audio_sound_start(V snd, float offset_sec, float loops);
void audio_sound_stop(V snd, V id);
V audio_sound_position(V snd);
V audio_transform(V snd);          /* the {vol, pan} object of the Sound's target (or the global one) */
void audio_stop_all(void);
void audio_frame_sound(int32_t enc, Obj *clip);
void audio_update(void);
void audio_process(void);
void audio_preload_boot(void);
void audio_preload_flush(void (*progress)(float));
void audio_stats(char *out, size_t cap);
#endif
