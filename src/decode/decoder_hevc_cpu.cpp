#include "decoder_hevc_cpu.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#ifdef IMAGELOADER_HAVE_LIBDE265
#include <libde265/de265.h>

#include "image_types.h"
#include "pixel_format.h"
#endif

namespace imageloader
{
#ifdef IMAGELOADER_HAVE_LIBDE265
    namespace
    {
        // A still is one picture, so the decoder is created per call: it keeps no
        // state worth carrying across blocks, and one context per tile is what
        // makes concurrent tile decodes safe (libde265 forbids sharing a context
        // between threads).
        struct De265Context
        {
            de265_decoder_context* raw = nullptr;

            ~De265Context()
            {
                if (raw != nullptr)
                    de265_free_decoder(raw);
            }
        };

        int ReadSample(const uint8_t* plane, int stride, int x, int y, int bits)
        {
            if (bits <= 8)
                return plane[static_cast<size_t>(y) * stride + x];
            const uint16_t* row = reinterpret_cast<const uint16_t*>(
                plane + static_cast<size_t>(y) * stride);
            return row[x];
        }

        // BT.709 limited range, the same transfer the hardware path applies, so a
        // hardware and a software decode of the same still stay comparable.
        // Returns the sample mapped to 0..1; neutral chroma is 0.5.
        double LimitedUnit(int sample, int bits, int black, int span)
        {
            const double unit = (sample - (black << (bits - 8))) /
                static_cast<double>(span << (bits - 8));
            if (unit <= 0.0)
                return 0.0;
            if (unit >= 1.0)
                return 1.0;
            return unit;
        }

        uint16_t ToSixteen(double unit)
        {
            if (unit <= 0.0)
                return 0;
            if (unit >= 1.0)
                return 0xffffu;
            return static_cast<uint16_t>(std::lround(unit * 65535.0));
        }

        IvpStatus Failure(const std::string& text, std::string& error)
        {
            error = "libde265: " + text;
            return IVP_STATUS_PLUGIN_ERROR;
        }

        IvpStatus DecodeStill(const DecodeBlockRequest& request, DecodedTile& out,
            std::string& error)
        {
            if (request.data == nullptr || request.size == 0)
            {
                error = "libde265: empty block";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const auto started = std::chrono::steady_clock::now();

            De265Context decoder;
            decoder.raw = de265_new_decoder();
            if (decoder.raw == nullptr)
                return Failure("cannot allocate a decoder context", error);

            // A grid cell is small, so anything far above the declared geometry is
            // a hostile or broken stream; the limit turns that into an error
            // instead of an allocation.
            de265_security_limits limits = *de265_get_security_limits(decoder.raw);
            uint64_t pixel_limit = kDefaultMaxTilePixels;
            if (request.width != 0 && request.height != 0)
            {
                pixel_limit = std::min<uint64_t>(pixel_limit,
                    static_cast<uint64_t>(request.width) * request.height * 4ull);
            }
            limits.max_image_size_pixels =
                static_cast<uint32_t>(std::min<uint64_t>(pixel_limit, 0xffffffffull));
            de265_set_security_limits(decoder.raw, &limits);

            de265_error status = de265_push_data(decoder.raw, request.data,
                static_cast<int>(request.size), 0, nullptr);
            if (!de265_isOK(status))
                return Failure(de265_get_error_text(status), error);
            status = de265_flush_data(decoder.raw);
            if (!de265_isOK(status))
                return Failure(de265_get_error_text(status), error);

            const de265_image* image = nullptr;
            std::string decode_error;
            for (int step = 0; step < 512 && image == nullptr; ++step)
            {
                int more = 0;
                status = de265_decode(decoder.raw, &more);
                if (!de265_isOK(status))
                {
                    decode_error = de265_get_error_text(status);
                    break;
                }
                image = de265_get_next_picture(decoder.raw);
                if (image != nullptr || more == 0)
                    break;
            }
            if (image == nullptr)
            {
                if (!decode_error.empty())
                    return Failure(decode_error, error);
                return Failure("no picture in the block", error);
            }

            const int coded_w = de265_get_image_width(image, 0);
            const int coded_h = de265_get_image_height(image, 0);
            if (coded_w <= 0 || coded_h <= 0)
                return Failure("decoded picture has no size", error);
            if (request.width != 0 && request.height != 0 &&
                (coded_w < static_cast<int>(request.width) ||
                    coded_h < static_cast<int>(request.height)))
            {
                error = "libde265: picture is " + std::to_string(coded_w) + "x" +
                    std::to_string(coded_h) + ", block declares " +
                    std::to_string(request.width) + "x" +
                    std::to_string(request.height);
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const uint32_t out_w = request.width != 0
                ? request.width
                : static_cast<uint32_t>(coded_w);
            const uint32_t out_h = request.height != 0
                ? request.height
                : static_cast<uint32_t>(coded_h);

            const int luma_bits = de265_get_bits_per_pixel(image, 0);
            int stride_y = 0;
            const uint8_t* plane_y = de265_get_image_plane(image, 0, &stride_y);
            if (plane_y == nullptr || luma_bits < 8 || luma_bits > 16)
                return Failure("unsupported luma plane", error);

            const de265_chroma chroma = de265_get_chroma_format(image);
            int sub_x = 1;
            int sub_y = 1;
            switch (chroma)
            {
            case de265_chroma_mono:
                sub_x = 0;
                sub_y = 0;
                break;
            case de265_chroma_420:
                sub_x = 1;
                sub_y = 1;
                break;
            case de265_chroma_422:
                sub_x = 1;
                sub_y = 0;
                break;
            case de265_chroma_444:
                sub_x = 0;
                sub_y = 0;
                break;
            default:
                return Failure("unsupported chroma format", error);
            }

            int stride_cb = 0;
            int stride_cr = 0;
            const uint8_t* plane_cb = nullptr;
            const uint8_t* plane_cr = nullptr;
            int chroma_bits = luma_bits;
            if (sub_x != 0 || sub_y != 0)
            {
                chroma_bits = de265_get_bits_per_pixel(image, 1);
                plane_cb = de265_get_image_plane(image, 1, &stride_cb);
                plane_cr = de265_get_image_plane(image, 2, &stride_cr);
                if (plane_cb == nullptr || plane_cr == nullptr ||
                    chroma_bits < 8 || chroma_bits > 16)
                {
                    return Failure("unsupported chroma plane", error);
                }
            }

            const uint32_t bytes_per_pixel = FormatBytesPerPixel(request.target_format);
            if (bytes_per_pixel == 0)
            {
                error = "libde265: unknown output format " +
                    std::to_string(request.target_format);
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            out.width = out_w;
            out.height = out_h;
            out.format = request.target_format;
            out.stride = out_w * bytes_per_pixel;
            out.pixels.assign(static_cast<size_t>(out.stride) * out_h, 0);

            const bool mono = sub_x == 0 && sub_y == 0;
            for (uint32_t y = 0; y < out_h; ++y)
            {
                uint8_t* row = out.pixels.data() + static_cast<size_t>(y) * out.stride;
                const int chroma_y = static_cast<int>(y) >> sub_y;
                for (uint32_t x = 0; x < out_w; ++x)
                {
                    const int luma = ReadSample(plane_y, stride_y,
                        static_cast<int>(x), static_cast<int>(y), luma_bits);
                    const double luma_unit = LimitedUnit(luma, luma_bits, 16, 219);
                    double cb_unit = 0.0;
                    double cr_unit = 0.0;
                    if (!mono)
                    {
                        const int chroma_x = static_cast<int>(x) >> sub_x;
                        cb_unit = LimitedUnit(ReadSample(plane_cb, stride_cb,
                                          chroma_x, chroma_y, chroma_bits),
                                      chroma_bits, 16, 224) -
                            0.5;
                        cr_unit = LimitedUnit(ReadSample(plane_cr, stride_cr,
                                          chroma_x, chroma_y, chroma_bits),
                                      chroma_bits, 16, 224) -
                            0.5;
                    }
                    Rgba16 pixel;
                    pixel.r = ToSixteen(luma_unit + 1.5748 * cr_unit);
                    pixel.g = ToSixteen(luma_unit - 0.1873 * cb_unit - 0.4681 * cr_unit);
                    pixel.b = ToSixteen(luma_unit + 1.8556 * cb_unit);
                    pixel.a = 0xffffu;
                    WriteRgba16(request.target_format, row, x, pixel);
                }
            }

            out.source_bytes = request.size;
            out.decode_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count());
            return IVP_STATUS_OK;
        }

        class HevcCpuBackend final : public IDecodeBackend
        {
        public:
            const char* Name() const override { return "libde265"; }
            uint32_t Kind() const override { return IVP_LOAD_BACKEND_CPU; }

            bool SupportsPixels(uint32_t codec) const override
            {
                return codec == IVP_LOAD_CODEC_HEVC;
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
                return DecodeStill(request, out, error);
            }
        };
    } // namespace

    bool HevcSoftwareDecoderAvailable()
    {
        return true;
    }

    std::shared_ptr<IDecodeBackend> CreateHevcCpuBackend()
    {
        return std::make_shared<HevcCpuBackend>();
    }
#else
    bool HevcSoftwareDecoderAvailable()
    {
        return false;
    }

    std::shared_ptr<IDecodeBackend> CreateHevcCpuBackend()
    {
        return nullptr;
    }
#endif
} // namespace imageloader
