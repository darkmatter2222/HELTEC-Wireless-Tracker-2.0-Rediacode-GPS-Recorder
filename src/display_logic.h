#pragma once
#include <stdint.h>
#include <string.h>

namespace lcd {
constexpr int W = 160, H = 80, Rows = 8, Pitch = W / 2;
static_assert(H % Rows == 0 && W % 2 == 0, "whole stripes and pixel pairs");
// Preserve the tracker panel's BGR color order.
constexpr uint16_t palette[16] = {0, 0xffff, 0x8c71, 0x07e0, 0x001f,
                                  0x053f, 0xffe0, 0x10a2, 0x041f};
struct Band { int x, width; };
struct Frame {
    uint8_t data[H][Pitch];
    void clear() { memset(data, 0, sizeof(data)); }
    void put(int x, int y, unsigned color) {
        if (unsigned(x) >= W || unsigned(y) >= H) return;
        auto& pair = data[y][x/2];
        const int shift = (x & 1) * 4;
        pair = (pair & ~(15 << shift)) | ((color & 15) << shift);
    }
    unsigned get(int x, int y) const {
        return (data[y][x/2] >> ((x & 1) * 4)) & 15;
    }
    // Compare against the last completed image, never the last requested image.
    Band dirty(const Frame* old, int y) const {
        if (!old) return {0,W};
        int left = Pitch, right = -1;
        for (int row = y; row < y + Rows; ++row) {
            for (int i = 0; i < Pitch; ++i) {
                if (data[row][i] == old->data[row][i]) continue;
                if (i < left) left = i;
                if (i > right) right = i;
            }
        }
        if (right < 0) return {0,0};
        return {2*left, 2*(right-left+1)};
    }
    void expand(Band b, int y, uint16_t* dest) const {
        for (int row = y; row < y + Rows; ++row)
            for (int x = b.x; x < b.x + b.width; ++x)
                *dest++ = palette[get(x,row)];
    }
};
}
