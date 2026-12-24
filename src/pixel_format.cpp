#include "pixel_format.h"

#include <algorithm>
#include <cstring>

namespace imageloader
{
    namespace
    {
        uint8_t ToU8(uint16_t v)
        {
            return static_cast<uint8_t>(v >> 8);
        }

        uint16_t Luma(const Rgba16& p)
        {
            const uint32_t y = 77u * p.r + 150u * p.g + 29u * p.b;
            return static_cast<uint16_t>((y + 128u) >> 8);
        }

        uint16_t ReadU16(const uint8_t* p)
        {
            return static_cast<uint16_t>(p[0]) |
                static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
        }
    } // namespace

    bool IsSupportedOutputFormat(uint32_t format)
    {
        switch (format)
        {
        case IVP_FORMAT_RGBA8:
        case IVP_FORMAT_RGB8:
        case IVP_FORMAT_BGRA8:
        case IVP_FORMAT_BGR8:
        case IVP_FORMAT_GRAY8:
        case IVP_FORMAT_GRAY16:
        case IVP_FORMAT_RGBA16:
        case IVP_FORMAT_RGB16:
            return true;
        default:
            return false;
        }
    }

    bool IsSixteenBitFormat(uint32_t format)
    {
        return format == IVP_FORMAT_GRAY16 || format == IVP_FORMAT_RGBA16 ||
            format == IVP_FORMAT_RGB16;
    }

    uint32_t FormatChannels(uint32_t format)
    {
        switch (format)
        {
        case IVP_FORMAT_RGBA8:
        case IVP_FORMAT_BGRA8:
        case IVP_FORMAT_RGBA16:
            return 4;
        case IVP_FORMAT_RGB8:
        case IVP_FORMAT_BGR8:
        case IVP_FORMAT_RGB16:
            return 3;
        case IVP_FORMAT_GRAY8:
        case IVP_FORMAT_GRAY16:
            return 1;
        default:
            return 0;
        }
    }

    uint32_t FormatBytesPerPixel(uint32_t format)
    {
        switch (format)
        {
        case IVP_FORMAT_RGBA8:
        case IVP_FORMAT_BGRA8:
            return 4;
        case IVP_FORMAT_RGB8:
        case IVP_FORMAT_BGR8:
            return 3;
        case IVP_FORMAT_GRAY8:
            return 1;
        case IVP_FORMAT_GRAY16:
            return 2;
        case IVP_FORMAT_RGBA16:
            return 8;
        case IVP_FORMAT_RGB16:
            return 6;
        default:
            return 0;
        }
    }

    uint32_t ChooseDisplayFormat(uint32_t native_format)
    {
        return IsSixteenBitFormat(native_format) ? IVP_FORMAT_RGBA16 : IVP_FORMAT_RGBA8;
    }

    void WriteRgba16(uint32_t format, uint8_t* row, uint32_t x, const Rgba16& p)
    {
        const uint32_t bpp = FormatBytesPerPixel(format);
        uint8_t* dst = row + static_cast<size_t>(x) * bpp;
        switch (format)
        {
        case IVP_FORMAT_RGBA8:
            dst[0] = ToU8(p.r);
            dst[1] = ToU8(p.g);
            dst[2] = ToU8(p.b);
            dst[3] = ToU8(p.a);
            break;
        case IVP_FORMAT_BGRA8:
            dst[0] = ToU8(p.b);
            dst[1] = ToU8(p.g);
            dst[2] = ToU8(p.r);
            dst[3] = ToU8(p.a);
            break;
        case IVP_FORMAT_RGB8:
            dst[0] = ToU8(p.r);
            dst[1] = ToU8(p.g);
            dst[2] = ToU8(p.b);
            break;
        case IVP_FORMAT_BGR8:
            dst[0] = ToU8(p.b);
            dst[1] = ToU8(p.g);
            dst[2] = ToU8(p.r);
            break;
        case IVP_FORMAT_GRAY8:
        {
            dst[0] = ToU8(Luma(p));
            break;
        }
        case IVP_FORMAT_GRAY16:
        {
            const uint16_t y = Luma(p);
            dst[0] = static_cast<uint8_t>(y & 0xffu);
            dst[1] = static_cast<uint8_t>(y >> 8);
            break;
        }
        case IVP_FORMAT_RGBA16:
        {
            uint16_t v[4] = {p.r, p.g, p.b, p.a};
            std::memcpy(dst, v, sizeof(v));
            break;
        }
        case IVP_FORMAT_RGB16:
        {
            uint16_t v[3] = {p.r, p.g, p.b};
            std::memcpy(dst, v, sizeof(v));
            break;
        }
        default:
            break;
        }
    }

    bool ReadRgba16(const DecodedTile& tile, uint32_t x, uint32_t y, Rgba16& out)
    {
        if (x >= tile.width || y >= tile.height || tile.stride == 0)
            return false;
        const uint32_t bpp = FormatBytesPerPixel(tile.format);
        if (bpp == 0 || tile.stride < bpp || tile.pixels.size() <
                static_cast<size_t>(y) * tile.stride +
                    static_cast<size_t>(tile.width) * bpp)
            return false;
        const uint8_t* src = tile.pixels.data() +
            static_cast<size_t>(y) * tile.stride +
            static_cast<size_t>(x) * bpp;
        switch (tile.format)
        {
        case IVP_FORMAT_RGBA8:
            out = {static_cast<uint16_t>(src[0] * 257u),
                static_cast<uint16_t>(src[1] * 257u),
                static_cast<uint16_t>(src[2] * 257u),
                static_cast<uint16_t>(src[3] * 257u)};
            return true;
        case IVP_FORMAT_BGRA8:
            out = {static_cast<uint16_t>(src[2] * 257u),
                static_cast<uint16_t>(src[1] * 257u),
                static_cast<uint16_t>(src[0] * 257u),
                static_cast<uint16_t>(src[3] * 257u)};
            return true;
        case IVP_FORMAT_RGB8:
            out = {static_cast<uint16_t>(src[0] * 257u),
                static_cast<uint16_t>(src[1] * 257u),
                static_cast<uint16_t>(src[2] * 257u), 0xffffu};
            return true;
        case IVP_FORMAT_BGR8:
            out = {static_cast<uint16_t>(src[2] * 257u),
                static_cast<uint16_t>(src[1] * 257u),
                static_cast<uint16_t>(src[0] * 257u), 0xffffu};
            return true;
        case IVP_FORMAT_GRAY8:
        {
            const uint16_t g = static_cast<uint16_t>(src[0] * 257u);
            out = {g, g, g, 0xffffu};
            return true;
        }
        case IVP_FORMAT_GRAY16:
        {
            const uint16_t g = ReadU16(src);
            out = {g, g, g, 0xffffu};
            return true;
        }
        case IVP_FORMAT_RGBA16:
        {
            uint16_t v[4];
            std::memcpy(v, src, sizeof(v));
            out = {v[0], v[1], v[2], v[3]};
            return true;
        }
        case IVP_FORMAT_RGB16:
        {
            uint16_t v[3];
            std::memcpy(v, src, sizeof(v));
            out = {v[0], v[1], v[2], 0xffffu};
            return true;
        }
        default:
            return false;
        }
    }
} // namespace imageloader
