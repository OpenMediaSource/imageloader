#ifndef IMAGELOADER_DECODER_BACKEND_H
#define IMAGELOADER_DECODER_BACKEND_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "imageplugin/plugin.h"

namespace imageloader
{
    uint32_t MapTiffCompression(uint32_t compression);
    IvpStatus DecodeTiffBlock(uint32_t tiff_compression, const uint8_t* data,
        size_t size, size_t expected_limit, size_t min_expected,
        std::vector<uint8_t>& out, std::string& error);

    bool StbAvailable();
    bool StbInfo(const uint8_t* data, size_t size, uint32_t& width,
        uint32_t& height, uint32_t& components, std::string& error);
    bool StbDecodeJpegRgba16(const uint8_t* data, size_t size, uint32_t& width,
        uint32_t& height, std::vector<uint16_t>& rgba, std::string& error);
    bool StbDecodeImageRgba16(const uint8_t* data, size_t size, bool sixteen_bit,
        uint32_t& width, uint32_t& height, std::vector<uint16_t>& rgba,
        std::string& error);
    std::vector<uint8_t> CombineJpegTables(const std::vector<uint8_t>& tables,
        const uint8_t* tile, size_t tile_size);
} // namespace imageloader

#endif // IMAGELOADER_DECODER_BACKEND_H
