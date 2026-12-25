#ifndef IMAGELOADER_IMAGE_TYPES_H
#define IMAGELOADER_IMAGE_TYPES_H

#include <cstdint>
#include <string>
#include <vector>

#include "imageloader/loader_contract.h"

namespace imageloader
{
    constexpr uint64_t kDefaultMaxTilePixels = 64ull * 1024ull * 1024ull;
    constexpr uint64_t kMaxTileBytes = 1024ull * 1024ull * 1024ull;
    // Ceiling for formats with no random access: the whole file is read and
    // decoded in one piece, so the compressed bytes need their own limit on top
    // of the decoded-pixel budget.
    constexpr uint64_t kMaxSingleImageBytes = 512ull * 1024ull * 1024ull;
    constexpr uint64_t kDefaultCacheBytes = 512ull * 1024ull * 1024ull;
    // Smallest CPU budget the plugin accepts from the host. A 1920x1080 viewport
    // at 1:1 covers 40-45 tiles (~23 MiB decoded as RGBA16), and the prefetch
    // queue plus the adjacent-level blend sit on top of that, so a smaller budget
    // could not hold one frame's working set and would evict as fast as it fills.
    constexpr uint64_t kMinCacheBytes = 32ull * 1024ull * 1024ull;

    struct LevelInfo
    {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t tile_width = 0;
        uint32_t tile_height = 0;
        uint32_t tiles_x = 0;
        uint32_t tiles_y = 0;
        uint32_t format = IVP_FORMAT_UNKNOWN;
        uint32_t compression = IVP_LOAD_CODEC_UNKNOWN;
        uint32_t codec_profile = 0;
        uint32_t flags = 0;
    };

    struct DecodedTile
    {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t format = IVP_FORMAT_UNKNOWN;
        uint32_t stride = 0;
        std::vector<uint8_t> pixels;
        uint64_t source_bytes = 0;
        uint64_t decode_us = 0;
    };

    struct TileLocation
    {
        uint64_t offset = 0;
        uint64_t size = 0;
    };

    class FormatAdapter
    {
    public:
        virtual ~FormatAdapter() = default;

        virtual uint32_t Container() const = 0;
        virtual uint32_t SourceFlags() const = 0;
        virtual const char* FormatName() const = 0;
        virtual uint32_t LevelCount() const = 0;
        virtual const LevelInfo& Level(uint32_t index) const = 0;
        virtual bool IsSingleBlock() const { return false; }
        virtual uint32_t PlaneCount(uint32_t level) const
        {
            (void)level;
            return 1;
        }
        virtual bool EnsureTileIndex(uint32_t level, std::string& error) = 0;
        virtual bool GetTileLocation(uint32_t level, uint32_t plane, uint32_t tx,
            uint32_t ty, TileLocation& out, std::string& error) = 0;
        virtual IvpStatus DecodeTile(uint32_t level, uint32_t tx, uint32_t ty,
            uint32_t format, uint64_t max_pixels, DecodedTile& out,
            std::string& error) = 0;
        // Optional: decode one window of one tile. A container that can only
        // produce whole tiles leaves this unsupported instead of cropping a full
        // tile and pretending the work was smaller.
        virtual IvpStatus DecodeRegion(uint32_t level, uint32_t tx, uint32_t ty,
            uint32_t x, uint32_t y, uint32_t width, uint32_t height,
            uint32_t format, uint64_t max_pixels, DecodedTile& out,
            std::string& error)
        {
            (void)level;
            (void)tx;
            (void)ty;
            (void)x;
            (void)y;
            (void)width;
            (void)height;
            (void)format;
            (void)max_pixels;
            (void)out;
            error = "region decode is not supported by this container";
            return IVP_STATUS_UNSUPPORTED;
        }
        virtual uint64_t FileSize() const = 0;
    };
} // namespace imageloader

#endif // IMAGELOADER_IMAGE_TYPES_H
