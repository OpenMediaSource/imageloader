#ifndef IMAGELOADER_PIXEL_FORMAT_H
#define IMAGELOADER_PIXEL_FORMAT_H

#include <cstdint>

#include "image_types.h"

namespace imageloader
{
    struct Rgba16
    {
        uint16_t r = 0;
        uint16_t g = 0;
        uint16_t b = 0;
        uint16_t a = 0xffffu;
    };

    bool IsSupportedOutputFormat(uint32_t format);
    bool IsSixteenBitFormat(uint32_t format);
    uint32_t FormatChannels(uint32_t format);
    uint32_t FormatBytesPerPixel(uint32_t format);
    uint32_t ChooseDisplayFormat(uint32_t native_format);

    void WriteRgba16(uint32_t format, uint8_t* row, uint32_t x, const Rgba16& pixel);
    bool ReadRgba16(const DecodedTile& tile, uint32_t x, uint32_t y, Rgba16& out);
} // namespace imageloader

#endif // IMAGELOADER_PIXEL_FORMAT_H
