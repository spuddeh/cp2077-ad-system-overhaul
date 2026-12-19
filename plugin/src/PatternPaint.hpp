// Paints the test pattern into a picture's own pixels, in the game's memory, before they go to the graphics card.
// Pictures are BC1, or BC7, or BC3 for the district pictures: 4 x 4 blocks, every mip one after the other.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>
#include <vector>
#include <iterator>
#include <unordered_map>

namespace pattern
{
struct PatternScreen
{
    uint64_t path;
    uint16_t left, top, right, bottom;
    uint8_t kind; // 0 stand-in, 1 district picture, 2 printed picture
};
#include "PatternArt.inc"
#include "PatternScreens.inc"

constexpr int kStreaksSize = 128, kSymbolSize = 256;
struct Rgb
{
    float r = 0, g = 0, b = 0;
};

// The art at (u, v), smoothed between its pixels. Writes aChannels values, the colour weighted by the alpha when there is one.
template<int aChannels>
inline void Sample(const uint8_t* aArt, int aSize, float aU, float aV, float (&aOut)[4])
{
    const float x = std::clamp(aU * aSize - 0.5f, 0.0f, aSize - 1.001f), y = std::clamp(aV * aSize - 0.5f, 0.0f, aSize - 1.001f);
    const int x0 = static_cast<int>(x), y0 = static_cast<int>(y);
    const float fx = x - x0, fy = y - y0, weight[4] = {(1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy};
    const uint8_t* first = aArt + (y0 * aSize + x0) * aChannels;
    const uint8_t* texel[4] = {first, first + aChannels, first + aSize * aChannels, first + (aSize + 1) * aChannels};
    for (float& v : aOut)
    {
        v = 0;
    }
    for (int k = 0; k < 4; ++k)
    {
        const float a = aChannels == 4 ? weight[k] * texel[k][3] / 255.0f : weight[k];
        aOut[0] += texel[k][0] * a;
        aOut[1] += texel[k][1] * a;
        aOut[2] += texel[k][2] * a;
        aOut[3] += a;
    }
}

// The still pattern at (u, v) of a screen aWidth by aHeight: streaks over the whole screen, a blue band, the symbol in the middle.
inline Rgb Pattern(float aU, float aV, float aWidth, float aHeight)
{
    const float big = std::max(aWidth, aHeight) * 1.1f, small = std::min(aWidth, aHeight) * 0.94f;
    float s[4];
    Sample<3>(kPatternStreaks, kStreaksSize, 0.5f + (aU - 0.5f) * aWidth / big, 0.5f + (aV - 0.5f) * aHeight / big, s);
    Rgb c{s[0], s[1], s[2]};
    if (aU > 0.70f && aU < 0.86f)
    {
        c = {c.r * 0.6f + 20, c.g * 0.6f + 20, c.b * 0.6f + 100};
    }
    const float x = 0.5f + (aU - 0.5f) * aWidth / small, y = 0.5f + (aV - 0.5f) * aHeight / small;
    if (x >= 0 && x < 1 && y >= 0 && y < 1)
    {
        Sample<4>(kPatternSymbol, kSymbolSize, x, y, s);
        c = {c.r * (1 - s[3]) + s[0], c.g * (1 - s[3]) + s[1], c.b * (1 - s[3]) + s[2]};
    }
    return c;
}

inline Rgb From565(uint16_t aColour)
{
    return {(aColour >> 11) * 255 / 31.0f, (aColour >> 5 & 63) * 255 / 63.0f, (aColour & 31) * 255 / 31.0f};
}
inline uint16_t To565(const Rgb& aColour)
{
    const auto q = [](float v, float n) { return static_cast<uint16_t>(std::clamp(v, 0.0f, 255.0f) * n / 255 + 0.5f); };
    return static_cast<uint16_t>(q(aColour.r, 31) << 11 | q(aColour.g, 63) << 5 | q(aColour.b, 31));
}

inline void Palette(uint16_t aFirst, uint16_t aSecond, bool aFour, Rgb (&aOut)[4])
{
    const Rgb a = From565(aFirst), b = From565(aSecond);
    const auto mix = [&](float t) { return Rgb{a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; };
    aOut[0] = a;
    aOut[1] = b;
    aOut[2] = mix(aFour ? 1 / 3.0f : 0.5f);
    aOut[3] = aFour ? mix(2 / 3.0f) : Rgb{};
}

inline void Decode(const uint8_t* aBlock, bool aBc3, Rgb (&aOut)[16])
{
    uint16_t c[2];
    uint32_t bits;
    std::memcpy(c, aBlock, 4);
    std::memcpy(&bits, aBlock + 4, 4);
    Rgb p[4];
    Palette(c[0], c[1], aBc3 || c[0] > c[1], p);
    for (int i = 0; i < 16; ++i)
    {
        aOut[i] = p[bits >> (2 * i) & 3];
    }
}

// Ends of the block's longest colour channel spread, then the nearest of the four colours between them.
inline void Encode(uint8_t* aBlock, const Rgb (&aIn)[16])
{
    Rgb lo{255, 255, 255}, hi{};
    for (const Rgb& c : aIn)
    {
        lo = {std::min(lo.r, c.r), std::min(lo.g, c.g), std::min(lo.b, c.b)};
        hi = {std::max(hi.r, c.r), std::max(hi.g, c.g), std::max(hi.b, c.b)};
    }
    const float dr = hi.r - lo.r, dg = hi.g - lo.g, db = hi.b - lo.b;
    const auto along = [&](const Rgb& c) { return dr >= dg && dr >= db ? c.r : dg >= db ? c.g : c.b; };
    const auto [first, last] = std::minmax_element(std::begin(aIn), std::end(aIn), [&](const Rgb& a, const Rgb& b) { return along(a) < along(b); });
    uint16_t c0 = To565(*last), c1 = To565(*first);
    if (c0 < c1)
    {
        std::swap(c0, c1);
    }
    uint32_t bits = 0;
    if (c0 != c1)
    {
        Rgb p[4];
        Palette(c0, c1, true, p);
        for (int i = 0; i < 16; ++i)
        {
            float best = 1e9f;
            uint32_t pick = 0;
            for (uint32_t k = 0; k < 4; ++k)
            {
                const float r = aIn[i].r - p[k].r, g = aIn[i].g - p[k].g, b = aIn[i].b - p[k].b, d = r * r + g * g + b * b;
                if (d < best)
                {
                    best = d;
                    pick = k;
                }
            }
            bits |= pick << (2 * i);
        }
    }
    std::memcpy(aBlock, &c0, 2);
    std::memcpy(aBlock + 2, &c1, 2);
    std::memcpy(aBlock + 4, &bits, 4);
}

// One BC7 block in mode 6: two opaque end colours of 7 bits a channel and a shared low bit, and 16 steps between them.
inline void EncodeBc7(uint8_t* aBlock, const Rgb (&aIn)[16])
{
    Rgb lo{255, 255, 255}, hi{};
    for (const Rgb& c : aIn)
    {
        lo = {std::min(lo.r, c.r), std::min(lo.g, c.g), std::min(lo.b, c.b)};
        hi = {std::max(hi.r, c.r), std::max(hi.g, c.g), std::max(hi.b, c.b)};
    }
    const float dr = hi.r - lo.r, dg = hi.g - lo.g, db = hi.b - lo.b;
    const auto along = [&](const Rgb& c) { return dr >= dg && dr >= db ? c.r : dg >= db ? c.g : c.b; };
    const auto [first, last] = std::minmax_element(std::begin(aIn), std::end(aIn), [&](const Rgb& a, const Rgb& b) { return along(a) < along(b); });
    Rgb from = *first, to = *last;
    const auto steps = [&](int (&aOut)[16]) {
        const float r = to.r - from.r, g = to.g - from.g, b = to.b - from.b, length = std::max(r * r + g * g + b * b, 1.0f);
        for (int i = 0; i < 16; ++i)
        {
            const float t = ((aIn[i].r - from.r) * r + (aIn[i].g - from.g) * g + (aIn[i].b - from.b) * b) / length;
            aOut[i] = std::clamp(static_cast<int>(t * 15 + 0.5f), 0, 15);
        }
    };
    int index[16];
    steps(index);
    if (index[0] > 7) // the first pixel's step has 3 bits
    {
        std::swap(from, to);
        steps(index);
        index[0] = std::min(index[0], 7);
    }
    uint64_t bits[2] = {};
    int at = 0;
    const auto put = [&](uint32_t aValue, int aCount) {
        for (int k = 0; k < aCount; ++k, ++at)
        {
            bits[at / 64] |= static_cast<uint64_t>(aValue >> k & 1) << (at % 64);
        }
    };
    const auto seven = [](float v) { return static_cast<uint32_t>(std::clamp((v - 1) / 2 + 0.5f, 0.0f, 127.0f)); };
    put(1u << 6, 7);
    for (const uint32_t v : {seven(from.r), seven(to.r), seven(from.g), seven(to.g), seven(from.b), seven(to.b), 127u, 127u})
    {
        put(v, 7);
    }
    put(3, 2);
    for (int i = 0; i < 16; ++i)
    {
        put(static_cast<uint32_t>(index[i]), i ? 4 : 3);
    }
    std::memcpy(aBlock, bits, 16);
}

// Paints every screen area of the picture with this path hash. Returns the areas painted, 0 for a picture that is not in the table,
// -1 when its data is not the size its format gives.
inline int Paint(uint64_t aPath, uint8_t* aData, uint32_t aSize, uint32_t aWidth, uint32_t aHeight, uint32_t aMips)
{
    static const std::unordered_multimap<uint64_t, const PatternScreen*> screens = [] {
        std::unordered_multimap<uint64_t, const PatternScreen*> map;
        for (const PatternScreen& s : kPatternScreens)
        {
            map.emplace(s.path, &s);
        }
        return map;
    }();
    const auto [from, to] = screens.equal_range(aPath);
    if (from == to)
    {
        return 0;
    }
    const bool bc3 = from->second->kind == 1;
    const auto mipBlocks = [&](uint32_t m) { return ((std::max(aWidth >> m, 1u) + 3) / 4) * ((std::max(aHeight >> m, 1u) + 3) / 4); };
    uint32_t blocks = 0;
    for (uint32_t m = 0; m < aMips; ++m)
    {
        blocks += mipBlocks(m);
    }
    const bool bc7 = !bc3 && aSize == blocks * 16;
    const uint32_t blockSize = bc3 || bc7 ? 16 : 8;
    const auto mipSize = [&](uint32_t m) { return mipBlocks(m) * blockSize; };
    if (!aData || !aWidth || !aHeight || blocks * blockSize != aSize)
    {
        return -1;
    }
    const float bright = from->second->kind ? 1.0f : 0.6f; // the game's baked ads are dimmer than the live ones
    // Printed pictures covered whole are alike at one size: the first is painted, the others copy it.
    const PatternScreen& only = *from->second;
    const bool whole = only.kind == 2 && !only.left && !only.top && only.right == 65535 && only.bottom == 65535;
    static std::mutex wholeMutex;
    static std::map<std::tuple<uint32_t, uint32_t, uint32_t>, std::vector<uint8_t>> wholes;
    std::unique_lock<std::mutex> lock(wholeMutex, std::defer_lock);
    std::vector<uint8_t>* keep = nullptr;
    if (whole)
    {
        lock.lock();
        keep = &wholes[{aWidth, aHeight, aSize}];
        if (!keep->empty())
        {
            std::memcpy(aData, keep->data(), aSize);
            return 1;
        }
    }
    int painted = 0;
    for (auto it = from; it != to; ++it, ++painted)
    {
        const PatternScreen& s = *it->second;
        uint8_t* level = aData;
        for (uint32_t m = 0; m < aMips; level += mipSize(m), ++m)
        {
            const int w = static_cast<int>(std::max(aWidth >> m, 1u)), h = static_cast<int>(std::max(aHeight >> m, 1u)), across = (w + 3) / 4;
            const float x0 = s.left * w / 65535.0f, y0 = s.top * h / 65535.0f, x1 = s.right * w / 65535.0f, y1 = s.bottom * h / 65535.0f;
            const float wide = (s.right - s.left) * static_cast<float>(aWidth), high = (s.bottom - s.top) * static_cast<float>(aHeight);
            const int n = std::clamp(static_cast<int>(128 / std::max(std::min(x1 - x0, y1 - y0), 1.0f)), 1, 2); // samples a side
            const int same = std::min(x1 - x0, y1 - y0) >= 300 ? 2 : 1; // pixels a side that take one colour
            for (int by = static_cast<int>(y0) / 4; by * 4 < y1 && by * 4 < h; ++by)
            {
                for (int bx = static_cast<int>(x0) / 4; bx * 4 < x1 && bx * 4 < w; ++bx)
                {
                    uint8_t* block = level + (by * across + bx) * blockSize;
                    uint8_t* colour = block + (bc3 ? 8 : 0);
                    Rgb px[16];
                    const bool inside = bx * 4 + 0.5f >= x0 && bx * 4 + 3.5f <= x1 && by * 4 + 0.5f >= y0 && by * 4 + 3.5f <= y1;
                    if (bc7) // never read back: blocks across the edge of the area stay as they are
                    {
                        if (!inside)
                        {
                            continue;
                        }
                    }
                    else if (!inside)
                    {
                        Decode(colour, bc3, px);
                    }
                    for (int i = 0; i < 16; ++i)
                    {
                        if (same == 2 && inside && (i & 1 || i & 4))
                        {
                            px[i] = px[i & ~5];
                            continue;
                        }
                        const float x = bx * 4.0f + i % 4, y = by * 4.0f + i / 4;
                        if (x + 0.5f < x0 || x + 0.5f > x1 || y + 0.5f < y0 || y + 0.5f > y1)
                        {
                            continue;
                        }
                        Rgb sum;
                        for (int k = 0; k < n * n; ++k)
                        {
                            const Rgb c = Pattern((x + (k % n + 0.5f) / n - x0) / (x1 - x0), (y + (k / n + 0.5f) / n - y0) / (y1 - y0), wide, high);
                            sum = {sum.r + c.r, sum.g + c.g, sum.b + c.b};
                        }
                        const float scale = bright / (n * n);
                        px[i] = {sum.r * scale, sum.g * scale, sum.b * scale};
                    }
                    bc7 ? EncodeBc7(block, px) : Encode(colour, px);
                }
            }
        }
    }
    if (keep)
    {
        keep->assign(aData, aData + aSize);
    }
    return painted;
}
} // namespace pattern
