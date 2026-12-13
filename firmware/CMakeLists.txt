cmake_minimum_required(VERSION 3.13...3.27)

set(PICO_BOARD waveshare_rp2040_zero CACHE STRING "Board type")

include(pico_sdk_import.cmake)

project(rp2040zero_amp C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

pico_sdk_init()

set(AMP_USB_VID 0x2E8A CACHE STRING "USB vendor ID")
set(AMP_USB_PID 0x1F50 CACHE STRING "USB product ID")
option(AMP_SWAP_CHANNELS "Swap left and right (PT8211 WS polarity)" OFF)
set(AMP_OVERSAMPLE 4 CACHE STRING "DAC rate as a multiple of 48 kHz: 1 (no filter) or 4")
option(AMP_COPY_TO_RAM "Run from RAM so that the QSPI flash stays idle while playing" ON)

add_executable(rp2040zero_amp
    src/main.c
    src/audio_out.c
    src/usb_descriptors.c
    src/quirk_os_guessing.c
)

target_include_directories(rp2040zero_amp PRIVATE
    src
    ${CMAKE_CURRENT_BINARY_DIR}/generated
)

target_compile_definitions(rp2040zero_amp PRIVATE
    AMP_USB_VID=${AMP_USB_VID}
    AMP_USB_PID=${AMP_USB_PID}
    PICO_PANIC_FUNCTION=amp_panic
    AUDIO_OVERSAMPLE=${AMP_OVERSAMPLE}
    $<$<BOOL:${AMP_SWAP_CHANNELS}>:PT8211_WS_HIGH_IS_LEFT=0>
)

target_compile_options(rp2040zero_amp PRIVATE -Wall -Wextra)

target_link_libraries(rp2040zero_amp PRIVATE
    pico_stdlib
    pico_unique_id
    pico_bootrom
    hardware_clocks
    hardware_dma
    hardware_irq
    hardware_pio
    hardware_timer
    hardware_vreg
    hardware_watchdog
    tinyusb_device
)

# The DAC and op-amp sit right under the RP2040-Zero. Running from RAM keeps the
# flash bus quiet after boot instead of bursting on every cache miss.
if(AMP_COPY_TO_RAM)
    pico_set_binary_type(rp2040zero_amp copy_to_ram)
endif()

# GP0/GP1 carry BCK/WS: keep the SDK's stdio away from the default UART pins.
pico_enable_stdio_uart(rp2040zero_amp 0)
pico_enable_stdio_usb(rp2040zero_amp 0)

# PIO headers and the UF2 image. Prebuilt pioasm/picotool binaries are used when
# given (build.sh passes the ones bundled with the Arduino-Pico core); otherwise
# the SDK builds its own.
set(PIO_SOURCES pt8211 ws2812)

find_program(PIOASM_BIN pioasm)
if(PIOASM_BIN)
    set(PIO_HEADERS)
    foreach(name ${PIO_SOURCES})
        set(out ${CMAKE_CURRENT_BINARY_DIR}/generated/${name}.pio.h)
        add_custom_command(
            OUTPUT ${out}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/generated
            COMMAND ${PIOASM_BIN} -o c-sdk ${CMAKE_CURRENT_LIST_DIR}/src/${name}.pio ${out}
            DEPENDS ${CMAKE_CURRENT_LIST_DIR}/src/${name}.pio
            VERBATIM
        )
        list(APPEND PIO_HEADERS ${out})
    endforeach()
    add_custom_target(rp2040zero_amp_pio DEPENDS ${PIO_HEADERS})
    add_dependencies(rp2040zero_amp rp2040zero_amp_pio)
else()
    foreach(name ${PIO_SOURCES})
        pico_generate_pio_header(rp2040zero_amp ${CMAKE_CURRENT_LIST_DIR}/src/${name}.pio
            OUTPUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
    endforeach()
endif()

find_program(PICOTOOL_BIN picotool)
if(PICOTOOL_BIN)
    add_custom_command(TARGET rp2040zero_amp POST_BUILD
        COMMAND ${PICOTOOL_BIN} uf2 convert --quiet
                $<TARGET_FILE:rp2040zero_amp> ${CMAKE_CURRENT_BINARY_DIR}/rp2040zero_amp.uf2
                --family rp2040
        VERBATIM
    )
else()
    pico_add_extra_outputs(rp2040zero_amp)
endif()
