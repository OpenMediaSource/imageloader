#include "decoder_libjxl.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#ifdef IMAGELOADER_HAVE_LIBJXL
#include <jxl/decode.h>
#include <jxl/thread_parallel_runner.h>

#include "image_types.h"
#include "pixel_format.h"
#endif

namespace imageloader
{
#ifdef IMAGELOADER_HAVE_LIBJXL
    namespace
    {
        struct DecoderGuard
        {
            JxlDecoder* raw = nullptr;

            ~DecoderGuard()
            {
                if (raw != nullptr)
                    JxlDecoderDestroy(raw);
            }
        };

        struct RunnerGuard
        {
            void* raw = nullptr;

            ~RunnerGuard()
            {
                if (raw != nullptr)
                    JxlThreadParallelRunnerDestroy(raw);
            }
        };

        IvpStatus Failure(const std::string& text, std::string& error)
        {
            error = "libjxl: " + text;
            return IVP_STATUS_PLUGIN_ERROR;
        }

        // The backend always yields interleaved RGBA, the same layout the other
        // pixel backends produce; the requested target format only picks the
        // sample width. Anything else would need a channel-shuffling pass that
        // belongs to the adapter, not here.
        bool ResolveOutputType(uint32_t target, JxlDataType& type)
        {
            if (!IsSupportedOutputFormat(target))
                return false;
            type = IsSixteenBitFormat(target) ? JXL_TYPE_UINT16 : JXL_TYPE_UINT8;
            return true;
        }

        IvpStatus DecodeStill(const DecodeBlockRequest& request, DecodedTile& out,
            std::string& error)
        {
            const auto started = std::chrono::steady_clock::now();
            if (request.codec != IVP_LOAD_CODEC_JPEG_XL)
            {
                error = "libjxl: request is not a JPEG XL codestream";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            if (request.data == nullptr || request.size == 0)
                return Failure("empty codestream", error);

            JxlDataType data_type = JXL_TYPE_UINT8;
            if (!ResolveOutputType(request.target_format, data_type))
            {
                error = "libjxl: unsupported output format " +
                    std::to_string(request.target_format);
                return IVP_STATUS_UNSUPPORTED;
            }
            // JPEG XL decodes a codestream as one unit: there is no tile, and the
            // resolution levels a `jxl` DC frame would give are not wired up yet,
            // so a sub-resolution request must fail loudly instead of silently
            // returning full-resolution pixels.
            if (request.resolution_reduction != 0)
            {
                error = "libjxl: JPEG XL resolution levels are not decoded yet";
                return IVP_STATUS_UNSUPPORTED;
            }

            // Same budget rule as dav1d: allow a decoded frame up to four times
            // the declared block so a slightly padded frame still fits, but never
            // more than the adapter's single-image ceiling.
            uint64_t pixel_limit = kDefaultMaxTilePixels;
            if (request.width != 0 && request.height != 0)
            {
                const uint64_t requested =
                    static_cast<uint64_t>(request.width) * request.height;
                if (requested <= pixel_limit / 4)
                    pixel_limit = requested * 4;
            }

            DecoderGuard decoder;
            decoder.raw = JxlDecoderCreate(nullptr);
            if (decoder.raw == nullptr)
            {
                error = "libjxl: cannot create a decoder";
                return IVP_STATUS_OUT_OF_MEMORY;
            }

            // Multi-threaded group decoding: a WSI-sized frame is tens of
            // megapixels and the single-threaded path is an order of magnitude
            // slower on the same machine.
            RunnerGuard runner;
            runner.raw = JxlThreadParallelRunnerCreate(nullptr,
                JxlThreadParallelRunnerDefaultNumWorkerThreads());
            if (runner.raw != nullptr)
            {
                if (JxlDecoderSetParallelRunner(decoder.raw,
                        JxlThreadParallelRunner, runner.raw) != JXL_DEC_SUCCESS)
                {
                    return Failure("cannot install the parallel runner", error);
                }
            }

            if (JxlDecoderSubscribeEvents(decoder.raw,
                    JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS)
            {
                return Failure("cannot subscribe to decoder events", error);
            }
            // The pipeline works on straight (un-premultiplied) alpha, matching
            // the JP2 and HEVC paths; orientation is applied so a `irot`/`imir`
            // encoded frame arrives upright, exactly as a viewer expects.
            JxlDecoderSetUnpremultiplyAlpha(decoder.raw, JXL_TRUE);
            JxlDecoderSetKeepOrientation(decoder.raw, JXL_FALSE);

            JxlDecoderSetInput(decoder.raw, request.data, request.size);
            JxlDecoderCloseInput(decoder.raw);

            uint32_t out_w = 0;
            uint32_t out_h = 0;
            std::vector<uint8_t> buffer;
            const JxlPixelFormat pixel_format = {
                4, data_type, JXL_NATIVE_ENDIAN, 0};

            bool have_pixels = false;
            for (;;)
            {
                const JxlDecoderStatus status = JxlDecoderProcessInput(decoder.raw);
                if (status == JXL_DEC_ERROR)
                    return Failure("cannot decode the codestream", error);
                if (status == JXL_DEC_SUCCESS)
                    break;
                if (status == JXL_DEC_NEED_MORE_INPUT)
                {
                    // CloseInput was called, so the codestream is genuinely short.
                    return Failure("codestream is truncated", error);
                }
                if (status == JXL_DEC_BASIC_INFO)
                {
                    JxlBasicInfo info{};
                    if (JxlDecoderGetBasicInfo(decoder.raw, &info) != JXL_DEC_SUCCESS)
                        return Failure("cannot read the basic info", error);
                    if (info.have_animation)
                    {
                        error = "libjxl: animated JPEG XL is not supported";
                        return IVP_STATUS_UNSUPPORTED;
                    }
                    if (info.xsize == 0 || info.ysize == 0)
                        return Failure("image has no size", error);
                    if (static_cast<uint64_t>(info.xsize) * info.ysize > pixel_limit)
                    {
                        error = "libjxl: decoded image exceeds the pixel budget";
                        return IVP_STATUS_OUT_OF_MEMORY;
                    }
                    out_w = info.xsize;
                    out_h = info.ysize;
                    continue;
                }
                if (status == JXL_DEC_COLOR_ENCODING)
                {
                    // Deliberately not forwarded to a CMS: like the JP2 and HEVC
                    // paths, the backend hands back samples in the codestream's
                    // own colour encoding and leaves display conversion to the
                    // caller. Without a CMS, libjxl's own default already gives
                    // XYB (lossy) images an sRGB rendering.
                    continue;
                }
                if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER)
                {
                    if (out_w == 0 || out_h == 0)
                        return Failure("pixel buffer requested before the size",
                            error);
                    size_t buffer_size = 0;
                    if (JxlDecoderImageOutBufferSize(decoder.raw, &pixel_format,
                            &buffer_size) != JXL_DEC_SUCCESS)
                    {
                        return Failure("cannot size the output buffer", error);
                    }
                    buffer.assign(buffer_size, 0);
                    if (JxlDecoderSetImageOutBuffer(decoder.raw, &pixel_format,
                            buffer.data(), buffer.size()) != JXL_DEC_SUCCESS)
                    {
                        return Failure("cannot attach the output buffer", error);
                    }
                    continue;
                }
                if (status == JXL_DEC_FULL_IMAGE)
                {
                    have_pixels = true;
                    continue;
                }
                return Failure("unexpected decoder event " +
                    std::to_string(static_cast<int>(status)), error);
            }
            if (!have_pixels)
                return Failure("no pixels in the codestream", error);
            if (out_w == 0 || out_h == 0)
                return Failure("decoded image has no size", error);

            const uint32_t bytes_per_pixel = FormatBytesPerPixel(request.target_format);
            if (bytes_per_pixel == 0)
            {
                error = "libjxl: unknown output format " +
                    std::to_string(request.target_format);
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint64_t expected =
                static_cast<uint64_t>(out_w) * out_h * bytes_per_pixel;
            if (expected != buffer.size())
            {
                return Failure("decoder produced " + std::to_string(buffer.size()) +
                    " bytes, expected " + std::to_string(expected), error);
            }
            // The adapter derives geometry from the SizeHeader it parsed itself;
            // a disagreement means one of the two misread the file.
            if (request.width != 0 && request.height != 0 &&
                (out_w != request.width || out_h != request.height))
            {
                error = "libjxl: decoded " + std::to_string(out_w) + "x" +
                    std::to_string(out_h) + ", block declares " +
                    std::to_string(request.width) + "x" +
                    std::to_string(request.height);
                return IVP_STATUS_PLUGIN_ERROR;
            }

            out.width = out_w;
            out.height = out_h;
            out.format = request.target_format;
            out.stride = out_w * bytes_per_pixel;
            out.pixels = std::move(buffer);
            out.source_bytes = request.size;
            out.decode_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count());
            return IVP_STATUS_OK;
        }

        class LibJxlBackend final : public IDecodeBackend
        {
        public:
            const char* Name() const override { return "libjxl"; }
            uint32_t Kind() const override { return IVP_LOAD_BACKEND_CPU; }

            bool SupportsPixels(uint32_t codec) const override
            {
                return codec == IVP_LOAD_CODEC_JPEG_XL;
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
                return DecodeStill(request, out, error);
            }
        };
    } // namespace

    bool JpegXlSoftwareDecoderAvailable()
    {
        return true;
    }

    std::shared_ptr<IDecodeBackend> CreateLibJxlBackend()
    {
        return std::make_shared<LibJxlBackend>();
    }
#else
    bool JpegXlSoftwareDecoderAvailable()
    {
        return false;
    }

    std::shared_ptr<IDecodeBackend> CreateLibJxlBackend()
    {
        return nullptr;
    }
#endif
} // namespace imageloader
