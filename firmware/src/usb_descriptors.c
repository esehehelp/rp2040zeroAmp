#include <string.h>

#include "pico/unique_id.h"
#include "tusb.h"

#include "quirk_os_guessing.h"
#include "usb_descriptors.h"

//--------------------------------------------------------------------
// Device descriptor
//--------------------------------------------------------------------

static tusb_desc_device_t const desc_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0201, // 2.01 so that hosts ask for the BOS descriptor (OS guessing)

    // Interface Association Descriptor is used for the audio function
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,

    .idVendor = AMP_USB_VID,
    .idProduct = AMP_USB_PID,
    .bcdDevice = 0x0100,

    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,

    .bNumConfigurations = 0x01,
};

uint8_t const *tud_descriptor_device_cb(void) {
    quirk_os_guessing_desc_device_cb();
    return (uint8_t const *)&desc_device;
}

//--------------------------------------------------------------------
// Configuration descriptor
//--------------------------------------------------------------------

#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_AUDIO_AMP_DESC_LEN)

// Feedback endpoint size: 4 bytes (16.16) for Windows and Linux
static uint8_t const desc_configuration_default[] = {
    // Config number, interface count, string index, total length, attribute, power in mA
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0x00, 100),

    TUD_AUDIO_AMP_DESCRIPTOR(ITF_NUM_AUDIO_CONTROL, 4,
                             CFG_TUD_AUDIO_FUNC_1_N_BYTES_PER_SAMPLE_RX,
                             CFG_TUD_AUDIO_FUNC_1_RESOLUTION_RX,
                             EPNUM_AUDIO_OUT, CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX,
                             EPNUM_AUDIO_FB, 4),
};

// macOS on full speed: 3 bytes (10.14)
static uint8_t const desc_configuration_osx[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0x00, 100),

    TUD_AUDIO_AMP_DESCRIPTOR(ITF_NUM_AUDIO_CONTROL, 4,
                             CFG_TUD_AUDIO_FUNC_1_N_BYTES_PER_SAMPLE_RX,
                             CFG_TUD_AUDIO_FUNC_1_RESOLUTION_RX,
                             EPNUM_AUDIO_OUT, CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX,
                             EPNUM_AUDIO_FB, 3),
};

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
    (void)index;
    quirk_os_guessing_desc_configuration_cb();
    if (quirk_os_guessing_get() == QUIRK_OS_GUESSING_OSX) {
        return desc_configuration_osx;
    }
    return desc_configuration_default;
}

//--------------------------------------------------------------------
// BOS descriptor (only there to make the OS guess possible)
//--------------------------------------------------------------------

#define TUD_BOS_USB20_EXT_DESC_LEN 7
#define BOS_TOTAL_LEN (TUD_BOS_DESC_LEN + TUD_BOS_USB20_EXT_DESC_LEN)

static uint8_t const desc_bos[] = {
    // total length, number of device caps
    TUD_BOS_DESCRIPTOR(BOS_TOTAL_LEN, 1),

    // USB 2.0 Extension Descriptor
    0x07, TUSB_DESC_DEVICE_CAPABILITY, DEVICE_CAPABILITY_USB20_EXTENSION, 0x00, 0x00, 0x00, 0x00,
};

uint8_t const *tud_descriptor_bos_cb(void) {
    quirk_os_guessing_desc_bos_cb();
    return desc_bos;
}

//--------------------------------------------------------------------
// String descriptors
//--------------------------------------------------------------------

enum {
    STRID_LANGID = 0,
    STRID_MANUFACTURER,
    STRID_PRODUCT,
    STRID_SERIAL,
    STRID_AUDIO_ITF,
};

static char const *const string_desc_arr[] = {
    [STRID_MANUFACTURER] = "DIY",
    [STRID_PRODUCT] = "rp2040zeroAmp",
    [STRID_AUDIO_ITF] = "rp2040zeroAmp PT8211 DAC",
};

static uint16_t desc_str[32 + 1];

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    char serial[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    const char *str;
    size_t chr_count;

    quirk_os_guessing_desc_string_cb();

    if (index == STRID_LANGID) {
        desc_str[1] = 0x0409; // English (US)
        chr_count = 1;
    } else {
        if (index == STRID_SERIAL) {
            pico_get_unique_board_id_string(serial, sizeof(serial));
            str = serial;
        } else if (index < TU_ARRAY_SIZE(string_desc_arr) && string_desc_arr[index] != NULL) {
            str = string_desc_arr[index];
        } else {
            return NULL;
        }

        chr_count = strlen(str);
        if (chr_count > TU_ARRAY_SIZE(desc_str) - 1) {
            chr_count = TU_ARRAY_SIZE(desc_str) - 1;
        }
        for (size_t i = 0; i < chr_count; i++) {
            desc_str[1 + i] = (uint16_t)str[i];
        }
    }

    // first word: length in bytes (including this header) and descriptor type
    desc_str[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * chr_count + 2));
    return desc_str;
}
