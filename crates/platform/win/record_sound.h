#pragma once
#include <stdint.h>

#define SOUND_RATE 48000
#define SOUND_COMPUTER 1u
#define SOUND_MICROPHONE 2u

typedef struct Sound Sound;

// Opens the wanted sounds and leaves the ones that opened in `flags`. NULL when none did.
Sound *sound_open(uint32_t *flags);
// Sets the moment, on the performance counter, that counts as sound frame 0.
void sound_start(Sound *s, int64_t start, int64_t freq);
// Collects what the devices have ready. Call at least every half second.
void sound_read(Sound *s);
// Next sound frame that sound_take hands out.
int64_t sound_position(const Sound *s);
// Mixes the next `n` stereo frames into `out`.
void sound_take(Sound *s, int16_t *out, uint32_t n);
void sound_close(Sound *s);
