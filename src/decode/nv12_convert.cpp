#include "nv12_convert.h"

#include <cstring>

namespace imageloader
{
    namespace
    {
        uint8_t Clamp8(int value)
        {
            return static_cast<uint8_t>(value < 0 ? 0 : (value > 255 ? 255 : value));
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
                const int luma = (static_cast<int>(row_y[x]) - 16) * 298;
                const int u = static_cast<int>(row_uv[(x / 2) * 2]) - 128;
                const int v = static_cast<int>(row_uv[(x / 2) * 2 + 1]) - 128;
                const int r = (luma + 409 * v + 128) >> 8;
                const int g = (luma - 100 * u - 208 * v + 128) >> 8;
                const int b = (luma + 516 * u + 128) >> 8;
                uint8_t* pixel = out + (static_cast<size_t>(y) * width + x) * 4;
                pixel[0] = Clamp8(r);
                pixel[1] = Clamp8(g);
                pixel[2] = Clamp8(b);
                pixel[3] = 255;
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
