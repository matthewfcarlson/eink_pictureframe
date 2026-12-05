#pragma once

#include <Arduino.h>
#include "setup_qr.h"

/**
 * Out-of-box "welcome" screen shown while the frame waits to be provisioned
 * over BLE (every board's showConfigModeScreen() calls this). A big QR code
 * for the provisioning page does the talking; the text is deliberately short
 * and centered because the only font we have is the 5x7 bitmap one
 * (uppercase, no lowercase) - scaled up it looks best when there's very
 * little of it and every line is sized to fit rather than hand-positioned.
 *
 * The QR is precomputed (setup_qr.h, regenerate with tools/gen_setup_qr.mjs),
 * so no encoder runs on the device.
 *
 * `Portrait` selects drawStringPortrait() (EE02/EE04: panel mounted rotated,
 * canvas is HEIGHT x WIDTH) vs plain drawString() (7.09" boards, driven in
 * native portrait). `canvasW`/`canvasH` are always the *upright* canvas size.
 */
namespace SetupScreen {

struct Colors {
    uint8_t background;
    uint8_t ink;     // QR + body text (must contrast with background)
    uint8_t accent;  // headline + QR finder squares
    uint8_t logo;    // heart in the middle of the QR
};

// Pixel width of `text` at `scale` (5px glyph + 1px gap per char, minus the
// trailing gap).
inline uint16_t textWidth(const String& text, uint8_t scale) {
    return text.length() == 0 ? 0 : (uint16_t)(text.length() * 6 * scale - scale);
}

// Largest scale in [1, maxScale] at which `text` fits in `maxWidth`.
inline uint8_t fitScale(const String& text, uint16_t maxWidth, uint8_t maxScale) {
    uint8_t s = maxScale;
    while (s > 1 && textWidth(text, s) > maxWidth) s--;
    return s;
}

template <typename Display, bool Portrait>
void drawCentered(Display& d, uint16_t canvasW, uint16_t y, const String& text,
                  uint8_t color, uint8_t scale) {
    uint16_t w = textWidth(text, scale);
    uint16_t x = w >= canvasW ? 0 : (canvasW - w) / 2;
    if (Portrait) d.drawStringPortrait(x, y, text, color, scale);
    else d.drawString(x, y, text, color, scale);
}

template <typename Display, bool Portrait>
void draw(Display& d, uint16_t canvasW, uint16_t canvasH, const String& mac, const Colors& c) {
    d.clear(c.background);

    const uint16_t margin = canvasW / 12;
    const uint16_t usableW = canvasW - 2 * margin;
    // Text height unit: one font pixel at the headline's scale; everything
    // else is expressed against canvas size so all boards share this layout.
    auto cen = [&](uint16_t y, const String& t, uint8_t color, uint8_t maxScale) {
        drawCentered<Display, Portrait>(d, canvasW, y, t, color, fitScale(t, usableW, maxScale));
    };
    auto scaleFor = [&](const String& t, uint8_t maxScale) { return fitScale(t, usableW, maxScale); };

    // Headline.
    const String title = "WELCOME";
    const uint8_t titleScale = scaleFor(title, canvasW / 60 + 3);
    uint16_t y = canvasH / 14;
    cen(y, title, c.accent, titleScale);
    y += 9 * titleScale + canvasH / 30;

    // Sub-headline: two short lines at one shared scale (the font has no
    // apostrophe or lowercase, so keep the wording plain).
    const String sub1 = "SET UP YOUR";
    const String sub2 = "PICTURE FRAME";
    const uint8_t s1 = scaleFor(sub1, canvasW / 80 + 1), s2 = scaleFor(sub2, canvasW / 80 + 1);
    const uint8_t subScale = s1 < s2 ? s1 : s2;
    cen(y, sub1, c.ink, subScale);
    y += 9 * subScale;
    cen(y, sub2, c.ink, subScale);
    y += 9 * subScale + canvasH / 24;

    // QR code. A 3-module quiet zone is enough on a clean white card (the
    // spec's 4 costs size on EE04's small canvas).
    const uint8_t quiet = 3;
    const uint16_t modulesWithQuiet = SetupQr::MODULES + 2 * quiet;
    uint16_t maxQrPx = (uint16_t)(canvasW * 78 / 100);
    const uint16_t availH = canvasH * 68 / 100 - y;  // keep room for captions below
    if (maxQrPx > availH) maxQrPx = availH;
    uint16_t module = maxQrPx / modulesWithQuiet;
    if (module < 1) module = 1;
    const uint16_t side = module * modulesWithQuiet;
    const uint16_t qx = (canvasW - side) / 2;
    const uint16_t qy = y;
    auto put = [&](uint16_t px, uint16_t py, uint8_t color) {
        if (Portrait) d.setPixelPortrait(qx + px, qy + py, color);
        else d.setPixel(qx + px, qy + py, color);
    };
    // Whole quiet-zone-inclusive square starts as background.
    for (uint16_t py = 0; py < side; py++)
        for (uint16_t px = 0; px < side; px++) put(px, py, c.background);

    // Data modules as round dots (the heart/finder areas are handled below).
    const float rDot = module * 0.5f;
    for (uint8_t mr = 0; mr < SetupQr::MODULES; mr++) {
        for (uint8_t mc = 0; mc < SetupQr::MODULES; mc++) {
            if (!SetupQr::isDark(mr, mc) || SetupQr::inFinder(mr, mc)) continue;
            const uint16_t x0 = (mc + quiet) * module, y0 = (mr + quiet) * module;
            for (uint16_t dy = 0; dy < module; dy++)
                for (uint16_t dx = 0; dx < module; dx++) {
                    float fx = dx + 0.5f - rDot, fy = dy + 0.5f - rDot;
                    if (fx * fx + fy * fy <= rDot * rDot) put(x0 + dx, y0 + dy, c.ink);
                }
        }
    }

    // Finder patterns: rounded 7x7 ring + rounded 3x3 core, in the accent
    // colour. (Corners of the ring are rounded; the 1:1:3:1:1 proportions that
    // decoders look for are kept.)
    auto roundedIn = [&](float px, float py, float x0, float y0, float size, float radius) {
        // px/py/x0/y0/size/radius in module units.
        float cx = px < x0 + radius ? x0 + radius : (px > x0 + size - radius ? x0 + size - radius : px);
        float cy = py < y0 + radius ? y0 + radius : (py > y0 + size - radius ? y0 + size - radius : py);
        float ex = px - cx, ey = py - cy;
        return px >= x0 && px <= x0 + size && py >= y0 && py <= y0 + size && ex * ex + ey * ey <= radius * radius;
    };
    const uint8_t hi = SetupQr::MODULES - 7;
    const uint8_t fr[3] = {0, 0, hi}, fc[3] = {0, hi, 0};
    for (uint8_t f = 0; f < 3; f++) {
        for (uint16_t dy = 0; dy < 7 * module; dy++)
            for (uint16_t dx = 0; dx < 7 * module; dx++) {
                float px = (dx + 0.5f) / module, py = (dy + 0.5f) / module;
                bool ring = roundedIn(px, py, 0, 0, 7, 2.0f) && !roundedIn(px, py, 1, 1, 5, 1.2f);
                bool core = roundedIn(px, py, 2, 2, 3, 0.9f);
                if (ring || core)
                    put((fc[f] + quiet) * module + dx, (fr[f] + quiet) * module + dy, c.accent);
            }
    }

    // Logo in the cleared centre.
    for (uint8_t lr = 0; lr < SetupQr::LOGO_SIZE; lr++)
        for (uint8_t lc = 0; lc < SetupQr::LOGO_SIZE; lc++) {
            if (!SetupQr::logoOn(lr, lc)) continue;
            const uint16_t x0 = (SetupQr::LOGO_X + lc + quiet) * module;
            const uint16_t y0 = (SetupQr::LOGO_Y + lr + quiet) * module;
            for (uint16_t dy = 0; dy < module; dy++)
                for (uint16_t dx = 0; dx < module; dx++) put(x0 + dx, y0 + dy, c.logo);
        }
    y = qy + side + canvasH / 40;

    // Call to action + the URL as a fallback for anyone who can't scan.
    cen(y, "SCAN WITH YOUR PHONE", c.accent, canvasW / 90 + 1);
    y += 9 * scaleFor("SCAN WITH YOUR PHONE", canvasW / 90 + 1) + canvasH / 60;
    const String url = SetupQr::URL_TEXT;
    cen(y, url, c.ink, canvasW / 150 + 1);
    y += 9 * scaleFor(url, canvasW / 150 + 1) + canvasH / 30;

    // Device id pinned to the bottom, small and quiet.
    const String id = "DEVICE " + mac;
    const uint8_t idScale = scaleFor(id, canvasW / 200 + 1);
    cen(canvasH - margin / 2 - 7 * idScale, id, c.ink, idScale);
}

}  // namespace SetupScreen
