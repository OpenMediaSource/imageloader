#ifndef IMAGELOADER_DECODER_CPU_H
#define IMAGELOADER_DECODER_CPU_H

#include <memory>

#include "decoder_backend.h"

namespace imageloader
{
    // The CPU reference backend: LZW/PackBits/Deflate through decoder_tiff_codecs
    // and JPEG through stb. Every other backend must agree with it inside the
    // acceptance tolerance (§14), so it stays the fallback of last resort.
    class CpuBackend : public IDecodeBackend
    {
    public:
        const char* Name() const override { return "cpu"; }
        uint32_t Kind() const override { return IVP_LOAD_BACKEND_CPU; }

        bool SupportsBytes(uint32_t codec) const override;
        IvpStatus DecodeBytes(const DecodeBlockRequest& request,
            std::vector<uint8_t>& out, std::string& error) override;

        bool SupportsPixels(uint32_t codec) const override;
        IvpStatus DecodePixels(const DecodeBlockRequest& request,
            DecodedTile& out, std::string& error) override;
    };

    std::shared_ptr<IDecodeBackend> CreateCpuBackend();
} // namespace imageloader

#endif // IMAGELOADER_DECODER_CPU_H
