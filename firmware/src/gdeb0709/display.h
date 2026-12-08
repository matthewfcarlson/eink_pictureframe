#ifndef DISPLAY_H
#define DISPLAY_H

#include <Arduino.h>
#include <SPI.h>
#include "config.h"
#include "refresh_status.h"
#include "eink_text_display.h"

/**
 * Good Display GDEB0709E01 (7.09" Spectra 6, 1200x1600) driver.
 *
 * Two controllers share CLK/MOSI/DC. The buffer is native portrait,
 * row-major, 600 bytes per row: the master gets the left 300 bytes of every
 * row, the slave the right 300 bytes. Unlike the 13.3" EE02 driver there is
 * no transpose. Init values are Good Display's own GDEB0709E01 demo, not the
 * 13.3" values (they differ in many registers) - see display.cpp.
 *
 * Class name and interface match Spectra6Display / SixColor73Display so
 * device_app.h's template works unchanged.
 */
class Spectra6Display : public EinkTextDisplay<Spectra6Display, DISPLAY_WIDTH, DISPLAY_HEIGHT> {
public:
    Spectra6Display();

    bool begin();
    void loadImageData(const uint8_t* data, size_t length);
    void refresh();
    void sleep();

    uint8_t* getBuffer() { return buffer_; }
    size_t getBufferSize() { return BUFFER_SIZE; }

    // What the last refresh() looked like on the BUSY line (see
    // lib/common/refresh_status.h). Unknown until a refresh has run.
    RefreshStatus lastRefreshStatus() const { return lastRefreshStatus_; }

private:
    RefreshStatus lastRefreshStatus_ = RefreshStatus::Unknown;
    uint8_t* buffer_;
    bool spiInitialized_;

    void hardwareReset();
    void initializeDisplay();
    void transferData();
    void refreshScreen();
    bool waitUntilIdle(uint32_t timeoutMs);

    void spiBegin();
    void spiEnd();
    void csAll(uint8_t level);
    // One register write: DC low + cmd, DC high + data, with the given
    // chip-select mask held low for the duration.
    void writeReg(bool master, bool slave, uint8_t cmd, const uint8_t* data = nullptr, size_t len = 0);
};

namespace Spectra6Color {
    const uint8_t BLACK  = 0x00;
    const uint8_t WHITE  = 0x01;
    const uint8_t YELLOW = 0x02;
    const uint8_t RED    = 0x03;
    const uint8_t BLUE   = 0x05;
    const uint8_t GREEN  = 0x06;
}

#endif // DISPLAY_H
