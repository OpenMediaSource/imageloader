#include "format_single.h"

#include <chrono>
#include <cstring>

#include "decoder_backend.h"
#include "imageloader/loader_contract.h"
#include "pixel_format.h"

namespace imageloader
{
    namespace
    {
        constexpr uint64_t kMaxSingleImageBytes = 512ull * 1024ull * 1024ull;

        uint32_t ReadBe32(const uint8_t* p)
        {
            return (static_cast<uint32_t>(p[0]) << 24) |
                (static_cast<uint32_t>(p[1]) << 16) |
                (static_cast<uint32_t>(p[2]) << 8) | p[3];
        }

        class SingleImageAdapter : public FormatAdapter
        {
        public:
            SingleImageAdapter(std::shared_ptr<FileReader> file,
                uint32_t container, uint32_t format, uint32_t compression,
                bool sixteen_bit, uint32_t width, uint32_t height)
                : file_(std::move(file)), container_(container),
                  sixteen_bit_(sixteen_bit)
            {
                level_.width = width;
                level_.height = height;
                level_.tile_width = 0;
                level_.tile_height = 0;
                level_.tiles_x = 0;
                level_.tiles_y = 0;
                level_.format = format;
                level_.compression = compression;
                level_.codec_profile = 0;
                level_.flags = IVP_LOAD_LEVEL_NO_RANDOM_ACCESS;
            }

            uint32_t Container() const override { return container_; }
            uint32_t SourceFlags() const override
            {
                return IVP_LOAD_SOURCE_SINGLE_BLOCK |
                    IVP_LOAD_SOURCE_NO_RANDOM_ACCESS;
            }
            const char* FormatName() const override
            {
                return container_ == IVP_LOAD_CONTAINER_JPEG ? "JPEG" : "PNG";
            }
            uint32_t LevelCount() const override { return 1; }
            const LevelInfo& Level(uint32_t index) const override
            {
                (void)index;
                return level_;
            }
            bool IsSingleBlock() const override { return true; }
            uint32_t PlaneCount(uint32_t level) const override
            {
                (void)level;
                return 1;
            }
            bool EnsureTileIndex(uint32_t level, std::string& error) override
            {
                if (level != 0)
                {
                    error = "level index out of range";
                    return false;
                }
                return true;
            }
            bool GetTileLocation(uint32_t level, uint32_t plane, uint32_t tx,
                uint32_t ty, TileLocation& out, std::string& error) override
            {
                (void)plane;
                if (level != 0 || tx != 0 || ty != 0)
                {
                    error = "single-block image only has tile (0, 0)";
                    return false;
                }
                out.offset = 0;
                out.size = file_->Size();
                return true;
            }
            IvpStatus DecodeTile(uint32_t level, uint32_t tx, uint32_t ty,
                uint32_t format, uint64_t max_pixels, DecodedTile& out,
                std::string& error) override;
            uint64_t FileSize() const override { return file_->Size(); }

        private:
            std::shared_ptr<FileReader> file_;
            uint32_t container_ = 0;
            bool sixteen_bit_ = false;
            LevelInfo level_;
        };

        IvpStatus SingleImageAdapter::DecodeTile(uint32_t level, uint32_t tx,
            uint32_t ty, uint32_t format, uint64_t max_pixels, DecodedTile& out,
            std::string& error)
        {
            if (level != 0 || tx != 0 || ty != 0)
            {
                error = "single-block image only has tile (0, 0)";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint64_t limit = max_pixels != 0 ? max_pixels
                                                   : kDefaultMaxTilePixels;
            if (static_cast<uint64_t>(level_.width) * level_.height > limit)
            {
                error = "image exceeds the full-decode pixel budget";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            uint32_t target = format == IVP_FORMAT_UNKNOWN ? level_.format : format;
            if (!IsSupportedOutputFormat(target))
            {
                error = "requested output format is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (file_->Size() > kMaxSingleImageBytes)
            {
                error = "single-block image file is too large to decode";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            std::vector<uint8_t> bytes;
            if (!file_->ReadVector(0, file_->Size(), bytes, error))
                return IVP_STATUS_IO_ERROR;

            uint32_t w = 0;
            uint32_t h = 0;
            std::vector<uint16_t> rgba;
            if (!StbDecodeImageRgba16(bytes.data(), bytes.size(), sixteen_bit_,
                    w, h, rgba, error))
            {
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (w != level_.width || h != level_.height)
            {
                error = "decoded image dimensions disagree with its header";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const uint32_t bpp = FormatBytesPerPixel(target);
            out = DecodedTile{};
            out.width = w;
            out.height = h;
            out.format = target;
            out.stride = w * bpp;
            out.pixels.assign(static_cast<size_t>(out.stride) * h, 0);
            out.source_bytes = bytes.size();
            const auto start = std::chrono::steady_clock::now();
            for (uint32_t y = 0; y < h; ++y)
            {
                uint8_t* row = out.pixels.data() + static_cast<size_t>(y) * out.stride;
                for (uint32_t x = 0; x < w; ++x)
                {
                    const size_t i = (static_cast<size_t>(y) * w + x) * 4u;
                    Rgba16 p{rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
                    WriteRgba16(target, row, x, p);
                }
            }
            const auto end = std::chrono::steady_clock::now();
            out.decode_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    end - start).count());
            return IVP_STATUS_OK;
        }
    } // namespace

    IvpStatus CreateSingleImageAdapter(std::shared_ptr<FileReader> file,
        uint32_t container, std::unique_ptr<FormatAdapter>& out,
        std::string& error)
    {
        if (!StbAvailable())
        {
            error = "JPEG/PNG support is not built (stb_image missing)";
            return IVP_STATUS_UNSUPPORTED;
        }
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t format = IVP_FORMAT_UNKNOWN;
        bool sixteen_bit = false;
        if (container == IVP_LOAD_CONTAINER_PNG)
        {
            uint8_t header[33] = {};
            if (file->Size() < sizeof(header))
            {
                error = "PNG header is truncated";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (!file->ReadAt(0, header, sizeof(header), error))
                return IVP_STATUS_IO_ERROR;
            const uint32_t w = ReadBe32(header + 16);
            const uint32_t h = ReadBe32(header + 20);
            const uint8_t bit_depth = header[24];
            const uint8_t color_type = header[25];
            if (w == 0 || h == 0)
            {
                error = "PNG has zero dimensions";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            switch (color_type)
            {
            case 0:
                sixteen_bit = bit_depth == 16;
                format = sixteen_bit ? IVP_FORMAT_GRAY16 : IVP_FORMAT_GRAY8;
                break;
            case 2:
                sixteen_bit = bit_depth == 16;
                format = sixteen_bit ? IVP_FORMAT_RGB16 : IVP_FORMAT_RGB8;
                break;
            case 3:
                format = IVP_FORMAT_RGBA8;
                break;
            case 4:
            case 6:
                sixteen_bit = bit_depth == 16;
                format = sixteen_bit ? IVP_FORMAT_RGBA16 : IVP_FORMAT_RGBA8;
                break;
            default:
                error = "unsupported PNG color type";
                return IVP_STATUS_UNSUPPORTED;
            }
            width = w;
            height = h;
        }

        if (file->Size() > kMaxSingleImageBytes)
        {
            error = "single-block image file is too large to decode";
            return IVP_STATUS_OUT_OF_MEMORY;
        }
        std::vector<uint8_t> encoded;
        if (!file->ReadVector(0, file->Size(), encoded, error))
            return IVP_STATUS_IO_ERROR;
        uint32_t info_w = 0;
        uint32_t info_h = 0;
        uint32_t components = 0;
        if (!StbInfo(encoded.data(), encoded.size(), info_w, info_h, components,
                error))
            return IVP_STATUS_UNSUPPORTED;
        if (container == IVP_LOAD_CONTAINER_JPEG)
        {
            width = info_w;
            height = info_h;
            format = components == 1 ? IVP_FORMAT_GRAY8 : IVP_FORMAT_RGB8;
            sixteen_bit = false;
        }
        else if (info_w != width || info_h != height)
        {
            error = "PNG probe reported inconsistent dimensions";
            return IVP_STATUS_PLUGIN_ERROR;
        }

        out = std::make_unique<SingleImageAdapter>(file, container, format,
            container == IVP_LOAD_CONTAINER_JPEG ? IVP_LOAD_CODEC_JPEG
                                                 : IVP_LOAD_CODEC_PNG,
            sixteen_bit, width, height);
        return IVP_STATUS_OK;
    }
} // namespace imageloader
