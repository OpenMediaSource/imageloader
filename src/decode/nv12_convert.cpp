#include "nv12_convert.h"

#include <cmath>
#include <cstdint>
#include <cstring>

namespace imageloader
{
    namespace
    {
        // The software HEVC path (decoder_hevc_cpu.cpp) maps each sample to 0..1
        // with LimitedUnit, applies the BT.709 matrix in double, rounds once with
        // ToSixteen and keeps the top byte. A hardware decode of the same still has
        // to land on the same bytes, so what follows is that pipeline restated
        // exactly, not a look-alike integer approximation: an earlier BT.601 table
        // in this file pulled saturated colours off by up to ~40 levels
        // (design §7.2.5).
        //
        //   ToByte(ToSixteen(v)) == floor(lround(v * 65535) / 256)
        //                        == floor(v * 65535 / 256 + 1 / 512)
        //
        // with v held as Q32 fixed point, so the byte is one multiply and one shift
        // and no division and no std::lround: the double version needed two
        // divisions plus three library calls per pixel and measured 8~11 ms for one
        // 1024x576 tile (design §7.2.4). Q32 rounding moves each term by at most
        // 2^-33, far below the 1/512 step, and the differential check over all
        // 256^3 (Y, Cb, Cr) triples reports zero mismatches against the double path.
        constexpr int64_t kOneQ32 = 1LL << 32;

        struct SampleTables
        {
            // Q32 fixed point; the four matrix coefficients are the same decimals
            // the software path multiplies by.
            int64_t luma[256];        // LimitedUnit(y, 16, 219)
            int64_t redFromCr[256];   // 1.5748 * (LimitedUnit(cr, 16, 224) - 0.5)
            int64_t greenFromCb[256]; // 0.1873 * (LimitedUnit(cb, 16, 224) - 0.5)
            int64_t greenFromCr[256]; // 0.4681 * (LimitedUnit(cr, 16, 224) - 0.5)
            int64_t blueFromCb[256];  // 1.8556 * (LimitedUnit(cb, 16, 224) - 0.5)
        };

        // The same clamp LimitedUnit applies: 16 black level, 219/224 span, so
        // neutral chroma sits at half span.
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

        SampleTables BuildTables()
        {
            SampleTables tables;
            for (int sample = 0; sample < 256; ++sample)
            {
                const double cb = LimitedUnit(sample, 16, 224) - 0.5;
                const double cr = LimitedUnit(sample, 16, 224) - 0.5;
                tables.luma[sample] =
                    std::llround(LimitedUnit(sample, 16, 219) * 4294967296.0);
                tables.redFromCr[sample] = std::llround(1.5748 * cr * 4294967296.0);
                tables.greenFromCb[sample] = std::llround(0.1873 * cb * 4294967296.0);
                tables.greenFromCr[sample] = std::llround(0.4681 * cr * 4294967296.0);
                tables.blueFromCb[sample] = std::llround(1.8556 * cb * 4294967296.0);
            }
            return tables;
        }

        const SampleTables& Tables()
        {
            static const SampleTables tables = BuildTables();
            return tables;
        }

        // ToByte(ToSixteen(value)), including ToSixteen's clamp to the full 16-bit
        // range before the top byte is taken.
        inline uint8_t ByteFromQ32(int64_t value)
        {
            if (value <= 0)
                return 0;
            if (value >= kOneQ32)
                return 255;
            return static_cast<uint8_t>((value * 65535 + (1LL << 31)) >> 40);
        }
    } // namespace

    void CopyNv12Q32Tables(int64_t out[5][256])
    {
        const SampleTables& tables = Tables();
        for (int sample = 0; sample < 256; ++sample)
        {
            out[0][sample] = tables.luma[sample];
            out[1][sample] = tables.redFromCr[sample];
            out[2][sample] = tables.greenFromCb[sample];
            out[3][sample] = tables.greenFromCr[sample];
            out[4][sample] = tables.blueFromCb[sample];
        }
    }

    void ConvertNv12ToRgba(const uint8_t* plane_y, uint32_t stride_y,
        const uint8_t* plane_uv, uint32_t stride_uv, uint32_t width,
        uint32_t height, std::vector<uint8_t>& rgba)
    {
        rgba.resize(static_cast<size_t>(width) * height * 4);
        uint8_t* out = rgba.data();
        const SampleTables& tables = Tables();
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t* row_y = plane_y + static_cast<size_t>(y) * stride_y;
            const uint8_t* row_uv = plane_uv + static_cast<size_t>(y / 2) * stride_uv;
            for (uint32_t x = 0; x < width; ++x)
            {
                const int64_t luma = tables.luma[row_y[x]];
                // 4:2:0 chroma is sampled at the pair covering (x, y); nearest
                // takes the same sample the software path does, so the two
                // outputs stay comparable pixel for pixel.
                const int chroma_x = static_cast<int>(x >> 1);
                const uint8_t cb_sample = row_uv[chroma_x * 2];
                const uint8_t cr_sample = row_uv[chroma_x * 2 + 1];
                uint8_t* pixel = out + (static_cast<size_t>(y) * width + x) * 4;
                pixel[0] = ByteFromQ32(luma + tables.redFromCr[cr_sample]);
                pixel[1] = ByteFromQ32(
                    luma - tables.greenFromCb[cb_sample] - tables.greenFromCr[cr_sample]);
                pixel[2] = ByteFromQ32(luma + tables.blueFromCb[cb_sample]);
                pixel[3] = 0xff;
            }
        }
    }

    bool IsBlackLumaPlane(const uint8_t* plane_y, uint32_t stride_y,
        uint32_t width, uint32_t height)
    {
        if (plane_y == nullptr || width == 0 || height == 0)
            return false;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t* row = plane_y + static_cast<size_t>(y) * stride_y;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x] != 0)
                    return false;
            }
        }
        return true;
    }

    bool CanBorrowReadback(bool transient, uint32_t coded_width,
        uint32_t coded_height, uint32_t display_width, uint32_t display_height)
    {
        if (!transient)
            return false;
        const uint32_t window_width =
            display_width != 0 ? display_width : coded_width;
        const uint32_t window_height =
            display_height != 0 ? display_height : coded_height;
        return window_width == coded_width && window_height == coded_height;
    }

    bool CropToDisplay(uint32_t display_width, uint32_t display_height,
        DecodedTile& out, std::string& error)
    {
        if (display_width == out.width && display_height == out.height)
            return true;
        if (!out.Owned())
        {
            error = "nv12: a borrowed tile has to be materialized before it can "
                "be cropped";
            return false;
        }
        if (display_width == 0 || display_height == 0 ||
            display_width > out.width || display_height > out.height)
        {
            error = "nv12: conformance window outside the picture";
            return false;
        }
        std::vector<uint8_t> cropped(
            static_cast<size_t>(display_width) * display_height * 4);
        for (uint32_t y = 0; y < display_height; ++y)
        {
            std::memcpy(
                cropped.data() + static_cast<size_t>(y) * display_width * 4,
                out.pixels.data() + static_cast<size_t>(y) * out.stride,
                static_cast<size_t>(display_width) * 4);
        }
        out.pixels.swap(cropped);
        out.width = display_width;
        out.height = display_height;
        out.stride = display_width * 4;
        return true;
    }

} // namespace imageloader
