#ifndef AUDIO_H
#define AUDIO_H

#include <stdint.h>

int audio_init(void);
void audio_set_volume(int percent);
int audio_get_volume(void);
/* Play a complete RIFF/WAVE PCM buffer from a user virtual address.
 * The call returns after DMA playback completes or with a negative errno. */
int audio_play_wav(uint32_t user_buffer, uint32_t length);

#endif
