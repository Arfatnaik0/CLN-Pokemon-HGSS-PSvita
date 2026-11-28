#pragma once

#include "controls.h"
#include "ui.h"

namespace VitaDexPrompts {

// Recognize the aligned Search and Quit button artwork by palette-independent
// pixel relationships. Sliding pages and unrelated button bars pass through.
inline bool HasBar(const uint32_t* screen)
{
    const uint32_t* row = screen + 161 * 256;
    return row[18] == row[22] && row[18] != row[16] && row[23] != row[18] &&
           row[30] == row[16] && row[34] != row[16] &&
           row[217] != row[208] && row[223] != row[208];
}

inline void Draw(uint32_t* screen, const Controls::Bindings& bindings, bool byLabel)
{
    const uint32_t* row = screen + 161 * 256;
    const bool list = row[96] != row[80];
    const uint32_t ink = row[23];
    const uint32_t highlight = screen[162 * 256 + 23];
    auto button = [&](int center, int action) {
        const char* label = Controls::InputName(bindings.Pad(action, byLabel), Controls::PLAYSTATION);
        const int length = (int)std::strlen(label);
        const int scale = length == 1 ? 2 : 1;
        const int left = center - (6 * length - 1) * scale / 2;
        const int top = 163 - 7 * scale / 2;
        for (int y = 154; y <= 173; ++y)
        {
            uint32_t* dst = screen + y * 256;
            std::fill(dst + center - 15, dst + center + 15, dst[center - 20]);
        }
        for (int i = 0; i < length; ++i)
        {
            const uint8_t* glyph = Canvas::Glyph(label[i]);
            if (!glyph) continue;
            for (int y = 0; y < 7 * scale; ++y)
                for (int x = 0; x < 5 * scale; ++x)
                    if (glyph[y / scale] & (16 >> (x / scale)))
                    {
                        uint32_t* px = screen + (top + y) * 256 + left + i * 6 * scale + x;
                        px[257] = highlight;
                        *px = ink;
                    }
        }
    };
    button(32, Controls::Y);
    if (list) button(96, Controls::X);
    button(list ? 160 : 128, Controls::A);
    button(224, Controls::B);
}

}
