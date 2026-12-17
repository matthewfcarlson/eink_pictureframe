#include <Arduino.h>
#include "config.h"
#include "display.h"
#include "config_manager.h"
#include "ble_provisioning.h"
#include "ota_health.h"
#include "version.h"
#include "device_app.h"
#include "setup_screen.h"

// Global instances
Spectra6Display display;
ConfigManager configManager;
BLEProvisioning bleProvisioning(configManager);
OtaHealth otaHealth;

// See DeviceApp::RtcState's comment: plain aggregate, zero-initialized by
// static-storage semantics on first power-on only, unaffected by deep sleep.
RTC_DATA_ATTR DeviceApp::RtcState rtcState;
DeviceApp::RunState runState;

/**
 * Plain-text banner for config mode. The 7.09" panel is driven in its native
 * portrait orientation (1200x1600), so drawString() already reads upright -
 * unlike src/ee02/main.cpp, which needs drawStringPortrait() for its rotated
 * landscape buffer.
 */
void showConfigModeScreen() {
    if (!display.begin()) {
        Serial.println("Config mode: display init failed - skipping screen render");
        return;
    }

    String mac = DeviceApp::getMACAddressClean();
    mac.toUpperCase();

    SetupScreen::draw<Spectra6Display, false>(display, DISPLAY_WIDTH, DISPLAY_HEIGHT, mac,
                                               {Spectra6Color::WHITE, Spectra6Color::BLACK, Spectra6Color::BLUE, Spectra6Color::RED,
                                  {{Spectra6Color::RED}, {Spectra6Color::YELLOW, Spectra6Color::RED, 35}, {Spectra6Color::GREEN}, {Spectra6Color::BLUE},
                                   {Spectra6Color::BLUE, Spectra6Color::RED, 45}}, 5});
    display.refresh();
}

void runConfigMode() {
    // Manual escape from a low-battery hold (see DeviceApp::clearBatteryHold).
    DeviceApp::clearBatteryHold(configManager);
    Serial.println("\n========================================");
    Serial.println("CONFIGURATION MODE (Bluetooth)");
    Serial.println("========================================\n");
    configManager.printConfig();

    showConfigModeScreen();

    bleProvisioning.start();
    Serial.printf("Pair over Bluetooth (device name 'EInk-Setup') from %s/provision to configure WiFi/server settings\n",
                  DeviceApp::getBaseURL(configManager).c_str());

    // Runs until BLEProvisioning triggers a reboot (see handleCommand("save")).
    while (true) {
        bleProvisioning.loop();
        delay(10);
    }
}

#ifdef GDEB0709_TEST_PATTERN
// Bring-up aid, enabled only via PLATFORMIO_BUILD_FLAGS=-DGDEB0709_TEST_PATTERN:
// paints a known pattern into the buffer so panel geometry can be judged
// independently of anything the Worker sends.
static void runTestPattern() {
    if (!display.begin()) return;
    display.clear(Spectra6Color::WHITE);
#ifdef GDEB0709_SWATCHES
    // Colour-calibration card: six large flat ink swatches (2 columns x 3
    // rows), each labelled, with a white margin so a gray card / paper can sit
    // in frame. Photograph in even daylight and sample the swatch centres.
    const uint8_t inks[6] = {Spectra6Color::BLACK, Spectra6Color::WHITE, Spectra6Color::YELLOW,
                             Spectra6Color::RED, Spectra6Color::BLUE, Spectra6Color::GREEN};
    const char* names[6] = {"BLACK", "WHITE", "YELLOW", "RED", "BLUE", "GREEN"};
    for (int i = 0; i < 6; i++) {
        int x0 = 80 + (i % 2) * 560, y0 = 80 + (i / 2) * 500;
        for (int y = y0; y < y0 + 440; y++)
            for (int x = x0; x < x0 + 480; x++) display.setPixel(x, y, inks[i]);
        display.drawString(x0 + 10, y0 + 450, names[i], Spectra6Color::BLACK, 5);
    }
    display.refresh();
    while (true) delay(1000);
#endif
    const uint8_t bars[6] = {Spectra6Color::BLACK, Spectra6Color::RED, Spectra6Color::YELLOW,
                             Spectra6Color::GREEN, Spectra6Color::BLUE, Spectra6Color::WHITE};
    for (int b = 0; b < 6; b++)
        for (int y = 700 + b * 40; y < 740 + b * 40; y++)
            for (int x = 100; x < 1100; x++) display.setPixel(x, y, bars[b]);
    for (int i = 0; i < DISPLAY_WIDTH; i++) for (int t = 0; t < 4; t++) {
        display.setPixel(i, t, Spectra6Color::BLACK);
        display.setPixel(i, DISPLAY_HEIGHT - 1 - t, Spectra6Color::BLACK);
    }
    for (int i = 0; i < DISPLAY_HEIGHT; i++) for (int t = 0; t < 4; t++) {
        display.setPixel(t, i, Spectra6Color::RED);
        display.setPixel(DISPLAY_WIDTH - 1 - t, i, Spectra6Color::BLUE);
    }
    for (int i = 0; i < 1200; i++) display.setPixel(i, i, Spectra6Color::GREEN);  // diagonal from top-left
    display.drawString(30, 30, "TOP LEFT", Spectra6Color::BLACK, 8);
    display.drawString(500, 1500, "BOTTOM", Spectra6Color::BLACK, 8);
    display.drawString(30, 400, "1200 X 1600 TEST", Spectra6Color::BLACK, 6);
    display.refresh();
    while (true) delay(1000);
}
#endif

void setup() {
    Serial.begin(115200);
    // Before anything touches the display power / battery divider pins: they
    // were latched LOW for deep sleep and ignore writes until released.
    DeviceApp::releaseSleepHolds();
#ifdef GDEB0709_TEST_PATTERN
    delay(1500);
    runTestPattern();
#endif

    if (!DeviceApp::wasDeepSleepWakeup()) {
        delay(2000);
    }

    setCpuFrequencyMhz(ACTIVE_CPU_FREQ_MHZ);

    rtcState.bootCount++;
    bool firstBoot = (rtcState.bootCount == 1);

    // Full banner/version/boot-count only once per device lifetime - every
    // other wake reprints just what's relevant to whatever mode it ends up
    // in (see runConfigMode() and DeviceApp::runNormalMode()'s own headers).
    if (firstBoot) {
        Serial.println("\n========================================");
        Serial.println("E-Ink Display Firmware (" BOARD_ID ")");
        Serial.printf("Version: %s\n", FIRMWARE_VERSION);
        Serial.println("========================================");
        Serial.printf("Boot count: %d\n", rtcState.bootCount);
    }
    DeviceApp::printWakeupReason(firstBoot);

    configManager.begin();
    configManager.ensureDeviceSecret();
    DeviceApp::ensureSharingKeyPair(configManager);

    otaHealth.begin();
    otaHealth.checkBootHealth();

    if (DeviceApp::checkConfigButton()) {
        runConfigMode();
        // runConfigMode never returns
    }

    if (configManager.getWifiSsid().length() == 0) {
        Serial.println("No WiFi credentials configured - entering config mode automatically");
        runConfigMode();
        // runConfigMode never returns
    }

    if (DeviceApp::runNormalMode(display, configManager, otaHealth, rtcState, runState) ==
        DeviceApp::NormalModeResult::NEEDS_PROVISIONING) {
        runConfigMode();
        // runConfigMode never returns
    }
}

void loop() {
    // This should never be reached due to deep sleep
    delay(1000);
}
