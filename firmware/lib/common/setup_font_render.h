#pragma once

#include <stddef.h>
#include <stdint.h>
#include <math.h>
#include "setup_font.h"

/**
 * Draws text from setup_font.h's signed-distance-field glyphs at any pixel
 * size: every destination pixel bilinearly samples the glyph's distance
 * bitmap and is "ink" when the sample is on the inside of the outline (>= 128).
 * That keeps curves smooth when a 56px-em glyph is scaled up several times,
 * with no font engine or per-size bitmaps on the device. Output is 1-bit by
 * design (the panels have six inks, no anti-aliasing) - the caller's `plot`
 * decides what colour a pixel gets, which is also how per-letter rainbow
 * colours and the optional outline work.
 *
 * Header-only and Display-agnostic (host tests render it into a plain buffer).
 * A character the generator didn't emit (outside the table, or not in
 * SCREEN_TEXT) has zero advance and no bitmap, so it's skipped - never an
 * out-of-bounds read.
 */
namespace SetupFont {

inline const Glyph* glyphFor(const Font& f, char c) {
    uint8_t u = (uint8_t)c;
    if (u < f.first || u > f.last) return nullptr;
    return &f.glyphs[u - f.first];
}

/** Advance of one glyph in pixels at `emPx`. */
inline float advancePx(const Font& f, char c, uint16_t emPx) {
    const Glyph* g = glyphFor(f, c);
    return g ? (g->adv4 / 4.0f) * emPx / f.em : 0.0f;
}

/** Width in pixels of `text` at `emPx` (sum of advances; no kerning). */
inline float textWidthPx(const Font& f, const char* text, uint16_t emPx) {
    float w = 0;
    for (const char* p = text; *p; p++) w += advancePx(f, *p, emPx);
    return w;
}

/** Largest em in [minEm, maxEm] at which `text` fits in `maxWidth` px. */
inline uint16_t fitEm(const Font& f, const char* text, float maxWidth, uint16_t maxEm, uint16_t minEm = 8) {
    float wAtEm = textWidthPx(f, text, f.em);  // width scales linearly with em
    if (wAtEm <= 0) return maxEm;
    float em = maxWidth * f.em / wAtEm;
    if (em > maxEm) em = maxEm;
    if (em < minEm) em = minEm;
    return (uint16_t)em;
}

inline float sampleSdf(const Glyph& g, const uint8_t* bmp, float u, float v) {
    // u, v in bitmap pixel-centre coordinates (pixel i is centred at i).
    int x0 = (int)floorf(u), y0 = (int)floorf(v);
    float fx = u - x0, fy = v - y0;
    auto at = [&](int x, int y) -> float {
        return (x < 0 || y < 0 || x >= g.w || y >= g.h) ? 0.0f : (float)bmp[(size_t)y * g.w + x];
    };
    float top = at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx;
    float bot = at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx;
    return top * (1 - fy) + bot * fy;
}

/**
 * Renders `text` with its pen starting at (penX, baselineY). For every ink
 * pixel calls plot(x, y, charIndex, isOutline); coordinates may be negative
 * or past the canvas (the caller's plot clips). When `outlinePx` > 0 a band
 * that wide around each glyph is reported first with isOutline = true (a
 * pixel is never reported as both), so a caller can ring a pale letter in a
 * dark ink.
 */
template <typename Plot>
void drawText(const Font& f, const char* text, float penX, float baselineY, uint16_t emPx, Plot&& plot,
              float outlinePx = 0) {
    const float s = (float)emPx / f.em;
    const float fillThresh = 128.0f;
    // Outline = glyph grown by outlinePx: lower the threshold by that many
    // destination pixels' worth of distance (SDF steps are 127/spread per em-px).
    const float outThresh = 128.0f - (outlinePx / s) * (127.0f / f.spread);
    int idx = 0;
    for (const char* p = text; *p; p++, idx++) {
        const Glyph* g = glyphFor(f, *p);
        if (!g) continue;
        if (g->w > 0 && g->h > 0) {
            const uint8_t* bmp = f.data + g->off;
            const float ox = penX + g->xoff * s;       // dest position of bitmap's left edge
            const float oy = baselineY + g->yoff * s;  // ... and top edge
            const int x0 = (int)floorf(ox - outlinePx), x1 = (int)ceilf(ox + g->w * s + outlinePx);
            const int y0 = (int)floorf(oy - outlinePx), y1 = (int)ceilf(oy + g->h * s + outlinePx);
            for (int y = y0; y < y1; y++) {
                const float v = (y + 0.5f - oy) / s - 0.5f;
                for (int x = x0; x < x1; x++) {
                    const float u = (x + 0.5f - ox) / s - 0.5f;
                    const float d = sampleSdf(*g, bmp, u, v);
                    if (d >= fillThresh) plot(x, y, idx, false);
                    else if (outlinePx > 0 && d >= outThresh) plot(x, y, idx, true);
                }
            }
        }
        penX += (g->adv4 / 4.0f) * s;
    }
}

}  // namespace SetupFont
