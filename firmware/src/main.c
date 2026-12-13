// rp2040zeroAmp: USB Audio Class 2 -> PT8211 -> 3.5 mm jack
//
// 48 kHz / 16 bit / stereo, asynchronous with explicit feedback: the DAC runs
// from the RP2040 crystal and the host is told how fast to send.

#include <math.h>
#include <string.h>

#include "hardware/clocks.h"
#include "hardware/pio.h"
#include "hardware/structs/usb.h"
#include "hardware/vreg.h"
#include "hardware/watchdog.h"
#include "pico/bootrom.h"
#include "pico/stdlib.h"
#include "tusb.h"

#include "audio_out.h"
#include "quirk_os_guessing.h"
#include "usb_descriptors.h"
#include "ws2812.pio.h"

//--------------------------------------------------------------------
// State
//--------------------------------------------------------------------

// Volume range offered to the host, in 1/256 dB (UAC2 units)
#define VOLUME_MIN_DB256 (-60 * 256)
#define VOLUME_MAX_DB256 0
#define VOLUME_RES_DB256 256

// Index 0 is the master channel, 1 = left, 2 = right. The descriptor only
// offers the master controls, so the per-channel entries stay at 0 dB.
static int8_t mute[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1];
static int16_t volume[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1];

// Feedback loop: proportional control on the low-pass filtered buffer level.
#define FEEDBACK_NOMINAL ((AUDIO_SAMPLE_RATE / 1000u) << 16) // frames per 1 ms frame, 16.16
#define FEEDBACK_MAX_DEVIATION (1 << 16)                     // +-1 frame per ms
#define FEEDBACK_GAIN 2                                      // 16.16 LSB per 1/256 frame of error
#define LEVEL_FILTER_SHIFT 4                                 // time constant of 16 packets (16 ms)

static bool streaming;
static int32_t level_avg_q8 = AUDIO_TARGET_LEVEL << 8;
static uint32_t feedback_value = FEEDBACK_NOMINAL;
static uint32_t rx_packets;
static uint32_t rx_frames;

static volatile bool bootsel_requested;

#define WATCHDOG_TIMEOUT_MS 500

// Reset bookkeeping, kept in watchdog scratch registers 0..3. They survive a
// watchdog reset but are cleared by a power-on or brown-out reset, which is
// how the two are told apart.
#define SCRATCH_MAGIC 0x414d5031u
static uint32_t boot_count;       // boots since power was applied
static uint32_t boot_reason;      // WATCHDOG.REASON at boot: 0 = power-on / brown-out / RUN pin
static uint32_t last_panic_fmt;   // address of the panic message of the previous boot, 0 = none
static uint32_t last_fault_pc;    // program counter of a hard fault in the previous boot, 0 = none

static void reset_bookkeeping_init(void) {
    boot_reason = watchdog_hw->reason;
    if (watchdog_hw->scratch[0] == SCRATCH_MAGIC) {
        boot_count = watchdog_hw->scratch[1] + 1;
        last_panic_fmt = watchdog_hw->scratch[2];
        last_fault_pc = watchdog_hw->scratch[3];
    } else {
        boot_count = 1;
    }
    watchdog_hw->scratch[0] = SCRATCH_MAGIC;
    watchdog_hw->scratch[1] = boot_count;
    watchdog_hw->scratch[2] = 0;
    watchdog_hw->scratch[3] = 0;
}

// Replaces the SDK's panic(): remember where it came from, then let the
// watchdog reboot the board.
void amp_panic(const char *fmt, ...) {
    watchdog_hw->scratch[2] = (uint32_t)fmt;
    while (1) {
        tight_loop_contents();
    }
}

void amp_hardfault(uint32_t const *stack_frame) {
    watchdog_hw->scratch[3] = stack_frame[6]; // stacked PC
    while (1) {
        tight_loop_contents();
    }
}

void __attribute__((naked)) isr_hardfault(void) {
    __asm volatile(
        ".syntax unified\n"
        "movs r0, #4\n"
        "mov r1, lr\n"
        "tst r0, r1\n"
        "beq 1f\n"
        "mrs r0, psp\n"
        "b 2f\n"
        "1: mrs r0, msp\n"
        "2: ldr r1, =amp_hardfault\n"
        "bx r1\n");
}

// Returned by AMP_VENDOR_REQ_STATS (little endian, see tools/ampctl.py)
typedef struct TU_ATTR_PACKED {
    uint32_t version;
    uint32_t level;        // frames buffered right now
    uint32_t level_avg_q8; // filtered level, 1/256 frame
    uint32_t feedback;     // last feedback value, 16.16 frames per ms
    uint32_t underruns;
    uint32_t overruns;
    uint32_t rx_packets;
    uint32_t rx_frames;
    int16_t volume[3]; // 1/256 dB: master, left, right
    uint8_t mute[3];
    uint8_t streaming;
    uint8_t primed;
    uint8_t host_os; // quirk_os_guessing_t
    uint16_t peak[2]; // largest |sample| received since the previous request: left, right
    uint8_t tone_channels;
    uint8_t swapped;
    uint32_t uptime_ms;
    uint32_t boot_count;     // boots since power was applied
    uint32_t boot_reason;    // WATCHDOG.REASON at boot
    uint32_t last_panic_fmt; // from the previous boot
    uint32_t last_fault_pc;  // from the previous boot
    uint16_t dc_offset;
    uint8_t dither;
    uint8_t oversample;
    uint16_t isr_us_max; // longest audio interrupt since the previous request
} amp_stats_t;

static amp_stats_t stats_buf;

//--------------------------------------------------------------------
// Volume
//--------------------------------------------------------------------

static uint32_t channel_gain_q15(int ch) {
    if (mute[0] || mute[ch]) {
        return 0;
    }
    int32_t db256 = (int32_t)volume[0] + (int32_t)volume[ch];
    if (db256 >= 0) {
        return 32768;
    }
    if (db256 <= -96 * 256) {
        return 0;
    }
    return (uint32_t)lroundf(32768.0f * powf(10.0f, (float)db256 / (256.0f * 20.0f)));
}

static void update_gain(void) {
    audio_out_set_gain(channel_gain_q15(1), channel_gain_q15(2));
}

//--------------------------------------------------------------------
// Status LED (WS2812 on the RP2040-Zero)
//--------------------------------------------------------------------

#define LED_PIO pio1
#define LED_SM 0

#define LED_RGB(r, g, b) ((uint32_t)(g) << 16 | (uint32_t)(r) << 8 | (uint32_t)(b)) // WS2812 order is GRB
#define LED_COLOR_NO_HOST LED_RGB(8, 0, 0)   // red: not configured by a host
#define LED_COLOR_IDLE LED_RGB(0, 0, 8)      // blue: connected, no stream
#define LED_COLOR_STREAMING LED_RGB(0, 8, 0) // green: playing
#define LED_COLOR_GLITCH LED_RGB(24, 24, 24) // white flash: underrun or overrun

#define LED_GLITCH_FLASH_MS 150

static void led_init(void) {
    uint offset = pio_add_program(LED_PIO, &ws2812_program);
    pio_sm_config c = ws2812_program_get_default_config(offset);

    pio_gpio_init(LED_PIO, PICO_DEFAULT_WS2812_PIN);
    pio_sm_set_consecutive_pindirs(LED_PIO, LED_SM, PICO_DEFAULT_WS2812_PIN, 1, true);
    sm_config_set_sideset_pins(&c, PICO_DEFAULT_WS2812_PIN);
    sm_config_set_out_shift(&c, false, true, 24);
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);
    sm_config_set_clkdiv(&c, (float)clock_get_hz(clk_sys) / (800000.0f * 10.0f));

    pio_sm_init(LED_PIO, LED_SM, offset, &c);
    pio_sm_set_enabled(LED_PIO, LED_SM, true);
}

static void led_task(void) {
    static uint32_t last_ms;
    static uint32_t shown = UINT32_MAX;
    static uint32_t seen_glitches;
    static uint32_t glitch_until_ms;

    uint32_t now = to_ms_since_boot(get_absolute_time());
    if (now - last_ms < 20) {
        return;
    }
    last_ms = now;

    audio_out_stats_t st;
    audio_out_get_stats(&st);
    uint32_t glitches = st.underruns + st.overruns;
    if (glitches != seen_glitches) {
        seen_glitches = glitches;
        glitch_until_ms = now + LED_GLITCH_FLASH_MS;
    }

    uint32_t color;
    if ((int32_t)(glitch_until_ms - now) > 0) {
        color = LED_COLOR_GLITCH;
    } else if (!tud_mounted() || tud_suspended()) {
        color = LED_COLOR_NO_HOST;
    } else if (streaming) {
        color = LED_COLOR_STREAMING;
    } else {
        color = LED_COLOR_IDLE;
    }

    if (color != shown) {
        shown = color;
        pio_sm_put(LED_PIO, LED_SM, color << 8);
    }
}

//--------------------------------------------------------------------
// Main
//--------------------------------------------------------------------

int main(void) {
    reset_bookkeeping_init();

    // 12 MHz * 128 = 1536 MHz VCO, / (5 * 2) = 153.6 MHz (see AUDIO_SYS_CLK_HZ).
    // Slightly above the 133 MHz the default core voltage is rated for.
    vreg_set_voltage(VREG_VOLTAGE_1_15);
    sleep_ms(2);
    set_sys_clock_pll(1536 * MHZ, 5, 2);

    audio_out_init();
    update_gain();
    led_init();

    tusb_rhport_init_t dev_init = {
        .role = TUSB_ROLE_DEVICE,
        .speed = TUSB_SPEED_AUTO,
    };
    tusb_init(BOARD_TUD_RHPORT, &dev_init);

    // Recover by rebooting if the main loop ever stops (e.g. a panic in the USB stack).
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);

    while (1) {
        watchdog_update();
        tud_task();
        led_task();

        if (bootsel_requested) {
            sleep_ms(20); // let the status stage reach the host
            watchdog_disable();
            reset_usb_boot(0, 0);
        }
    }
}

//--------------------------------------------------------------------
// Stream start / stop
//--------------------------------------------------------------------

static void set_streaming(bool on) {
    streaming = on;
    level_avg_q8 = AUDIO_TARGET_LEVEL << 8;
    feedback_value = FEEDBACK_NOMINAL;
    audio_out_set_streaming(on);
}

void tud_umount_cb(void) {
    set_streaming(false);
}

void tud_suspend_cb(bool remote_wakeup_en) {
    (void)remote_wakeup_en;
    set_streaming(false);
}

bool tud_audio_set_itf_cb(uint8_t rhport, tusb_control_request_t const *p_request) {
    (void)rhport;
    uint8_t const itf = tu_u16_low(tu_le16toh(p_request->wIndex));
    uint8_t const alt = tu_u16_low(tu_le16toh(p_request->wValue));

    if (itf == ITF_NUM_AUDIO_STREAMING && alt != 0) {
        set_streaming(true);
    }
    return true;
}

// Revokes the buffer an endpoint still has armed in the USB controller.
//
// The RP2040 driver in TinyUSB 0.18 leaves the isochronous endpoints armed when
// the streaming interface is closed. The next time the host opens the stream
// the driver arms them again and panics ("ep was already available"), so the
// pending transfers are aborted here first.
static void abort_endpoint(uint8_t ep_addr) {
    uint8_t const num = tu_edpt_number(ep_addr);
    bool const in = tu_edpt_dir(ep_addr) == TUSB_DIR_IN;
    uint32_t const mask = 1u << (2u * num + (in ? 0u : 1u));
    // EP_ABORT only works from silicon revision B2 on (erratum RP2040-E2).
    bool const can_abort = rp2040_chip_version() >= 2;

    if (can_abort) {
        hw_set_bits(&usb_hw->abort, mask);
        absolute_time_t deadline = make_timeout_time_ms(2);
        while (!(usb_hw->abort_done & mask) && !time_reached(deadline)) {
            tight_loop_contents();
        }
    }

    if (in) {
        usb_dpram->ep_buf_ctrl[num].in = 0;
    } else {
        usb_dpram->ep_buf_ctrl[num].out = 0;
    }

    if (can_abort) {
        hw_clear_bits(&usb_hw->abort_done, mask);
        hw_clear_bits(&usb_hw->abort, mask);
    }
}

// Called when the endpoints of the current alternate setting are closed, both
// when the stream stops (alt 0) and before another setting is opened.
bool tud_audio_set_itf_close_EP_cb(uint8_t rhport, tusb_control_request_t const *p_request) {
    (void)rhport;
    uint8_t const itf = tu_u16_low(tu_le16toh(p_request->wIndex));

    if (itf == ITF_NUM_AUDIO_STREAMING) {
        set_streaming(false);
        abort_endpoint(EPNUM_AUDIO_OUT);
        abort_endpoint(EPNUM_AUDIO_FB);
    }
    return true;
}

//--------------------------------------------------------------------
// Audio data and feedback
//--------------------------------------------------------------------

// Called from tud_task() after every received packet (once per 1 ms frame).
bool tud_audio_rx_done_post_read_cb(uint8_t rhport, uint16_t n_bytes_received, uint8_t func_id,
                                    uint8_t ep_out, uint8_t cur_alt_setting) {
    (void)rhport;
    (void)n_bytes_received;
    (void)func_id;
    (void)ep_out;
    (void)cur_alt_setting;

    static uint32_t frames[64];
    uint16_t n;
    while ((n = tud_audio_read(frames, sizeof(frames))) >= 4) {
        audio_out_write(frames, n / 4u);
        rx_frames += n / 4u;
    }
    rx_packets++;

    audio_out_stats_t st;
    audio_out_get_stats(&st);
    if (st.primed) {
        int32_t level_q8 = (int32_t)(audio_out_level() << 8);
        level_avg_q8 += (level_q8 - level_avg_q8) >> LEVEL_FILTER_SHIFT;
    } else {
        // Still filling up: ask for the nominal rate until playback starts.
        level_avg_q8 = AUDIO_TARGET_LEVEL << 8;
    }

    int32_t correction = ((int32_t)(AUDIO_TARGET_LEVEL << 8) - level_avg_q8) * FEEDBACK_GAIN;
    if (correction > FEEDBACK_MAX_DEVIATION) {
        correction = FEEDBACK_MAX_DEVIATION;
    } else if (correction < -FEEDBACK_MAX_DEVIATION) {
        correction = -FEEDBACK_MAX_DEVIATION;
    }
    feedback_value = (uint32_t)((int32_t)FEEDBACK_NOMINAL + correction);
    tud_audio_fb_set(feedback_value);

    return true;
}

void tud_audio_feedback_params_cb(uint8_t func_id, uint8_t alt_itf, audio_feedback_params_t *feedback_param) {
    (void)func_id;
    (void)alt_itf;
    // The value is computed above and handed over with tud_audio_fb_set().
    feedback_param->method = AUDIO_FEEDBACK_METHOD_DISABLED;
    feedback_param->sample_freq = AUDIO_SAMPLE_RATE;
}

// Full speed: send 10.14 in 3 bytes instead of 16.16 when the host is macOS.
bool tud_audio_feedback_format_correction_cb(uint8_t func_id) {
    (void)func_id;
    return quirk_os_guessing_get() == QUIRK_OS_GUESSING_OSX;
}

//--------------------------------------------------------------------
// Audio class control requests
//--------------------------------------------------------------------

static bool clock_get_request(uint8_t rhport, audio_control_request_t const *request) {
    if (request->bControlSelector == AUDIO_CS_CTRL_SAM_FREQ) {
        if (request->bRequest == AUDIO_CS_REQ_CUR) {
            audio_control_cur_4_t cur = {.bCur = (int32_t)tu_htole32(AUDIO_SAMPLE_RATE)};
            return tud_audio_buffer_and_schedule_control_xfer(rhport, (tusb_control_request_t const *)request,
                                                              &cur, sizeof(cur));
        }
        if (request->bRequest == AUDIO_CS_REQ_RANGE) {
            audio_control_range_4_n_t(1) range = {
                .wNumSubRanges = tu_htole16(1),
                .subrange[0] = {
                    .bMin = (int32_t)tu_htole32(AUDIO_SAMPLE_RATE),
                    .bMax = (int32_t)tu_htole32(AUDIO_SAMPLE_RATE),
                    .bRes = 0,
                },
            };
            return tud_audio_buffer_and_schedule_control_xfer(rhport, (tusb_control_request_t const *)request,
                                                              &range, sizeof(range));
        }
    } else if (request->bControlSelector == AUDIO_CS_CTRL_CLK_VALID && request->bRequest == AUDIO_CS_REQ_CUR) {
        audio_control_cur_1_t valid = {.bCur = 1};
        return tud_audio_buffer_and_schedule_control_xfer(rhport, (tusb_control_request_t const *)request,
                                                          &valid, sizeof(valid));
    }
    return false;
}

static bool feature_unit_get_request(uint8_t rhport, audio_control_request_t const *request) {
    if (request->bChannelNumber >= TU_ARRAY_SIZE(volume)) {
        return false;
    }

    if (request->bControlSelector == AUDIO_FU_CTRL_MUTE && request->bRequest == AUDIO_CS_REQ_CUR) {
        audio_control_cur_1_t cur = {.bCur = mute[request->bChannelNumber]};
        return tud_audio_buffer_and_schedule_control_xfer(rhport, (tusb_control_request_t const *)request,
                                                          &cur, sizeof(cur));
    }
    if (request->bControlSelector == AUDIO_FU_CTRL_VOLUME) {
        if (request->bRequest == AUDIO_CS_REQ_RANGE) {
            audio_control_range_2_n_t(1) range = {
                .wNumSubRanges = tu_htole16(1),
                .subrange[0] = {
                    .bMin = tu_htole16(VOLUME_MIN_DB256),
                    .bMax = tu_htole16(VOLUME_MAX_DB256),
                    .bRes = tu_htole16(VOLUME_RES_DB256),
                },
            };
            return tud_audio_buffer_and_schedule_control_xfer(rhport, (tusb_control_request_t const *)request,
                                                              &range, sizeof(range));
        }
        if (request->bRequest == AUDIO_CS_REQ_CUR) {
            audio_control_cur_2_t cur = {.bCur = tu_htole16(volume[request->bChannelNumber])};
            return tud_audio_buffer_and_schedule_control_xfer(rhport, (tusb_control_request_t const *)request,
                                                              &cur, sizeof(cur));
        }
    }
    return false;
}

static bool feature_unit_set_request(audio_control_request_t const *request, uint8_t const *buf) {
    if (request->bRequest != AUDIO_CS_REQ_CUR || request->bChannelNumber >= TU_ARRAY_SIZE(volume)) {
        return false;
    }

    if (request->bControlSelector == AUDIO_FU_CTRL_MUTE) {
        TU_VERIFY(request->wLength == sizeof(audio_control_cur_1_t));
        mute[request->bChannelNumber] = ((audio_control_cur_1_t const *)buf)->bCur;
        update_gain();
        return true;
    }
    if (request->bControlSelector == AUDIO_FU_CTRL_VOLUME) {
        TU_VERIFY(request->wLength == sizeof(audio_control_cur_2_t));
        volume[request->bChannelNumber] = ((audio_control_cur_2_t const *)buf)->bCur;
        update_gain();
        return true;
    }
    return false;
}

bool tud_audio_get_req_entity_cb(uint8_t rhport, tusb_control_request_t const *p_request) {
    audio_control_request_t const *request = (audio_control_request_t const *)p_request;

    if (request->bEntityID == UAC2_ENTITY_CLOCK) {
        return clock_get_request(rhport, request);
    }
    if (request->bEntityID == UAC2_ENTITY_FEATURE_UNIT) {
        return feature_unit_get_request(rhport, request);
    }
    return false;
}

bool tud_audio_set_req_entity_cb(uint8_t rhport, tusb_control_request_t const *p_request, uint8_t *buf) {
    (void)rhport;
    audio_control_request_t const *request = (audio_control_request_t const *)p_request;

    if (request->bEntityID == UAC2_ENTITY_FEATURE_UNIT) {
        return feature_unit_set_request(request, buf);
    }
    // The clock is fixed at 48 kHz: nothing else can be set.
    return false;
}

//--------------------------------------------------------------------
// Vendor requests: statistics and reboot into the bootloader
//--------------------------------------------------------------------

bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request) {
    if (request->bmRequestType_bit.type != TUSB_REQ_TYPE_VENDOR ||
        request->bmRequestType_bit.recipient != TUSB_REQ_RCPT_DEVICE) {
        return false;
    }

    switch (request->bRequest) {
    case AMP_VENDOR_REQ_STATS:
        if (request->bmRequestType_bit.direction != TUSB_DIR_IN) {
            return false;
        }
        if (stage == CONTROL_STAGE_SETUP) {
            audio_out_stats_t st;
            audio_out_get_stats(&st);

            stats_buf.version = 4;
            stats_buf.dc_offset = st.dc_offset;
            stats_buf.dither = st.dither;
            stats_buf.oversample = AUDIO_OVERSAMPLE;
            stats_buf.isr_us_max = (uint16_t)(st.isr_us_max > 0xffff ? 0xffff : st.isr_us_max);
            audio_out_reset_isr_time();
            stats_buf.uptime_ms = to_ms_since_boot(get_absolute_time());
            stats_buf.boot_count = boot_count;
            stats_buf.boot_reason = boot_reason;
            stats_buf.last_panic_fmt = last_panic_fmt;
            stats_buf.last_fault_pc = last_fault_pc;
            uint16_t peak_left, peak_right;
            audio_out_take_peaks(&peak_left, &peak_right);
            stats_buf.peak[0] = peak_left;
            stats_buf.peak[1] = peak_right;
            stats_buf.tone_channels = st.tone_channels;
            stats_buf.swapped = st.swapped;
            stats_buf.level = audio_out_level();
            stats_buf.level_avg_q8 = (uint32_t)level_avg_q8;
            stats_buf.feedback = feedback_value;
            stats_buf.underruns = st.underruns;
            stats_buf.overruns = st.overruns;
            stats_buf.rx_packets = rx_packets;
            stats_buf.rx_frames = rx_frames;
            for (unsigned i = 0; i < TU_ARRAY_SIZE(volume); i++) {
                stats_buf.volume[i] = volume[i];
                stats_buf.mute[i] = (uint8_t)mute[i];
            }
            stats_buf.streaming = streaming;
            stats_buf.primed = st.primed;
            stats_buf.host_os = (uint8_t)quirk_os_guessing_get();
            return tud_control_xfer(rhport, request, &stats_buf, sizeof(stats_buf));
        }
        return true;

    case AMP_VENDOR_REQ_BOOTSEL:
        if (request->bmRequestType_bit.direction != TUSB_DIR_OUT) {
            return false;
        }
        if (stage == CONTROL_STAGE_SETUP) {
            return tud_control_status(rhport, request);
        }
        if (stage == CONTROL_STAGE_ACK) {
            bootsel_requested = true;
        }
        return true;

    case AMP_VENDOR_REQ_TONE:
        if (request->bmRequestType_bit.direction != TUSB_DIR_OUT) {
            return false;
        }
        if (stage == CONTROL_STAGE_SETUP) {
            float const db = -(float)(request->wIndex > 96 ? 96 : request->wIndex);
            audio_out_set_tone((uint8_t)request->wValue, (uint32_t)lroundf(32767.0f * powf(10.0f, db / 20.0f)));
            return tud_control_status(rhport, request);
        }
        return true;

    case AMP_VENDOR_REQ_OFFSET:
    case AMP_VENDOR_REQ_DITHER:
        if (request->bmRequestType_bit.direction != TUSB_DIR_OUT) {
            return false;
        }
        if (stage == CONTROL_STAGE_SETUP) {
            if (request->bRequest == AMP_VENDOR_REQ_OFFSET) {
                audio_out_set_dc_offset(request->wValue);
            } else {
                audio_out_set_dither(request->wValue != 0);
            }
            return tud_control_status(rhport, request);
        }
        return true;

    case AMP_VENDOR_REQ_SWAP:
        if (request->bmRequestType_bit.direction != TUSB_DIR_OUT) {
            return false;
        }
        if (stage == CONTROL_STAGE_SETUP) {
            audio_out_set_swap(request->wValue != 0);
            return tud_control_status(rhport, request);
        }
        return true;

    case AMP_VENDOR_REQ_CLOCKS:
        if (request->bmRequestType_bit.direction != TUSB_DIR_OUT) {
            return false;
        }
        if (stage == CONTROL_STAGE_SETUP) {
            audio_out_set_clocks(request->wValue != 0);
            return tud_control_status(rhport, request);
        }
        return true;

    default:
        return false;
    }
}
