#ifndef IMAGELOADER_DECODER_BACKEND_H
#define IMAGELOADER_DECODER_BACKEND_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "image_types.h"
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

    // One compressed block as the adapter located it. The format adapter owns
    // container semantics (where the block is, how planes and predictors work);
    // a backend only turns compressed bytes into samples or pixels, which is the
    // seam a hardware decoder plugs into (§7.1).
    struct DecodeBlockRequest
    {
        uint32_t codec = IVP_LOAD_CODEC_UNKNOWN;
        const uint8_t* data = nullptr;
        size_t size = 0;
        // TIFF JPEGTables, when the container keeps them out of band.
        const std::vector<uint8_t>* tables = nullptr;
        // Declared block geometry; decoders that yield pixels must cover it.
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t target_format = IVP_FORMAT_UNKNOWN;
        // Wavelet codecs only: log2 of the DWT resolution reduction, i.e. decode
        // the block at 1/2^N of its full resolution. The adapter derives it from
        // the level index, so a zoomed-out viewport never decodes full-res data.
        uint32_t resolution_reduction = 0;
        // Wavelet codecs only: which tile of the codestream this block is. Tile
        // decoders need it because the codestream keeps a single tile grid while
        // the block itself is one tile.
        uint32_t tile_index = 0;
        // Byte-stream codecs: the adapter checks the expansion against these.
        size_t expected_limit = 0;
        size_t min_expected = 0;
    };

    class IDecodeBackend
    {
    public:
        virtual ~IDecodeBackend() = default;

        virtual const char* Name() const = 0;
        // IVP_LOAD_BACKEND_*: what INFO.backend_active and the fallback counter
        // report when this backend serves a call.
        virtual uint32_t Kind() const = 0;

        // False when this backend cannot serve anything on this machine: no GPU,
        // a driver without the needed decoder profile, or a device that was lost
        // and has not been rebuilt. The set skips an unavailable backend
        // everywhere, so it neither serves a block nor counts as a fallback and
        // INFO must not advertise its capability (§7.1: missing ≠ failed).
        virtual bool Available() const { return true; }

        // True when the backend would attempt this codec at all. Kept so callers
        // can ask "does anyone other than the CPU claim this codec" without
        // duplicating the byte/pixel split.
        bool Claims(uint32_t codec) const
        {
            return SupportsBytes(codec) || SupportsPixels(codec);
        }

        // Byte-stream codecs (none/PackBits/LZW/Deflate): decompress the block and
        // leave predictors and plane interleaving to the adapter.
        virtual bool SupportsBytes(uint32_t codec) const
        {
            (void)codec;
            return false;
        }
        virtual IvpStatus DecodeBytes(const DecodeBlockRequest& request,
            std::vector<uint8_t>& out, std::string& error)
        {
            (void)request;
            (void)out;
            error = "backend cannot decode byte streams";
            return IVP_STATUS_UNSUPPORTED;
        }

        // Codecs whose decoder yields display pixels directly, so there is no
        // meaningful intermediate byte layout (JPEG today, HEVC/J2K later).
        virtual bool SupportsPixels(uint32_t codec) const
        {
            (void)codec;
            return false;
        }
        virtual IvpStatus DecodePixels(const DecodeBlockRequest& request,
            DecodedTile& out, std::string& error)
        {
            (void)request;
            (void)out;
            error = "backend cannot decode to pixels";
            return IVP_STATUS_UNSUPPORTED;
        }
    };
} // namespace imageloader

#endif // IMAGELOADER_DECODER_BACKEND_H
