#include "format_hevc.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "decoder_backend.h"
#include "hevc_headers.h"
#include "imageloader/loader_contract.h"
#include "pixel_format.h"

namespace imageloader
{
    namespace
    {
        // The SPS/PPS sit next to the VPS at the head of a conforming stream; a
        // bounded prefix keeps PROBE/OPEN from reading a multi-gigabyte file.
        constexpr uint64_t kHevcProbeBytes = 1024ull * 1024ull;

        class HevcAdapter : public FormatAdapter
        {
        public:
            HevcAdapter(std::shared_ptr<FileReader> file, BackendSet* backends,
                uint32_t format, uint32_t width, uint32_t height)
                : file_(std::move(file)), backends_(backends)
            {
                level_.width = width;
                level_.height = height;
                level_.tile_width = 0;
                level_.tile_height = 0;
                level_.tiles_x = 0;
                level_.tiles_y = 0;
                level_.format = format;
                level_.compression = IVP_LOAD_CODEC_HEVC;
                level_.codec_profile = 0;
                level_.flags = IVP_LOAD_LEVEL_NO_RANDOM_ACCESS;
            }

            uint32_t Container() const override
            {
                return IVP_LOAD_CONTAINER_UNKNOWN;
            }
            uint32_t SourceFlags() const override
            {
                return IVP_LOAD_SOURCE_SINGLE_BLOCK |
                    IVP_LOAD_SOURCE_NO_RANDOM_ACCESS;
            }
            const char* FormatName() const override { return "HEVC"; }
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
            BackendSet* backends_ = nullptr;
            LevelInfo level_;
        };

        IvpStatus HevcAdapter::DecodeTile(uint32_t level, uint32_t tx,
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
            const uint32_t target =
                format == IVP_FORMAT_UNKNOWN ? level_.format : format;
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
            if (backends_ == nullptr)
            {
                error = "no decode backend set is attached";
                return IVP_STATUS_UNSUPPORTED;
            }

            DecodeBlockRequest request;
            request.codec = IVP_LOAD_CODEC_HEVC;
            request.data = bytes.data();
            request.size = bytes.size();
            request.width = level_.width;
            request.height = level_.height;
            request.target_format = target;
            // Decode straight into the caller's tile: it may arrive with a
            // recycled pixel buffer, and moving a local over it would throw that
            // buffer away and fault in fresh pages (design §7.2.6).
            out.ClearMeta();
            const IvpStatus status =
                backends_->DecodePixels(request, out, error);
            if (status != IVP_STATUS_OK)
            {
                out.pixels.clear();
                return status;
            }
            if (out.width != level_.width || out.height != level_.height ||
                out.format != target)
            {
                error = "decoded HEVC image geometry or format disagrees with its SPS";
                out.pixels.clear();
                return IVP_STATUS_PLUGIN_ERROR;
            }
            out.source_bytes = bytes.size();
            return IVP_STATUS_OK;
        }
    } // namespace

    IvpStatus CreateHevcAdapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error)
    {
        if (file == nullptr)
        {
            error = "HEVC source is missing a file reader";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        if (backends == nullptr ||
            !backends->CanDecodePixels(IVP_LOAD_CODEC_HEVC))
        {
            error = "HEVC decoder is not built in this configuration";
            return IVP_STATUS_UNSUPPORTED;
        }
        if (file->Size() > kMaxSingleImageBytes)
        {
            error = "single-block image file is too large to decode";
            return IVP_STATUS_OUT_OF_MEMORY;
        }
        const uint64_t probe_size =
            std::min<uint64_t>(file->Size(), kHevcProbeBytes);
        std::vector<uint8_t> head;
        if (!file->ReadVector(0, probe_size, head, error))
            return IVP_STATUS_IO_ERROR;
        HevcSequenceParams sps;
        bool found = false;
        if (!FindHevcSps(head.data(), head.size(), sps, found, error))
            return found ? IVP_STATUS_PLUGIN_ERROR : IVP_STATUS_UNSUPPORTED;
        if (sps.display_width == 0 || sps.display_height == 0)
        {
            error = "HEVC SPS has zero display dimensions";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        const bool sixteen_bit =
            sps.bit_depth_luma > 8 || sps.bit_depth_chroma > 8;
        const uint32_t format =
            sixteen_bit ? IVP_FORMAT_RGBA16 : IVP_FORMAT_RGBA8;
        out = std::make_unique<HevcAdapter>(file, backends, format,
            sps.display_width, sps.display_height);
        return IVP_STATUS_OK;
    }
} // namespace imageloader
