#include "nv12_convert.h"

#include <cmath>
#include <cstring>

namespace imageloader
{
    namespace
    {
        // The same three steps the software HEVC path performs
        // (decoder_hevc_cpu.cpp: LimitedUnit -> ToSixteen -> WriteRgba16), copied
        // literally instead of re-derived with an integer approximation. Two
        // reasons: a hardware and a software decode of one still must land on the
        // same bytes, and the integer table used to live here was BT.601
        // (R = luma + 409/256 * Cr, B = luma + 516/256 * Cb), which left luma
        // right but pulled saturated colours off by up to ~40 levels — the
        // measured `mean |delta| 6.07 / worst 40` of N-11c was that bug, not
        // chroma siting (design §7.2.5).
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

        uint16_t ToSixteen(double unit)
        {
            if (unit <= 0.0)
                return 0;
            if (unit >= 1.0)
                return 0xffffu;
            return static_cast<uint16_t>(std::lround(unit * 65535.0));
        }

        // pixel_format.cpp's ToU8: no second rounding step, so the 8-bit output
        // is the top byte of the 16-bit value.
        uint8_t ToByte(uint16_t value)
        {
            return static_cast<uint8_t>(value >> 8);
        }
    } // namespace

    void ConvertNv12ToRgba(const uint8_t* plane_y, uint32_t stride_y,
        const uint8_t* plane_uv, uint32_t stride_uv, uint32_t width,
        uint32_t height, std::vector<uint8_t>& rgba)
    {
        rgba.resize(static_cast<size_t>(width) * height * 4);
        uint8_t* out = rgba.data();
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t* row_y = plane_y + static_cast<size_t>(y) * stride_y;
            const uint8_t* row_uv = plane_uv + static_cast<size_t>(y / 2) * stride_uv;
            for (uint32_t x = 0; x < width; ++x)
            {
                const double luma_unit = LimitedUnit(row_y[x], 16, 219);
                // 4:2:0 chroma is sampled at the pair covering (x, y); nearest
                // takes the same sample the software path does, so the two
                // outputs stay comparable pixel for pixel.
                const int chroma_x = static_cast<int>(x >> 1);
                const double cb_unit =
                    LimitedUnit(row_uv[chroma_x * 2], 16, 224) - 0.5;
                const double cr_unit =
                    LimitedUnit(row_uv[chroma_x * 2 + 1], 16, 224) - 0.5;
                uint8_t* pixel = out + (static_cast<size_t>(y) * width + x) * 4;
                pixel[0] = ToByte(ToSixteen(luma_unit + 1.5748 * cr_unit));
                pixel[1] = ToByte(ToSixteen(
                    luma_unit - 0.1873 * cb_unit - 0.4681 * cr_unit));
                pixel[2] = ToByte(ToSixteen(luma_unit + 1.8556 * cb_unit));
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

    bool CropToDisplay(uint32_t display_width, uint32_t display_height,
        DecodedTile& out, std::string& error)
    {
        if (display_width == out.width && display_height == out.height)
            return true;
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
