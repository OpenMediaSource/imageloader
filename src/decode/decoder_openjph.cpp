#include "decoder_openjph.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <string>
#include <vector>

#ifdef IMAGELOADER_HAVE_OPENJPH
#include "ojph_codestream.h"
#include "ojph_file.h"
#include "ojph_mem.h"
#include "ojph_message.h"
#include "ojph_params.h"

#include "image_types.h"
#include "pixel_format.h"
#endif

namespace imageloader
{
#ifdef IMAGELOADER_HAVE_OPENJPH
    namespace
    {
        // OpenJPH reports hostile-codestream problems through a stream plus an
        // exception; the stream would only reach the host's stderr, so keep the
        // exception and drop the text.
        void SilenceMessages()
        {
            ojph::set_message_level(ojph::OJPH_MSG_NO_MSG);
        }

        IvpStatus Failure(const std::string& text, std::string& error)
        {
            error = "openjph: " + text;
            return IVP_STATUS_PLUGIN_ERROR;
        }

        // Reconstructed samples are already DC-level shifted for unsigned
        // components (ojph_tile.cpp applies -2^(depth-1) on the reversible path),
        // so only signed components need the offset back before scaling.
        uint16_t ValueToSixteen(double value, uint32_t bit_depth, bool is_signed)
        {
            const double max_value = static_cast<double>((1u << bit_depth) - 1u);
            if (is_signed)
                value += static_cast<double>(1u << (bit_depth - 1u));
            if (value <= 0.0)
                return 0;
            if (value >= max_value)
                return 0xffffu;
            // Land on the same 16-bit grid as every other decoded tile so the
            // cache never mixes differently scaled samples.
            return static_cast<uint16_t>(
                std::lround(value * 65535.0 / max_value));
        }

        // One row of one component. Reversible transforms hand back 32-bit
        // integers, irreversible ones hand back floats; pre_size is the leading
        // padding the wavelet reconstruction left in front of the visible row.
        double SampleAt(const ojph::line_buf& line, uint32_t x)
        {
            const size_t index = static_cast<size_t>(line.pre_size) + x;
            if (index >= line.size)
                return 0.0;
            if ((line.flags & ojph::line_buf::LFT_INTEGER) != 0)
                return static_cast<double>(line.i32[index]);
            return static_cast<double>(line.f32[index]);
        }

        IvpStatus DecodeImage(const DecodeBlockRequest& request, DecodedTile& out,
            std::string& error)
        {
            const auto started = std::chrono::steady_clock::now();
            if (request.data == nullptr || request.size == 0)
            {
                error = "openjph: empty codestream";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint32_t target = request.target_format;
            const uint32_t bytes_per_pixel = FormatBytesPerPixel(target);
            if (bytes_per_pixel == 0 || !IsSupportedOutputFormat(target))
            {
                error = "openjph: unsupported output format " +
                    std::to_string(target);
                return IVP_STATUS_INVALID_ARGUMENT;
            }

            SilenceMessages();
            ojph::codestream codestream;
            ojph::mem_infile infile;
            try
            {
                infile.open(request.data, request.size);
                codestream.read_headers(&infile);
                if (request.resolution_reduction > 0)
                {
                    // Both the data to read and the reconstruction can be reduced:
                    // the packet data of the finer resolutions is then skipped
                    // instead of being decoded and thrown away.
                    codestream.restrict_input_resolution(
                        request.resolution_reduction,
                        request.resolution_reduction);
                }
                codestream.set_planar(false);
                codestream.create();
            }
            catch (const std::exception& failure)
            {
                return Failure(failure.what(), error);
            }

            IvpStatus status = IVP_STATUS_OK;
            ojph::param_siz siz = codestream.access_siz();
            const ojph::ui32 components = siz.get_num_components();
            const uint32_t out_w = siz.get_recon_width(0);
            const uint32_t out_h = siz.get_recon_height(0);
            if (components == 0 || components > 4)
            {
                status = Failure("codestream has " + std::to_string(components) +
                        " components, only 1-4 are supported", error);
            }
            else if (out_w == 0 || out_h == 0)
            {
                status = Failure("codestream reconstructs to an empty image",
                    error);
            }
            else if (request.width != 0 && request.height != 0 &&
                (out_w != request.width || out_h != request.height))
            {
                // The caller derived the geometry from the codestream header, so a
                // mismatch means the header and the packets disagree.
                status = Failure("image decoded to " + std::to_string(out_w) + "x" +
                        std::to_string(out_h) + ", declared " +
                        std::to_string(request.width) + "x" +
                        std::to_string(request.height), error);
            }
            if (status != IVP_STATUS_OK)
            {
                try
                {
                    codestream.close();
                }
                catch (const std::exception&)
                {
                }
                return status;
            }

            // Interleaved output pulls one row per component at a time, which is
            // only well defined when every component shares the reference grid.
            for (ojph::ui32 c = 0; c < components; ++c)
            {
                if (siz.get_recon_width(c) != out_w ||
                    siz.get_recon_height(c) != out_h)
                {
                    status = Failure("component " + std::to_string(c) +
                        " is subsampled, only 4:4:4 HTJ2K is supported", error);
                    break;
                }
            }
            if (status != IVP_STATUS_OK)
            {
                try
                {
                    codestream.close();
                }
                catch (const std::exception&)
                {
                }
                return status;
            }

            uint32_t bit_depth[4] = { 0, 0, 0, 0 };
            bool is_signed[4] = { false, false, false, false };
            for (ojph::ui32 c = 0; c < components; ++c)
            {
                bit_depth[c] = siz.get_bit_depth(c);
                is_signed[c] = siz.is_signed(c);
                if (bit_depth[c] == 0 || bit_depth[c] > 16)
                {
                    status = Failure("component " + std::to_string(c) +
                        " has an unsupported bit depth", error);
                    break;
                }
            }
            if (status != IVP_STATUS_OK)
            {
                try
                {
                    codestream.close();
                }
                catch (const std::exception&)
                {
                }
                return status;
            }

            out.width = out_w;
            out.height = out_h;
            out.format = target;
            out.stride = out_w * bytes_per_pixel;
            out.pixels.assign(static_cast<size_t>(out.stride) * out_h, 0);

            try
            {
                for (uint32_t y = 0; y < out_h; ++y)
                {
                    // Interleaved mode returns the components of one row in order;
                    // the pulled index is checked so a decoder change cannot
                    // silently scramble channels. Keeping the four row pointers is
                    // enough because the next pull starts the next row.
                    ojph::line_buf* rows[4] = { nullptr, nullptr, nullptr,
                        nullptr };
                    for (ojph::ui32 c = 0; c < components; ++c)
                    {
                        ojph::ui32 comp_num = 0;
                        ojph::line_buf* line = codestream.pull(comp_num);
                        if (line == nullptr || comp_num != c)
                        {
                            status = Failure("codestream produced an unexpected "
                                "component order", error);
                            break;
                        }
                        rows[c] = line;
                    }
                    if (status != IVP_STATUS_OK)
                        break;

                    uint8_t* dst = out.pixels.data() +
                        static_cast<size_t>(y) * out.stride;
                    for (uint32_t x = 0; x < out_w; ++x)
                    {
                        uint16_t sample[4] = { 0, 0, 0, 0 };
                        for (ojph::ui32 c = 0; c < components; ++c)
                            sample[c] = ValueToSixteen(SampleAt(*rows[c], x),
                                bit_depth[c], is_signed[c]);
                        Rgba16 pixel;
                        if (components <= 2)
                        {
                            // Gray, or gray + alpha.
                            pixel.r = pixel.g = pixel.b = sample[0];
                            pixel.a = components == 2 ? sample[1] : 0xffffu;
                        }
                        else
                        {
                            pixel.r = sample[0];
                            pixel.g = sample[1];
                            pixel.b = sample[2];
                            pixel.a = components == 4 ? sample[3] : 0xffffu;
                        }
                        WriteRgba16(target, dst, x, pixel);
                    }
                }
            }
            catch (const std::exception& failure)
            {
                status = Failure(failure.what(), error);
            }
            try
            {
                codestream.close();
            }
            catch (const std::exception&)
            {
            }
            if (status != IVP_STATUS_OK)
                return status;

            out.source_bytes = request.size;
            out.decode_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count());
            return IVP_STATUS_OK;
        }

        class OpenJphBackend final : public IDecodeBackend
        {
        public:
            const char* Name() const override { return "openjph"; }
            uint32_t Kind() const override { return IVP_LOAD_BACKEND_CPU; }

            bool SupportsPixels(uint32_t codec) const override
            {
                // Part 15 only: a Part 1 codestream is left to OpenJPEG, which can
                // decode a single tile instead of the whole image.
                return codec == IVP_LOAD_CODEC_HTJ2K;
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
                return DecodeImage(request, out, error);
            }
        };
    } // namespace

    bool Htj2kSoftwareDecoderAvailable()
    {
        return true;
    }

    std::shared_ptr<IDecodeBackend> CreateOpenJphBackend()
    {
        return std::make_shared<OpenJphBackend>();
    }
#else
    bool Htj2kSoftwareDecoderAvailable()
    {
        return false;
    }

    std::shared_ptr<IDecodeBackend> CreateOpenJphBackend()
    {
        return nullptr;
    }
#endif
} // namespace imageloader
