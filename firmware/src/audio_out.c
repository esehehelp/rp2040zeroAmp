#include "audio_out.h"

#include <math.h>
#include <string.h>

#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/sync.h"
#include "hardware/timer.h"
#include "pico/stdlib.h"

#include "fir_coeffs.h"
#include "pt8211.pio.h"

// Board wiring (rp2040zeroAmp schematic): GP0 = BCK, GP1 = WS, GP2 = DIN.
#define PIN_BCK 0
#define PIN_WS 1
#define PIN_DIN 2

// The PT8211 takes the left channel while WS is high. Build with this set to 0
// (or use audio_out_set_swap) if left and right come out swapped.
#ifndef PT8211_WS_HIGH_IS_LEFT
#define PT8211_WS_HIGH_IS_LEFT 1
#endif

#define AUDIO_PIO pio0
#define AUDIO_SM 0
#define PIO_CLOCKS_PER_FRAME 80u // see pt8211.pio

// The PT8211 has no digital filter. Fed at 48 kHz it leaves strong images just
// above the audio band and droops 2.6 dB at 20 kHz, so the stream is
// interpolated to AUDIO_OVERSAMPLE times the rate first (1 = off).
#if AUDIO_OVERSAMPLE == 1
#define TAPS 1
#define RING_BITS_EXTRA 0
static const int16_t coeffs[1][1] = {{1 << FIR_Q}};
#elif AUDIO_OVERSAMPLE == FIR_FACTOR && FIR_FACTOR == 4
#define TAPS FIR_TAPS
#define RING_BITS_EXTRA 2
#define coeffs fir_coeffs
#else
#error "AUDIO_OVERSAMPLE must be 1 or match tools/gen_fir.py (4)"
#endif

// Samples run through the filter with one fractional bit (17 bits), which
// keeps a branch of Q13 coefficients inside 32 bits.
#define SAMPLE_FRAC_BITS 1
#define OUT_SHIFT (FIR_Q + SAMPLE_FRAC_BITS)

// Two DMA channels play one half of dma_buf each and chain to each other.
// The read address of each channel wraps inside its own half (DMA ring mode),
// so a late interrupt repeats a block instead of reading past the buffer.
#define BLOCK_FRAMES 32u                               // input frames per half
#define BLOCK_WORDS (BLOCK_FRAMES * AUDIO_OVERSAMPLE)  // DAC frames per half
#define BLOCK_RING_BITS (7 + RING_BITS_EXTRA)          // log2(BLOCK_WORDS * 4)
static uint32_t dma_buf[2 * BLOCK_WORDS] __attribute__((aligned(2 * BLOCK_WORDS * 4)));
static int dma_ch[2];

// Jitter buffer: single writer (USB, main context), single reader (DMA IRQ).
#define RING_FRAMES 1024u
#define RING_MASK (RING_FRAMES - 1u)
static uint32_t ring[RING_FRAMES];
static volatile uint32_t ring_wr;
static volatile uint32_t ring_rd;

// Filter input per channel: TAPS - 1 samples of history, then the new block.
static int32_t filt_in[2][TAPS - 1 + BLOCK_FRAMES];

static volatile bool streaming;
static volatile bool primed;
static volatile uint32_t underruns;
static volatile uint32_t overruns;
static volatile uint32_t gain_q15[2] = {32768, 32768};
static volatile bool swap_channels = !PT8211_WS_HIGH_IS_LEFT;
static volatile uint32_t dc_offset = AUDIO_DEFAULT_DC_OFFSET;
static volatile bool dither = AUDIO_DEFAULT_DITHER;
static volatile uint32_t isr_us_max;
static uint32_t rng_state = 0x1234abcd;
static uint16_t peak[2];

// Test tone: one period of a 1 kHz sine at 48 kHz
#define TONE_PERIOD (AUDIO_SAMPLE_RATE / 1000u)
static int16_t tone_table[TONE_PERIOD];
static volatile uint8_t tone_channels;
static uint32_t tone_phase;

static inline uint32_t rng_next(void) {
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

// Rounds a filter accumulator to a 16-bit DAC code and adds the DC offset.
// With dither, a triangular value spanning +-1 LSB replaces plain rounding.
static inline uint32_t to_code(int32_t acc, bool dithered, int32_t offset) {
    if (dithered) {
        uint32_t r = rng_next();
        uint32_t mask = (1u << OUT_SHIFT) - 1u;
        acc += (int32_t)(r & mask) + (int32_t)((r >> 16) & mask) - (1 << (OUT_SHIFT - 1));
    } else {
        acc += 1 << (OUT_SHIFT - 1);
    }
    int32_t v = (acc >> OUT_SHIFT) + offset;
    if (v > 32767) {
        v = 32767;
    } else if (v < -32768) {
        v = -32768;
    }
    return (uint16_t)v;
}

static void __time_critical_func(fill_block)(uint32_t *dst) {
    int32_t *xl = &filt_in[0][TAPS - 1];
    int32_t *xr = &filt_in[1][TAPS - 1];

    uint32_t rd = ring_rd;
    uint32_t avail = ring_wr - rd;

    if (!primed && avail >= AUDIO_PRIME_FRAMES) {
        primed = true;
    }

    // 1. Take a block from the jitter buffer and apply the volume.
    int32_t offset = (int32_t)dc_offset;
    uint32_t n = 0;
    if (primed) {
        n = avail < BLOCK_FRAMES ? avail : BLOCK_FRAMES;
        // Leave room for the DC offset added at the end.
        uint32_t headroom = 32768u - (uint32_t)offset;
        int32_t gl = (int32_t)(gain_q15[0] * headroom >> 15);
        int32_t gr = (int32_t)(gain_q15[1] * headroom >> 15);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t frame = ring[(rd + i) & RING_MASK];
            xl[i] = ((int16_t)(frame & 0xffff) * gl) >> (15 - SAMPLE_FRAC_BITS);
            xr[i] = ((int16_t)(frame >> 16) * gr) >> (15 - SAMPLE_FRAC_BITS);
        }
        ring_rd = rd + n;

        if (n < BLOCK_FRAMES) {
            // Ran dry: play silence and wait for the buffer to refill.
            primed = false;
            if (streaming) {
                underruns++;
            }
        }
    }
    for (uint32_t i = n; i < BLOCK_FRAMES; i++) {
        xl[i] = 0;
        xr[i] = 0;
    }

    uint8_t tone = tone_channels;
    if (tone) {
        // The buffer is still drained above so that the USB side keeps running.
        for (uint32_t i = 0; i < BLOCK_FRAMES; i++) {
            int32_t s = tone_table[tone_phase] * (1 << SAMPLE_FRAC_BITS);
            tone_phase = (tone_phase + 1u) % TONE_PERIOD;
            xl[i] = (tone & AUDIO_TONE_LEFT) ? s : 0;
            xr[i] = (tone & AUDIO_TONE_RIGHT) ? s : 0;
        }
    }

    // 2. Interpolate, requantise and pack. The word sent while WS is high
    //    goes in the upper half.
    bool dith = dither;
    bool swap = swap_channels;
    for (uint32_t i = 0; i < BLOCK_FRAMES; i++) {
        const int32_t *pl = &xl[i];
        const int32_t *pr = &xr[i];
        for (uint32_t p = 0; p < AUDIO_OVERSAMPLE; p++) {
            const int16_t *c = coeffs[p];
            int32_t al = 0;
            int32_t ar = 0;
            for (int k = 0; k < TAPS; k++) {
                al += c[k] * pl[-k];
                ar += c[k] * pr[-k];
            }
            uint32_t l = to_code(al, dith, offset);
            uint32_t r = to_code(ar, dith, offset);
            *dst++ = swap ? (r << 16) | l : (l << 16) | r;
        }
    }

    // 3. Keep the tail as history for the next block.
#if TAPS > 1
    memmove(filt_in[0], &filt_in[0][BLOCK_FRAMES], (TAPS - 1) * sizeof(int32_t));
    memmove(filt_in[1], &filt_in[1][BLOCK_FRAMES], (TAPS - 1) * sizeof(int32_t));
#endif
}

static void __time_critical_func(dma_irq_handler)(void) {
    uint32_t t0 = time_us_32();
    for (int i = 0; i < 2; i++) {
        if (dma_irqn_get_channel_status(0, dma_ch[i])) {
            dma_irqn_acknowledge_channel(0, dma_ch[i]);
            // Channel i just finished its half; the other one is playing now.
            fill_block(&dma_buf[i * BLOCK_WORDS]);
        }
    }
    uint32_t dt = time_us_32() - t0;
    if (dt > isr_us_max) {
        isr_us_max = dt;
    }
}

void audio_out_init(void) {
    uint offset = pio_add_program(AUDIO_PIO, &pt8211_program);
    pio_sm_config c = pt8211_program_get_default_config(offset);

    pio_gpio_init(AUDIO_PIO, PIN_BCK);
    pio_gpio_init(AUDIO_PIO, PIN_WS);
    pio_gpio_init(AUDIO_PIO, PIN_DIN);
    pio_sm_set_consecutive_pindirs(AUDIO_PIO, AUDIO_SM, PIN_BCK, 3, true);

    sm_config_set_sideset_pins(&c, PIN_BCK);
    sm_config_set_out_pins(&c, PIN_DIN, 1);
    sm_config_set_out_shift(&c, false, true, 32);
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);

    uint32_t pio_hz = AUDIO_SAMPLE_RATE * AUDIO_OVERSAMPLE * PIO_CLOCKS_PER_FRAME;
    uint32_t sys_hz = clock_get_hz(clk_sys);
    uint32_t div_int = sys_hz / pio_hz;
    uint32_t div_frac = (uint32_t)(((uint64_t)(sys_hz % pio_hz) << 8) / pio_hz);
    sm_config_set_clkdiv_int_frac8(&c, div_int, (uint8_t)div_frac);

    pio_sm_init(AUDIO_PIO, AUDIO_SM, offset, &c);

    for (int i = 0; i < 2; i++) {
        dma_ch[i] = dma_claim_unused_channel(true);
    }
    for (int i = 0; i < 2; i++) {
        dma_channel_config d = dma_channel_get_default_config(dma_ch[i]);
        channel_config_set_transfer_data_size(&d, DMA_SIZE_32);
        channel_config_set_read_increment(&d, true);
        channel_config_set_write_increment(&d, false);
        channel_config_set_ring(&d, false, BLOCK_RING_BITS);
        channel_config_set_dreq(&d, pio_get_dreq(AUDIO_PIO, AUDIO_SM, true));
        channel_config_set_chain_to(&d, dma_ch[1 - i]);
        dma_channel_configure(dma_ch[i], &d, &AUDIO_PIO->txf[AUDIO_SM],
                              &dma_buf[i * BLOCK_WORDS], BLOCK_WORDS, false);
        dma_irqn_set_channel_enabled(0, dma_ch[i], true);
    }
    irq_set_exclusive_handler(DMA_IRQ_0, dma_irq_handler);
    irq_set_enabled(DMA_IRQ_0, true);

    dma_channel_start(dma_ch[0]);
    pio_sm_set_enabled(AUDIO_PIO, AUDIO_SM, true);
}

void audio_out_write(const uint32_t *frames, uint32_t count) {
    uint32_t wr = ring_wr;
    uint32_t space = RING_FRAMES - (wr - ring_rd);
    if (count > space) {
        overruns += count - space;
        count = space;
    }
    uint32_t pl = peak[0];
    uint32_t pr = peak[1];
    for (uint32_t i = 0; i < count; i++) {
        uint32_t frame = frames[i];
        ring[(wr + i) & RING_MASK] = frame;

        int32_t l = (int16_t)(frame & 0xffff);
        int32_t r = (int16_t)(frame >> 16);
        uint32_t al = (uint32_t)(l < 0 ? -l : l);
        uint32_t ar = (uint32_t)(r < 0 ? -r : r);
        if (al > pl) pl = al;
        if (ar > pr) pr = ar;
    }
    peak[0] = (uint16_t)(pl > 0xffff ? 0xffff : pl);
    peak[1] = (uint16_t)(pr > 0xffff ? 0xffff : pr);
    ring_wr = wr + count;
}

uint32_t audio_out_level(void) {
    uint32_t irq = save_and_disable_interrupts();
    uint32_t level = ring_wr - ring_rd;
    int playing = dma_channel_is_busy(dma_ch[0]) ? 0 : 1;
    level += dma_hw->ch[dma_ch[playing]].transfer_count / AUDIO_OVERSAMPLE;
    restore_interrupts(irq);
    return level;
}

void audio_out_set_streaming(bool on) {
    uint32_t irq = save_and_disable_interrupts();
    if (on) {
        ring_rd = ring_wr;
        primed = false;
    }
    streaming = on;
    restore_interrupts(irq);
}

void audio_out_set_gain(uint32_t left_q15, uint32_t right_q15) {
    gain_q15[0] = left_q15 > 32768 ? 32768 : left_q15;
    gain_q15[1] = right_q15 > 32768 ? 32768 : right_q15;
}

void audio_out_set_tone(uint8_t channels, uint32_t amplitude_q15) {
    tone_channels = 0;
    if (channels == 0) {
        return;
    }
    if (amplitude_q15 > 32767) {
        amplitude_q15 = 32767;
    }
    // The interrupt does not read the table while tone_channels is 0.
    for (uint32_t i = 0; i < TONE_PERIOD; i++) {
        tone_table[i] = (int16_t)lroundf((float)amplitude_q15 * sinf(2.0f * (float)M_PI * (float)i / (float)TONE_PERIOD));
    }
    tone_channels = channels & (AUDIO_TONE_LEFT | AUDIO_TONE_RIGHT);
}

void audio_out_set_dc_offset(uint32_t offset) {
    dc_offset = offset > 16384 ? 16384 : offset;
}

void audio_out_set_dither(bool enable) {
    dither = enable;
}

void audio_out_set_swap(bool swap) {
    swap_channels = swap;
}

void audio_out_set_clocks(bool run) {
    pio_sm_set_enabled(AUDIO_PIO, AUDIO_SM, run);
}

void audio_out_take_peaks(uint16_t *left, uint16_t *right) {
    *left = peak[0];
    *right = peak[1];
    peak[0] = 0;
    peak[1] = 0;
}

void audio_out_get_stats(audio_out_stats_t *stats) {
    stats->underruns = underruns;
    stats->overruns = overruns;
    stats->primed = primed;
    stats->swapped = swap_channels;
    stats->tone_channels = tone_channels;
    stats->dc_offset = (uint16_t)dc_offset;
    stats->dither = dither;
    stats->isr_us_max = isr_us_max;
}

void audio_out_reset_isr_time(void) {
    isr_us_max = 0;
}
