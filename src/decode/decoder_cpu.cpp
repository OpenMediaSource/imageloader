#include "decoder_cpu.h"

#include <algorithm>

#include "pixel_format.h"

namespace imageloader
{
    bool CpuBackend::SupportsBytes(uint32_t codec) const
    {
        switch (codec)
        {
        case IVP_LOAD_CODEC_TIFF_NONE:
        case IVP_LOAD_CODEC_TIFF_PACKBITS:
        case IVP_LOAD_CODEC_TIFF_LZW:
        case IVP_LOAD_CODEC_TIFF_DEFLATE:
            return true;
        default:
            return false;
        }
    }

    IvpStatus CpuBackend::DecodeBytes(const DecodeBlockRequest& request,
        std::vector<uint8_t>& out, std::string& error)
    {
        // DecodeTiffBlock keys off the raw TIFF compression tag, so map the
        // contract codec back onto it rather than duplicating the codes.
        uint32_t tiff_compression = 1;
        switch (request.codec)
        {
        case IVP_LOAD_CODEC_TIFF_PACKBITS: tiff_compression = 32773; break;
        case IVP_LOAD_CODEC_TIFF_LZW: tiff_compression = 5; break;
        case IVP_LOAD_CODEC_TIFF_DEFLATE: tiff_compression = 8; break;
        default: tiff_compression = 1; break;
        }
        return DecodeTiffBlock(tiff_compression, request.data, request.size,
            request.expected_limit, request.min_expected, out, error);
    }

    bool CpuBackend::SupportsPixels(uint32_t codec) const
    {
        return codec == IVP_LOAD_CODEC_JPEG && StbAvailable();
    }

    IvpStatus CpuBackend::DecodePixels(const DecodeBlockRequest& request,
        DecodedTile& out, std::string& error)
    {
        std::vector<uint8_t> combined;
        const uint8_t* jpeg = request.data;
        size_t jpeg_size = request.size;
        if (request.tables != nullptr && !request.tables->empty())
        {
            combined = CombineJpegTables(*request.tables, request.data,
                request.size);
            jpeg = combined.data();
            jpeg_size = combined.size();
        }
        uint32_t decoded_w = 0;
        uint32_t decoded_h = 0;
        std::vector<uint16_t> rgba;
        std::string decode_error;
        const bool ok = StbDecodeJpegRgba16(jpeg, jpeg_size, decoded_w, decoded_h,
            rgba, decode_error);
        if (!ok && request.tables != nullptr && !request.tables->empty() &&
            request.size >= 2 && request.data[0] == 0xff &&
            request.data[1] == 0xd8)
        {
            // Some writers emit a self-contained table-less stream next to the
            // out-of-band JPEGTables; retry on the raw block before failing.
            decode_error.clear();
            if (!StbDecodeJpegRgba16(request.data, request.size, decoded_w,
                    decoded_h, rgba, decode_error))
            {
                error = "JPEG tile decode failed: " + decode_error;
                return IVP_STATUS_PLUGIN_ERROR;
            }
        }
        else if (!ok)
        {
            error = "JPEG tile decode failed: " + decode_error;
            return IVP_STATUS_PLUGIN_ERROR;
        }
        if (decoded_w < request.width || decoded_h < request.height)
        {
            error = "JPEG tile is smaller than its declared geometry";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        const uint32_t bpp = FormatBytesPerPixel(request.target_format);
        out.width = request.width;
        out.height = request.height;
        out.format = request.target_format;
        out.stride = request.width * bpp;
        out.pixels.assign(static_cast<size_t>(out.stride) * request.height, 0);
        for (uint32_t y = 0; y < request.height; ++y)
        {
            uint8_t* row = out.pixels.data() + static_cast<size_t>(y) * out.stride;
            for (uint32_t x = 0; x < request.width; ++x)
            {
                const size_t i = (static_cast<size_t>(y) * decoded_w + x) * 4u;
                const Rgba16 p{rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
                WriteRgba16(request.target_format, row, x, p);
            }
        }
        return IVP_STATUS_OK;
    }

    std::shared_ptr<IDecodeBackend> CreateCpuBackend()
    {
        return std::make_shared<CpuBackend>();
    }
} // namespace imageloader
