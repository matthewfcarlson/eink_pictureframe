#ifndef CONFIG_H
#define CONFIG_H

// Good Display GDEB0709E01 - 7.09" Spectra 6, 1200x1600 portrait, dual
// controller (master = left 600 px, slave = right 600 px). One driver
// (display.cpp), two carrier boards, picked by build flag (see
// platformio.ini):
//
//   TARGET_133C02    Good Display ESP32-133C02 dev kit (the board the panel
//                    was bought with). Temporary bring-up target. No battery
//                    circuit, so it reports no voltage. BOARD_ID
//                    "133c02-7in09".
//   TARGET_EE02_709  Seeed XIAO ePaper EE02 carrier (battery-managed) with
//                    the 7.09" panel on its 60-pin FPC. This is the
//                    intended end state. BOARD_ID "ee02-7in09".
//
// BOARD_ID must exactly match the PlatformIO environment name and the GitHub
// release asset suffix (firmware-<id>.bin) - see worker/src/lib/
// github-release.ts's FIRMWARE_ASSET_NAMES.
//
// NOTHING HERE IS HARDWARE-VERIFIED YET. Pins come from Good Display's
// GDEB0709E01 Arduino demo (DEV_Config.h) and GDEP133C02 IDF example
// (pindefine.h) for the 133C02, and from firmware/src/ee02/config.h for the
// EE02 carrier. Run the bring-up checklist in firmware/README.md.

#if defined(TARGET_133C02)

#define BOARD_ID "133c02-7in09"

// Pins from GDEB0709E01_Demo/DEV_Config.h.
#define PIN_SPI_CLK     9
#define PIN_SPI_MOSI    41
#define PIN_CS_MASTER   18
#define PIN_CS_SLAVE    17
#define PIN_DC          2
#define PIN_RESET       6
#define PIN_BUSY        7     // LOW = busy
#define PIN_POWER       45    // LOAD_SW: panel supply switch, HIGH = on

// The dev kit has no battery circuit (no JST connector), so PIN_BATTERY_ADC
// is deliberately NOT defined: device_app.h then reports no voltage and the
// Worker skips battery history / low-battery alerts for this device.

// Cut the panel supply after each refresh (what Good Display's demo does).
#define DISPLAY_POWER_CUT_AFTER_REFRESH 1

// Config-mode button: SW2 = IO12, triggered by a HIGH level (manual s3.1;
// SW3/SW4 = IO13/IO14).
#define PIN_BUTTON_1    12
#define PIN_BUTTON_ACTIVE_HIGH 1

#elif defined(TARGET_EE02_709)

#define BOARD_ID "ee02-7in09"

// EE02's wiring is fixed by its PCB - same signals as src/ee02/config.h.
#define PIN_SPI_CLK     7
#define PIN_SPI_MOSI    9
#define PIN_CS_MASTER   44
#define PIN_CS_SLAVE    41
#define PIN_DC          10
#define PIN_RESET       38
#define PIN_BUSY        4     // LOW = busy
#define PIN_POWER       43

#define PIN_BUTTON_1    2
#define PIN_BUTTON_3    3

#define PIN_BATTERY_ADC   1
#define PIN_ADC_ENABLE    6
#define BATTERY_SCALE     7.16

#else
#error "Define TARGET_133C02 or TARGET_EE02_709 (see platformio.ini)"
#endif

// Native panel orientation: 1200 wide x 1600 tall, row-major, 4bpp. The
// panel is driven upright - no transpose on the device and no rotation in
// the Worker pipeline (BOARD_GEOMETRY needsRotation: false).
#define DISPLAY_WIDTH   1200
#define DISPLAY_HEIGHT  1600
#define BUFFER_SIZE     960000  // (1200 * 1600) / 2 bytes (4bpp)
#define DISPLAY_MOUNTED_ROTATED 0

#define HTTP_TIMEOUT_MS 30000
#define IMAGE_INITIAL_RESPONSE_TIMEOUT_MS 60000
#define IMAGE_STALL_TIMEOUT_MS 20000
#define WIFI_TIMEOUT_MS 30000
#define WIFI_FAST_RECONNECT_TIMEOUT_MS 5000
#define ACTIVE_CPU_FREQ_MHZ 80

#endif // CONFIG_H
