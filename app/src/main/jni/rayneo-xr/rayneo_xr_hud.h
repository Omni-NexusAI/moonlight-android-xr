#pragma once
// Compact head-locked 5x7 bitmap HUD layout for RayNeo X3 Pro additive display.
// Host-testable, zero GL dependencies: produces scissor rectangles in viewport pixels
// (OpenGL bottom-left origin).

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace rayneoxr {

struct HudRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

inline void glyphRows(char ch, uint8_t rows[7]) {
    const char c = char(std::toupper(static_cast<unsigned char>(ch)));
    static constexpr uint8_t kBlank[7] = {0, 0, 0, 0, 0, 0, 0};
    auto set = [&](uint8_t r0, uint8_t r1, uint8_t r2, uint8_t r3, uint8_t r4, uint8_t r5, uint8_t r6) {
        rows[0] = r0; rows[1] = r1; rows[2] = r2; rows[3] = r3;
        rows[4] = r4; rows[5] = r5; rows[6] = r6;
    };
    switch (c) {
        case 'A': set(0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11); return;
        case 'B': set(0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E); return;
        case 'C': set(0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E); return;
        case 'D': set(0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E); return;
        case 'E': set(0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F); return;
        case 'F': set(0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10); return;
        case 'G': set(0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F); return;
        case 'H': set(0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11); return;
        case 'I': set(0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E); return;
        case 'J': set(0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C); return;
        case 'K': set(0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11); return;
        case 'L': set(0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F); return;
        case 'M': set(0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11); return;
        case 'N': set(0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11); return;
        case 'O': set(0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E); return;
        case 'P': set(0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10); return;
        case 'Q': set(0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D); return;
        case 'R': set(0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11); return;
        case 'S': set(0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E); return;
        case 'T': set(0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04); return;
        case 'U': set(0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E); return;
        case 'V': set(0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04); return;
        case 'W': set(0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11); return;
        case 'X': set(0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11); return;
        case 'Y': set(0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04); return;
        case 'Z': set(0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F); return;
        case '0': set(0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E); return;
        case '1': set(0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E); return;
        case '2': set(0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F); return;
        case '3': set(0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E); return;
        case '4': set(0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02); return;
        case '5': set(0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E); return;
        case '6': set(0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E); return;
        case '7': set(0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08); return;
        case '8': set(0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E); return;
        case '9': set(0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C); return;
        case '.': set(0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C); return;
        case ':': set(0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00); return;
        case '-': set(0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00); return;
        case '/': set(0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10); return;
        case '[': set(0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E); return;
        case ']': set(0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E); return;
        case '+': set(0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00); return;
        case '%': set(0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13); return;
        default:
            for (int i = 0; i < 7; ++i) rows[i] = kBlank[i];
            return;
    }
}

inline void appendHudLine(std::vector<HudRect>& out,
                          const std::string& rawText,
                          int centerY,
                          int maxPixelScale,
                          int viewportW,
                          int viewportH) {
    if (rawText.empty() || viewportW <= 0 || viewportH <= 0) return;
    const size_t maxChars = 64;
    const std::string text = rawText.size() > maxChars ? rawText.substr(0, maxChars) : rawText;
    const int margin = std::max(8, viewportW / 24);
    const int availW = std::max(1, viewportW - 2 * margin);
    const int unitsW = int(text.size()) * 6 - 1;
    int scale = std::min(maxPixelScale, availW / std::max(1, unitsW));
    scale = std::max(1, scale);

    const int lineW = unitsW * scale;
    const int lineH = 7 * scale;
    const int startX = (viewportW - lineW) / 2;
    const int topY = std::clamp(centerY + lineH / 2, lineH, viewportH - 1);

    uint8_t rows[7];
    for (size_t i = 0; i < text.size(); ++i) {
        glyphRows(text[i], rows);
        const int gx = startX + int(i) * 6 * scale;
        for (int r = 0; r < 7; ++r) {
            const uint8_t bits = rows[r];
            if (!bits) continue;
            const int py = topY - (r + 1) * scale;
            if (py < 0 || py + scale > viewportH) continue;
            for (int col = 0; col < 5; ++col) {
                if ((bits & (1u << (4 - col))) == 0) continue;
                const int px = gx + col * scale;
                if (px < 0 || px + scale > viewportW) continue;
                out.push_back({px, py, scale, scale});
            }
        }
    }
}

inline std::vector<HudRect> buildHudLayout(const std::string& topLine,
                                           const std::string& centerLine,
                                           const std::string& bottomLine,
                                           int viewportW,
                                           int viewportH) {
    std::vector<HudRect> rects;
    if (viewportW <= 0 || viewportH <= 0) return rects;
    if (!topLine.empty()) {
        appendHudLine(rects, topLine, int(viewportH * 0.88f), 2, viewportW, viewportH);
    }
    if (!centerLine.empty()) {
        appendHudLine(rects, centerLine, viewportH / 2, 3, viewportW, viewportH);
    }
    if (!bottomLine.empty()) {
        appendHudLine(rects, bottomLine, int(viewportH * 0.12f), 2, viewportW, viewportH);
    }
    return rects;
}

}  // namespace rayneoxr
