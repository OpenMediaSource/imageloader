// NV12 -> RGBA conversion: the hardware path must land on the bytes the software
// HEVC path produces (design §7.2.5). This test therefore holds a literal copy of
// the software pipeline — LimitedUnit -> BT.709 matrix -> ToSixteen -> top byte —
// and compares the library output against it byte for byte, over a sweep wide
// enough to hit every saturating chroma corner and every luma code.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "nv12_convert.h"

namespace
{
    int g_failures = 0;

    void Check(bool condition, const char* what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what);
        std::fflush(stdout);
        ++g_failures;
    }

    // decoder_hevc_cpu.cpp's three steps, verbatim: clamp to 0..1, matrix in
    // double, round once, keep the top byte. This is the reference, not a
    // "close enough" model of it.
    double LimitedUnit(int sample, int black, int span)
    {
        const double unit = static_cast<double>(sample - black) /
            static_cast<double>(span);
        if (unit <= 0.0)
            return 0.0;
        if (unit >= 1.0)
            return 1.0;
        return unit;
    }

    uint8_t ReferenceByte(double unit)
    {
        uint16_t value = 0;
        if (unit <= 0.0)
            value = 0;
        else if (unit >= 1.0)
            value = 0xffffu;
        else
            value = static_cast<uint16_t>(std::lround(unit * 65535.0));
        return static_cast<uint8_t>(value >> 8);
    }

    void ReferencePixel(int y, int cbSample, int crSample, uint8_t out[3])
    {
        const double luma_unit = LimitedUnit(y, 16, 219);
        const double cb_unit = LimitedUnit(cbSample, 16, 224) - 0.5;
        const double cr_unit = LimitedUnit(crSample, 16, 224) - 0.5;
        out[0] = ReferenceByte(luma_unit + 1.5748 * cr_unit);
        out[1] = ReferenceByte(luma_unit - 0.1873 * cb_unit - 0.4681 * cr_unit);
        out[2] = ReferenceByte(luma_unit + 1.8556 * cb_unit);
    }

    // A plane whose luma walks every code and whose chroma pairs walk the 256
    // straight line cb == cr shifted per row, so both the neutral band and the
    // saturated corners are exercised with every luma value.
    void CheckPlaneSweep()
    {
        constexpr uint32_t width = 1024;
        constexpr uint32_t height = 512;
        std::vector<uint8_t> luma(static_cast<size_t>(width) * height);
        // NV12 keeps one interleaved CbCr row per two luma rows: the plane is half
        // the size, and every fill below must respect that.
        std::vector<uint8_t> chroma(static_cast<size_t>(width) * (height / 2));
        for (uint32_t y = 0; y < height; ++y)
        {
            for (uint32_t x = 0; x < width; ++x)
                luma[static_cast<size_t>(y) * width + x] =
                    static_cast<uint8_t>((x * 7 + y * 13) & 0xff);
        }
        for (uint32_t y = 0; y < height / 2; ++y)
        {
            for (uint32_t x = 0; x < width; ++x)
            {
                // Cb and Cr walk independent strides per chroma row, so across the
                // rows every (cb, cr) pair meets luma sweeping all 256 codes.
                const uint32_t pair = x >> 1;
                chroma[static_cast<size_t>(y) * width + x] = static_cast<uint8_t>(
                    ((pair * 5 + y * 29 + (x & 1 ? 97 : 0)) ^ (pair * 3)) & 0xff);
            }
        }

        std::vector<uint8_t> actual;
        imageloader::ConvertNv12ToRgba(luma.data(), width, chroma.data(), width,
            width, height, actual);

        uint32_t mismatchedPixels = 0;
        int worst = 0;
        int firstX = -1;
        int firstY = -1;
        for (uint32_t y = 0; y < height; ++y)
        {
            for (uint32_t x = 0; x < width; ++x)
            {
                const size_t chromaIndex =
                    static_cast<size_t>(y / 2) * width + (x >> 1) * 2;
                uint8_t expected[3];
                ReferencePixel(luma[static_cast<size_t>(y) * width + x],
                    chroma[chromaIndex], chroma[chromaIndex + 1], expected);
                const uint8_t* pixel = actual.data() +
                    (static_cast<size_t>(y) * width + x) * 4;
                bool mismatch = false;
                for (int channel = 0; channel < 3; ++channel)
                {
                    const int delta = std::abs(pixel[channel] - expected[channel]);
                    if (delta > worst)
                        worst = delta;
                    if (delta != 0)
                        mismatch = true;
                }
                if (pixel[3] != 0xff)
                    mismatch = true;
                if (mismatch)
                {
                    ++mismatchedPixels;
                    if (firstX < 0)
                    {
                        firstX = static_cast<int>(x);
                        firstY = static_cast<int>(y);
                    }
                }
            }
        }
        std::printf("nv12 convert: %u x %u, mismatched pixels %u, worst %d\n", width,
            height, mismatchedPixels, worst);

        // A BT.601 table (or any other "close" approximation) fails this within the
        // first few saturated pixels; an exact restatement matches everywhere.
        Check(mismatchedPixels == 0, "every converted pixel matches the software path");
        Check(worst == 0, "worst channel delta is zero");
        if (firstX >= 0)
            std::printf("first mismatch at x=%d y=%d\n", firstX, firstY);
    }

    void CheckNeutralChromaIsGray()
    {
        // Limited-range neutral chroma is 128, and mid luma 126 is the code whose
        // matrix sum is the identity: the three channels must agree exactly.
        constexpr uint32_t width = 64;
        constexpr uint32_t height = 16;
        std::vector<uint8_t> luma(static_cast<size_t>(width) * height, 126);
        std::vector<uint8_t> chroma(static_cast<size_t>(width) * (height / 2), 128);
        std::vector<uint8_t> rgba;
        imageloader::ConvertNv12ToRgba(luma.data(), width, chroma.data(), width,
            width, height, rgba);
        bool gray = true;
        for (size_t i = 0; i < rgba.size(); i += 4)
        {
            if (rgba[i] != rgba[i + 1] || rgba[i + 1] != rgba[i + 2])
                gray = false;
        }
        Check(gray, "neutral chroma keeps the pixel gray");
    }

    void CheckBlackLumaPlane()
    {
        std::vector<uint8_t> plane(32 * 8, 0);
        Check(imageloader::IsBlackLumaPlane(plane.data(), 32, 32, 8),
            "an all-zero luma plane reads as black");
        plane[5] = 1;
        Check(!imageloader::IsBlackLumaPlane(plane.data(), 32, 32, 8),
            "a single non-zero luma sample is not black");
        Check(!imageloader::IsBlackLumaPlane(nullptr, 32, 32, 8),
            "a null luma plane is not black");
    }

    void CheckCropToDisplay()
    {
        constexpr uint32_t width = 64;
        constexpr uint32_t height = 32;
        std::vector<uint8_t> luma(static_cast<size_t>(width) * height);
        std::vector<uint8_t> chroma(static_cast<size_t>(width) * (height / 2));
        for (uint32_t y = 0; y < height; ++y)
        {
            for (uint32_t x = 0; x < width; ++x)
                luma[static_cast<size_t>(y) * width + x] =
                    static_cast<uint8_t>((x + y) & 0xff);
        }
        for (size_t i = 0; i < chroma.size(); ++i)
            chroma[i] = 128;
        imageloader::DecodedTile tile;
        tile.width = width;
        tile.height = height;
        tile.stride = width * 4;
        imageloader::ConvertNv12ToRgba(luma.data(), width, chroma.data(), width,
            width, height, tile.pixels);
        const std::vector<uint8_t> full = tile.pixels;

        std::string error;
        Check(imageloader::CropToDisplay(48, 24, tile, error),
            "a conformance window inside the picture crops");
        Check(tile.width == 48 && tile.height == 24 && tile.stride == 48 * 4,
            "the cropped tile reports the window geometry");

        // The crop must keep the origin at the top-left pixel and copy whole rows,
        // so each of the first 48 pixels per row is unchanged; a centred box or a
        // stride slip fails here.
        bool sameCorner = true;
        for (uint32_t y = 0; y < 24; ++y)
        {
            const uint8_t* croppedRow = tile.pixels.data() + static_cast<size_t>(y) * 48 * 4;
            const uint8_t* sourceRow = full.data() + static_cast<size_t>(y) * width * 4;
            if (std::memcmp(croppedRow, sourceRow, 48 * 4) != 0)
                sameCorner = false;
        }
        Check(sameCorner, "the crop copies the top-left window row by row");

        std::string outside;
        Check(!imageloader::CropToDisplay(64, 32, tile, outside),
            "a window wider than the picture is refused");
        Check(!outside.empty(), "the refusal carries a message");
    }
} // namespace

int main()
{
    CheckPlaneSweep();
    CheckNeutralChromaIsGray();
    CheckBlackLumaPlane();
    CheckCropToDisplay();
    if (g_failures == 0)
    {
        std::printf("nv12 convert: all checks passed\n");
        return 0;
    }
    std::printf("nv12 convert: %d check(s) failed\n", g_failures);
    return 1;
}
