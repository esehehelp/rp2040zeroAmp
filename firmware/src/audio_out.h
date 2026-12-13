// PT8211 output path: jitter buffer -> DMA -> PIO.
#ifndef AUDIO_OUT_H_
#define AUDIO_OUT_H_

#include <stdbool.h>
#include <stdint.h>

#define AUDIO_SAMPLE_RATE 48000u

// Rate the DAC runs at, as a multiple of AUDIO_SAMPLE_RATE: 1 (no filter) or 4.
#ifndef AUDIO_OVERSAMPLE
#define AUDIO_OVERSAMPLE 4
#endif

// System clock: 153.6 MHz is an exact multiple of the 80 PIO clocks per frame
// at both 48 kHz and 192 kHz, and leaves time for the interpolation filter.
#define AUDIO_SYS_CLK_HZ 153600000u

// Power-on values of the DC offset and dither (see audio_out_set_dc_offset()).
// The offset must not sit on a code where many bits flip at once: 0x1555
// changes only its lowest bits when the dither moves it by one step, whereas
// e.g. 0x1000 would toggle 13 bits on every sample and add audible noise.
#define AUDIO_DEFAULT_DC_OFFSET 0x1555u
#define AUDIO_DEFAULT_DITHER true

// Fill level (see audio_out_level()) the USB feedback loop steers towards, in frames.
#define AUDIO_TARGET_LEVEL 168u
// Playback starts once this many frames are buffered.
#define AUDIO_PRIME_FRAMES 144u

typedef struct {
    uint32_t underruns; // buffer ran dry while the host was streaming
    uint32_t overruns;  // frames dropped because the buffer was full
    bool primed;        // currently playing from the buffer
    bool swapped;       // left/right exchanged on the way to the DAC
    uint8_t tone_channels;
    uint16_t dc_offset;
    bool dither;
    uint32_t isr_us_max; // longest DMA interrupt since audio_out_reset_isr_time()
} audio_out_stats_t;

#define AUDIO_TONE_LEFT 1u
#define AUDIO_TONE_RIGHT 2u

// Starts the PIO/DMA output. clk_sys must already run at AUDIO_SYS_CLK_HZ.
void audio_out_init(void);

// Queues stereo frames as received from USB: s16le left, s16le right.
// Main context only.
void audio_out_write(const uint32_t *frames, uint32_t count);

// Buffered frames: jitter buffer plus what is left of the DMA block being played.
uint32_t audio_out_level(void);

// Host opened (true) or closed (false) the stream. Opening drops stale data.
void audio_out_set_streaming(bool streaming);

// Linear gain per channel in Q15 (32768 = 0 dB, 0 = mute).
void audio_out_set_gain(uint32_t left_q15, uint32_t right_q15);

void audio_out_get_stats(audio_out_stats_t *stats);

void audio_out_reset_isr_time(void);

// Largest |sample| received from the host on each channel since the previous
// call (before volume). Main context only.
void audio_out_take_peaks(uint16_t *left, uint16_t *right);

// Diagnostics: replaces the audio with a 1 kHz sine on the given channels
// (AUDIO_TONE_LEFT | AUDIO_TONE_RIGHT, 0 = off) at amplitude_q15 of full scale.
// The host volume does not apply to it.
void audio_out_set_tone(uint8_t channels, uint32_t amplitude_q15);

// Adds a constant to every sample sent to the DAC (0..16384 LSB) and scales
// the signal down so that it still fits. The PT8211 is least linear where the
// code crosses zero (all bits flip); the offset moves quiet passages away from
// that point. The output is AC coupled, so the offset itself is not heard.
void audio_out_set_dc_offset(uint32_t offset);

// TPDF dither when the volume control requantises to 16 bits.
void audio_out_set_dither(bool enable);

// Diagnostics: sends the left samples to the DAC's right channel and vice versa.
void audio_out_set_swap(bool swap);

// Diagnostics: freezes (false) or resumes (true) BCK, WS and DIN. While frozen
// the PT8211 holds its last output value and incoming audio is dropped.
void audio_out_set_clocks(bool run);

#endif
