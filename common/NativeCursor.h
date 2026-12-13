// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <windows.h>
#include <vector>

namespace NativeCursor {
constexpr int MaxDimension = 256;
enum class Format : BYTE { Monochrome, Color };

// Native cursor rectangles carry this format byte, followed by the top-down
// AND mask. Monochrome rectangles then carry the XOR mask in the same format.
// Color rectangles carry a tightly packed BGRA bitmap instead of the XOR mask.
inline int MaskStride(int width)
{
    return ((width + 31) / 32) * 4;
}

struct BitmapInfo {
    BITMAPINFOHEADER header{};
    RGBQUAD palette[2]{};

    BitmapInfo(int width, int height, WORD bitsPerPixel)
    {
        header.biSize = sizeof(header);
        header.biWidth = width;
        header.biHeight = -height;
        header.biPlanes = 1;
        header.biBitCount = bitsPerPixel;
        if (bitsPerPixel == 1) {
            header.biClrUsed = 2;
            palette[1] = {255, 255, 255, 0};
        }
    }

    BITMAPINFO* Get() { return reinterpret_cast<BITMAPINFO*>(this); }
};

inline std::vector<BYTE> Capture(const ICONINFO& icon, int& width, int& height)
{
    BITMAP mask{}, color{};
    if (!icon.hbmMask || !GetObject(icon.hbmMask, sizeof(mask), &mask) || mask.bmBitsPixel != 1)
        return {};
    const bool monochrome = !icon.hbmColor;
    if (!monochrome && !GetObject(icon.hbmColor, sizeof(color), &color))
        return {};
    width = mask.bmWidth;
    height = monochrome ? mask.bmHeight / 2 : mask.bmHeight;
    if (width < 1 || height < 1 || width > MaxDimension || height > MaxDimension ||
            (monochrome && mask.bmHeight != 2 * height) ||
            (!monochrome && (color.bmWidth != width || color.bmHeight != height)))
        return {};

    const size_t maskSize = static_cast<size_t>(MaskStride(width)) * mask.bmHeight;
    const size_t colorSize = monochrome ? 0 : static_cast<size_t>(width) * height * 4;
    std::vector<BYTE> pixels(1 + maskSize + colorSize);
    pixels[0] = static_cast<BYTE>(monochrome ? Format::Monochrome : Format::Color);
    HDC dc = GetDC(nullptr);
    if (!dc)
        return {};
    BitmapInfo maskInfo(width, mask.bmHeight, 1);
    bool ok = GetDIBits(dc, icon.hbmMask, 0, mask.bmHeight, pixels.data() + 1, maskInfo.Get(), DIB_RGB_COLORS) == mask.bmHeight;
    if (ok && !monochrome) {
        BitmapInfo colorInfo(width, height, 32);
        ok = GetDIBits(dc, icon.hbmColor, 0, height, pixels.data() + 1 + maskSize, colorInfo.Get(), DIB_RGB_COLORS) == height;
    }
    ReleaseDC(nullptr, dc);
    if (!ok)
        return {};
    return pixels;
}

inline HBITMAP CreateBitmapFromPixels(int width, int height, WORD bitsPerPixel, const BYTE* pixels, size_t size)
{
    BitmapInfo info(width, height, bitsPerPixel);
    void* data = nullptr;
    HBITMAP bitmap = CreateDIBSection(nullptr, info.Get(), DIB_RGB_COLORS, &data, nullptr, 0);
    if (bitmap)
        memcpy(data, pixels, size);
    return bitmap;
}

inline HCURSOR Restore(int width, int height, DWORD hotX, DWORD hotY, Format format, const BYTE* pixels)
{
    const bool color = format == Format::Color;
    const int maskHeight = color ? height : height * 2;
    const int maskSize = MaskStride(width) * maskHeight;
    ICONINFO icon{};
    icon.xHotspot = hotX;
    icon.yHotspot = hotY;
    icon.hbmMask = CreateBitmapFromPixels(width, maskHeight, 1, pixels, maskSize);
    if (color && icon.hbmMask)
        icon.hbmColor = CreateBitmapFromPixels(width, height, 32, pixels + maskSize, width * height * 4);
    HCURSOR cursor = nullptr;
    if (icon.hbmMask && (!color || icon.hbmColor))
        cursor = reinterpret_cast<HCURSOR>(CreateIconIndirect(&icon));
    if (icon.hbmMask)
        DeleteObject(icon.hbmMask);
    if (icon.hbmColor)
        DeleteObject(icon.hbmColor);
    return cursor;
}
}
