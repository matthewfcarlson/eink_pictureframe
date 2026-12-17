#ifndef BATTERY_ICON_H
#define BATTERY_ICON_H

#include <stdint.h>

/**
 * A small "battery nearly empty" badge drawn over the top-right corner of the
 * frame's last image before its final refresh (see battery_guard.h): a white
 * plate so it reads on any photo, a black battery outline with a nub, and a
 * thin red sliver of charge. Sized from the upright canvas width, so it's the
 * same share of the frame on every board.
 *
 * Draws in the upright (as-mounted) orientation: setPixelPortrait() on boards
 * mounted rotated (DISPLAY_MOUNTED_ROTATED, e.g. EE02/EE04), plain setPixel()
 * on natively portrait ones (GDEB0709). Uses the palette codes every board
 * shares (black 0x00, white 0x01, red 0x03).
 *
 * Each board's config.h must be included before this header.
 */
namespace BatteryIcon {

constexpr uint8_t BLACK = 0x00;
constexpr uint8_t WHITE = 0x01;
constexpr uint8_t RED = 0x03;

#if DISPLAY_MOUNTED_ROTATED
constexpr uint16_t CANVAS_W = DISPLAY_HEIGHT;
constexpr uint16_t CANVAS_H = DISPLAY_WIDTH;
#else
constexpr uint16_t CANVAS_W = DISPLAY_WIDTH;
constexpr uint16_t CANVAS_H = DISPLAY_HEIGHT;
#endif

template <typename DisplayT>
inline void put(DisplayT& d, int x, int y, uint8_t color) {
    if (x < 0 || y < 0 || x >= CANVAS_W || y >= CANVAS_H) return;
#if DISPLAY_MOUNTED_ROTATED
    d.setPixelPortrait(static_cast<uint16_t>(x), static_cast<uint16_t>(y), color);
#else
    d.setPixel(static_cast<uint16_t>(x), static_cast<uint16_t>(y), color);
#endif
}

template <typename DisplayT>
inline void fillRect(DisplayT& d, int x, int y, int w, int h, uint8_t color) {
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++) put(d, xx, yy, color);
}

template <typename DisplayT>
inline void draw(DisplayT& d) {
    const int bodyW = CANVAS_W / 12;              // EE02 100px, EE04 40px
    const int bodyH = bodyW / 2;
    const int stroke = bodyW / 16 > 2 ? bodyW / 16 : 2;
    const int nubW = stroke * 2;
    const int nubH = bodyH / 2;
    const int pad = stroke * 3;                   // white plate around the battery
    const int margin = CANVAS_W / 40;

    const int plateW = pad + bodyW + nubW + pad;
    const int plateH = pad + bodyH + pad;
    const int plateX = CANVAS_W - margin - plateW;
    const int plateY = margin;
    const int bx = plateX + pad;
    const int by = plateY + pad;

    fillRect(d, plateX, plateY, plateW, plateH, WHITE);
    // Outline: four strokes, then the nub on the right.
    fillRect(d, bx, by, bodyW, stroke, BLACK);
    fillRect(d, bx, by + bodyH - stroke, bodyW, stroke, BLACK);
    fillRect(d, bx, by, stroke, bodyH, BLACK);
    fillRect(d, bx + bodyW - stroke, by, stroke, bodyH, BLACK);
    fillRect(d, bx + bodyW, by + (bodyH - nubH) / 2, nubW, nubH, BLACK);
    // Nearly empty: a red sliver at the left, one gap of white inside the outline.
    const int inset = stroke * 2;
    fillRect(d, bx + inset, by + inset, (bodyW - 2 * inset) / 6 + 1, bodyH - 2 * inset, RED);
}

}  // namespace BatteryIcon

#endif  // BATTERY_ICON_H
