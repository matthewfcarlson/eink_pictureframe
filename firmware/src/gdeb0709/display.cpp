#include "display.h"

// Init values from Good Display's GDEB0709E01 demo (GDEB0709E01.cpp). These
// differ from the 13.3" EE02 driver in most registers (PSR, DCDC/0xA4/0xA5,
// PLL, POFS, boost, 0x74), so this is a separate driver rather than a
// parameterized src/ee02/display.cpp.
static const uint8_t PSR_V[]       = {0xDF, 0x6B};
static const uint8_t PWR_V[]       = {0x0F, 0x00, 0x28, 0x2C, 0x28, 0x38};
static const uint8_t POF_V[]       = {0x01};   // data byte sent with POF (0x02)
static const uint8_t POFS_M_V[]    = {0x00, 0xC0, 0x03, 0xA8};
static const uint8_t POFS_S_V[]    = {0x00, 0xC0, 0x03, 0x9A};
static const uint8_t DRF_V[]       = {0x00};
static const uint8_t PLL_V[]       = {0x08};
static const uint8_t CDI_V[]       = {0x37};
static const uint8_t TCON_V[]      = {0x03, 0x03};
static const uint8_t TRES_V[]      = {0x04, 0xB0, 0x03, 0x20};  // 1200 / 800 per controller
static const uint8_t CMD66_V[]     = {0x49, 0x55, 0x13, 0x5D, 0x05, 0x10};
static const uint8_t EN_BUF_V[]    = {0x07};
static const uint8_t CCSET_V[]     = {0x01};
static const uint8_t PWS_V[]       = {0x22};
static const uint8_t AN_TM_V[]     = {0x00, 0x0C, 0x0C, 0xD9, 0xDD, 0xDD, 0x15, 0x15, 0x55};
static const uint8_t AGID_V[]      = {0x10};
static const uint8_t CMDA4_V[]     = {0x03, 0x00, 0x01, 0x03, 0x00, 0x03, 0x00, 0x00, 0x00};
static const uint8_t DCDC_V[]      = {0x44, 0x54, 0x00};
static const uint8_t BTST_P_V[]    = {0xE0, 0x20};
static const uint8_t BOOST_VDDP_V[] = {0x01};
static const uint8_t BTST_N_V[]    = {0xE0, 0x20};
static const uint8_t BUCK_VDDN_V[] = {0x01};
static const uint8_t TFT_VCOM_V[]  = {0x02};
static const uint8_t SLEEP_V[]     = {0xA5};

static const uint32_t SIDE_BYTES = DISPLAY_WIDTH / 4;   // 300: half a row at 4bpp
static const uint32_t ROW_BYTES  = DISPLAY_WIDTH / 2;   // 600

Spectra6Display::Spectra6Display() : buffer_(nullptr), spiInitialized_(false) {}

bool Spectra6Display::begin() {
    Serial.println("GDEB0709: Initializing display...");

    if (buffer_ == nullptr) {
        if (psramFound()) buffer_ = (uint8_t*)ps_malloc(BUFFER_SIZE);
        if (buffer_ == nullptr) buffer_ = (uint8_t*)malloc(BUFFER_SIZE);
        if (buffer_ == nullptr) {
            Serial.println("GDEB0709: ERROR - failed to allocate frame buffer");
            return false;
        }
    }
    memset(buffer_, 0x11, BUFFER_SIZE);  // white

    pinMode(PIN_CS_MASTER, OUTPUT);
    pinMode(PIN_CS_SLAVE, OUTPUT);
    pinMode(PIN_DC, OUTPUT);
    pinMode(PIN_RESET, OUTPUT);
    pinMode(PIN_BUSY, INPUT);
    pinMode(PIN_POWER, OUTPUT);
    csAll(HIGH);
    digitalWrite(PIN_DC, HIGH);
    digitalWrite(PIN_RESET, HIGH);
    digitalWrite(PIN_POWER, HIGH);
    delay(10);

    hardwareReset();
    initializeDisplay();
    return true;
}

void Spectra6Display::loadImageData(const uint8_t* data, size_t length) {
    if (buffer_ == nullptr || data == nullptr) return;
    memcpy(buffer_, data, length > BUFFER_SIZE ? BUFFER_SIZE : length);
}

void Spectra6Display::refresh() {
    Serial.println("GDEB0709: Starting refresh...");
    lastRefreshStatus_ = RefreshStatus::Unknown;
    uint32_t t0 = millis();
    // Re-init each refresh, like the other boards (the controller is powered
    // down / asleep between refreshes).
    hardwareReset();
    initializeDisplay();
    transferData();
    refreshScreen();
    sleep();
    Serial.printf("GDEB0709: Refresh complete in %lu ms\n", millis() - t0);
}

void Spectra6Display::sleep() {
    writeReg(true, true, 0x07, SLEEP_V, sizeof(SLEEP_V));  // deep sleep (as src/ee02)
    delay(20);
#ifdef DISPLAY_POWER_CUT_AFTER_REFRESH
    digitalWrite(PIN_POWER, LOW);
#endif
}

// ---------------------------------------------------------------------------

void Spectra6Display::hardwareReset() {
    digitalWrite(PIN_POWER, HIGH);
    // Good Display's demo pulses reset twice with 30 ms steps.
    for (int i = 0; i < 2; i++) {
        digitalWrite(PIN_RESET, HIGH); delay(30);
        digitalWrite(PIN_RESET, LOW);  delay(30);
    }
    digitalWrite(PIN_RESET, HIGH); delay(30);
    waitUntilIdle(2000);
}

bool Spectra6Display::waitUntilIdle(uint32_t timeoutMs) {
    uint32_t start = millis();
    while (digitalRead(PIN_BUSY) == LOW) {   // LOW = busy
        delay(10);
        if (millis() - start > timeoutMs) {
            Serial.println("GDEB0709: wait timeout");
            return false;
        }
    }
    delay(20);
    return true;
}

void Spectra6Display::spiBegin() {
    if (!spiInitialized_) {
        SPI.begin(PIN_SPI_CLK, -1, PIN_SPI_MOSI, -1);
        spiInitialized_ = true;
    }
    SPI.beginTransaction(SPISettings(10000000, MSBFIRST, SPI_MODE0));
}

void Spectra6Display::spiEnd() { SPI.endTransaction(); }

void Spectra6Display::csAll(uint8_t level) {
    digitalWrite(PIN_CS_MASTER, level);
    digitalWrite(PIN_CS_SLAVE, level);
}

void Spectra6Display::writeReg(bool master, bool slave, uint8_t cmd, const uint8_t* data, size_t len) {
    spiBegin();
    if (master) digitalWrite(PIN_CS_MASTER, LOW);
    if (slave)  digitalWrite(PIN_CS_SLAVE, LOW);
    digitalWrite(PIN_DC, LOW);
    SPI.transfer(cmd);
    if (len > 0 && data != nullptr) {
        digitalWrite(PIN_DC, HIGH);
        SPI.writeBytes(data, len);
    }
    csAll(HIGH);
    spiEnd();
}

void Spectra6Display::initializeDisplay() {
    // Order follows GDEB0709E01_Init() in Good Display's demo exactly.
    writeReg(true,  false, 0x74, AN_TM_V, sizeof(AN_TM_V));
    writeReg(true,  true,  0xF0, CMD66_V, sizeof(CMD66_V));
    writeReg(true,  true,  0x00, PSR_V,   sizeof(PSR_V));
    writeReg(true,  false, 0xA5, DCDC_V,  sizeof(DCDC_V));
    writeReg(true,  true,  0x30, PLL_V,   sizeof(PLL_V));
    writeReg(true,  true,  0x50, CDI_V,   sizeof(CDI_V));
    writeReg(true,  true,  0x60, TCON_V,  sizeof(TCON_V));
    writeReg(true,  false, 0x03, POFS_M_V, sizeof(POFS_M_V));
    writeReg(false, true,  0x03, POFS_S_V, sizeof(POFS_S_V));
    writeReg(true,  true,  0x86, AGID_V,  sizeof(AGID_V));
    writeReg(true,  true,  0xE3, PWS_V,   sizeof(PWS_V));
    writeReg(true,  true,  0xE0, CCSET_V, sizeof(CCSET_V));
    writeReg(true,  true,  0x61, TRES_V,  sizeof(TRES_V));
    writeReg(true,  false, 0xA4, CMDA4_V, sizeof(CMDA4_V));
    writeReg(true,  false, 0x01, PWR_V,   sizeof(PWR_V));
    writeReg(true,  false, 0xB6, EN_BUF_V, sizeof(EN_BUF_V));
    writeReg(true,  false, 0x06, BTST_P_V, sizeof(BTST_P_V));
    writeReg(true,  false, 0xB7, BOOST_VDDP_V, sizeof(BOOST_VDDP_V));
    writeReg(true,  false, 0x05, BTST_N_V, sizeof(BTST_N_V));
    writeReg(true,  false, 0xB0, BUCK_VDDN_V, sizeof(BUCK_VDDN_V));
    writeReg(true,  false, 0xB1, TFT_VCOM_V, sizeof(TFT_VCOM_V));
    Serial.println("GDEB0709: init complete");
}

void Spectra6Display::transferData() {
    uint32_t t0 = millis();
    // One DTM (0x10) per controller, CS held low across all 1600 rows; the
    // master takes the left half of each row, the slave the right half.
    for (int pass = 0; pass < 2; pass++) {
        const uint8_t csPin = pass == 0 ? PIN_CS_MASTER : PIN_CS_SLAVE;
        const uint32_t colOffset = pass == 0 ? 0 : SIDE_BYTES;

        spiBegin();
        digitalWrite(csPin, LOW);
        digitalWrite(PIN_DC, LOW);
        SPI.transfer(0x10);
        digitalWrite(PIN_DC, HIGH);
        for (uint16_t row = 0; row < DISPLAY_HEIGHT; row++) {
            SPI.writeBytes(buffer_ + (size_t)row * ROW_BYTES + colOffset, SIDE_BYTES);
            if ((row & 0x7F) == 0) yield();
        }
        digitalWrite(csPin, HIGH);
        spiEnd();
    }
    Serial.printf("GDEB0709: data transfer %lu ms\n", millis() - t0);
}

void Spectra6Display::refreshScreen() {
    writeReg(true, true, 0x04);                       // PON
    waitUntilIdle(5000);
    delay(50);
    writeReg(true, true, 0x12, DRF_V, sizeof(DRF_V)); // refresh
    // Passive check: did BUSY ever assert? (no panel = it never does)
    uint32_t busyMs = 0;
    lastRefreshStatus_ = observeRefreshBusy(PIN_BUSY, 60000, &busyMs);
    Serial.printf("GDEB0709: refresh busy %lu ms (%s)\n", busyMs,
                  refreshStatusName(lastRefreshStatus_) ? refreshStatusName(lastRefreshStatus_) : "?");
    writeReg(true, true, 0x02, POF_V, sizeof(POF_V)); // POF
    uint32_t p0 = millis();
    bool ok = waitUntilIdle(30000);  // vendor demo waits unbounded
    Serial.printf("GDEB0709: POF busy %s after %lu ms\n", ok ? "released" : "STILL LOW", millis() - p0);
}
