#include "decoder_libjxl.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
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

        // JPEG XL's DC step covers one 8x8 block per sample pair, so its raster is
        // 1/8 of the frame in each direction.
        constexpr uint32_t kDcDivisor = 8;

        uint32_t CeilDivEight(uint32_t value)
        {
            return (value + kDcDivisor - 1) / kDcDivisor;
        }

        // libjxl cannot hand back a 1/8 raster: JxlDecoderFlushImage fills the
        // *full-resolution* output buffer with the upscaled DC image. Box-averaging
        // that buffer by eight therefore produces the level the adapter advertises
        // (18000x18000 -> 2250x2250). Edge blocks average only the samples that
        // exist, so a canvas that is not a multiple of eight does not darken its
        // last column and row. Samples arrive un-premultiplied, which is what the
        // decoder was asked for; averaging coverage and colour separately is what a
        // preview level wants, since the alternative bleeds colour into transparent
        // pixels — a fringe a downscaled preview would show far more clearly than
        // the tiny loss of accuracy at a soft edge.
        template <typename Sample>
        std::vector<uint8_t> ShrinkByEight(const std::vector<uint8_t>& source,
            uint32_t width, uint32_t height)
        {
            const uint32_t dc_width = CeilDivEight(width);
            const uint32_t dc_height = CeilDivEight(height);
            std::vector<uint8_t> shrunk(
                static_cast<size_t>(dc_width) * dc_height * 4 * sizeof(Sample), 0);
            const Sample* src = reinterpret_cast<const Sample*>(source.data());
            Sample* dst = reinterpret_cast<Sample*>(shrunk.data());
            for (uint32_t dy = 0; dy < dc_height; ++dy)
            {
                const uint32_t y0 = dy * kDcDivisor;
                const uint32_t y1 = std::min(y0 + kDcDivisor, height);
                for (uint32_t dx = 0; dx < dc_width; ++dx)
                {
                    const uint32_t x0 = dx * kDcDivisor;
                    const uint32_t x1 = std::min(x0 + kDcDivisor, width);
                    uint64_t sum[4] = {0, 0, 0, 0};
                    for (uint32_t y = y0; y < y1; ++y)
                    {
                        const Sample* row =
                            src + static_cast<size_t>(y) * width * 4;
                        for (uint32_t x = x0; x < x1; ++x)
                        {
                            for (uint32_t c = 0; c < 4; ++c)
                                sum[c] += row[static_cast<size_t>(x) * 4 + c];
                        }
                    }
                    const uint64_t count =
                        static_cast<uint64_t>(x1 - x0) * static_cast<uint64_t>(y1 - y0);
                    Sample* pixel =
                        dst + (static_cast<size_t>(dy) * dc_width + dx) * 4;
                    for (uint32_t c = 0; c < 4; ++c)
                    {
                        pixel[c] = static_cast<Sample>((sum[c] + count / 2) / count);
                    }
                }
            }
            return shrunk;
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
            // only reduced resolution the format offers is the DC step (1/8), so
            // any other factor must fail loudly instead of silently returning
            // full-resolution pixels.
            const bool want_dc = request.resolution_reduction == kJpegXlDcReduction;
            if (!want_dc && request.resolution_reduction != 0)
            {
                error = "libjxl: only the DC (1/8) level is decodable, requested " +
                    std::to_string(request.resolution_reduction);
                return IVP_STATUS_UNSUPPORTED;
            }

            // Same budget rule as dav1d: allow a decoded frame up to four times
            // the declared block so a slightly padded frame still fits, but never
            // more than the adapter's single-image ceiling. The DC path allocates
            // the same full-resolution buffer (the flush is what turns DC into that
            // raster), so scaling the allowance by the 1/8 block would reject every
            // image the adapter had already admitted.
            uint64_t pixel_limit = kDefaultMaxTilePixels;
            if (!want_dc && request.width != 0 && request.height != 0)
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
                    JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE |
                        (want_dc ? JXL_DEC_FRAME_PROGRESSION : 0)) != JXL_DEC_SUCCESS)
            {
                return Failure("cannot subscribe to decoder events", error);
            }
            if (want_dc)
            {
                // kDC is already the default; asking for it explicitly pins the
                // point the flush below is allowed at, so a future libjxl default
                // change cannot silently turn the DC level into a full decode.
                if (JxlDecoderSetProgressiveDetail(decoder.raw, kDC) != JXL_DEC_SUCCESS)
                    return Failure("cannot request the DC progressive step", error);
            }
            // The pipeline works on straight (un-premultiplied) alpha, matching
            // the JP2 and HEVC paths; orientation is applied so a `irot`/`imir`
            // encoded frame arrives upright, exactly as a viewer expects.
            JxlDecoderSetUnpremultiplyAlpha(decoder.raw, JXL_TRUE);
            JxlDecoderSetKeepOrientation(decoder.raw, JXL_FALSE);

            // Two ways in. A full frame gets the whole codestream and one
            // CloseInput, so a short codestream is an error rather than a request
            // for input that will never come. The DC step cannot work that way:
            // libjxl decodes every section it already has bytes for, so handing it
            // the whole file means it is past DC before any event can be reported,
            // and FlushImage — which requires HasDecodedDC() — is the only public
            // way to reach the state we want. So the DC path streams the
            // codestream in growing slices and asks for a flush after each one; the
            // first flush libjxl accepts is the DC image, and the slice that
            // reaches it is the data the DC step actually needs.
            size_t fed = 0;
            size_t slice = std::max<size_t>(64u * 1024u, request.size / 16u);
            bool input_closed = false;
            if (want_dc)
            {
                slice = std::min(slice, request.size);
                JxlDecoderSetInput(decoder.raw, request.data, slice);
                fed = slice;
            }
            else
            {
                JxlDecoderSetInput(decoder.raw, request.data, request.size);
                JxlDecoderCloseInput(decoder.raw);
                input_closed = true;
            }

            uint32_t out_w = 0;
            uint32_t out_h = 0;
            std::vector<uint8_t> buffer;
            const JxlPixelFormat pixel_format = {
                4, data_type, JXL_NATIVE_ENDIAN, 0};

            bool have_image = false;
            for (;;)
            {
                const JxlDecoderStatus status = JxlDecoderProcessInput(decoder.raw);
                if (status == JXL_DEC_ERROR)
                    return Failure("cannot decode the codestream", error);
                if (status == JXL_DEC_SUCCESS)
                    break;
                if (status == JXL_DEC_NEED_MORE_INPUT)
                {
                    if (!want_dc)
                    {
                        // CloseInput was called, so the codestream is genuinely short.
                        return Failure("codestream is truncated", error);
                    }
                    // The slice ran out. A flush that libjxl accepts means the DC
                    // image is complete; a refusal means it needs more bytes.
                    if (!buffer.empty() && out_w != 0 && out_h != 0 &&
                        JxlDecoderFlushImage(decoder.raw) == JXL_DEC_SUCCESS)
                    {
                        have_image = true;
                        break;
                    }
                    const size_t unprocessed = JxlDecoderReleaseInput(decoder.raw);
                    fed -= std::min(unprocessed, fed);
                    if (fed < request.size)
                    {
                        const size_t take = std::min(slice, request.size - fed);
                        if (JxlDecoderSetInput(decoder.raw, request.data + fed, take) !=
                            JXL_DEC_SUCCESS)
                        {
                            return Failure("cannot feed the next codestream slice",
                                error);
                        }
                        fed += take;
                        slice = std::min(slice * 2, request.size);
                        continue;
                    }
                    if (input_closed)
                        return Failure("codestream is truncated", error);
                    // Every byte has been offered and DC never became available:
                    // either the codestream is truncated or it has no DC step
                    // (modular lossless), so declare the end and decode in full.
                    JxlDecoderCloseInput(decoder.raw);
                    input_closed = true;
                    continue;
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
                if (status == JXL_DEC_FRAME_PROGRESSION)
                {
                    // libjxl reports the DC point directly when the slices happen
                    // to end there; the flush is the same call as above.
                    if (!want_dc)
                        continue;
                    if (buffer.empty() || out_w == 0 || out_h == 0)
                        return Failure("DC step reached before a pixel buffer", error);
                    if (JxlDecoderFlushImage(decoder.raw) != JXL_DEC_SUCCESS)
                        return Failure("cannot flush the DC image", error);
                    have_image = true;
                    break;
                }
                if (status == JXL_DEC_FULL_IMAGE)
                {
                    have_image = true;
                    if (want_dc)
                        break;
                    continue;
                }
                return Failure("unexpected decoder event " +
                    std::to_string(static_cast<int>(status)), error);
            }
            if (!have_image)
            {
                return Failure(want_dc ? "no DC step and no full image in the codestream"
                                       : "no pixels in the codestream",
                    error);
            }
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
            // a disagreement means one of the two misread the file. In DC mode the
            // full frame is what libjxl reports, so the check moves to the 1/8
            // raster the caller asked for.
            if (!want_dc && request.width != 0 && request.height != 0 &&
                (out_w != request.width || out_h != request.height))
            {
                error = "libjxl: decoded " + std::to_string(out_w) + "x" +
                    std::to_string(out_h) + ", block declares " +
                    std::to_string(request.width) + "x" +
                    std::to_string(request.height);
                return IVP_STATUS_PLUGIN_ERROR;
            }

            uint32_t result_w = out_w;
            uint32_t result_h = out_h;
            // `buffer` is the full-resolution raster in both modes; the DC branch
            // reads it, so it may only be moved out of on the full-resolution path.
            std::vector<uint8_t> pixels;
            if (want_dc)
            {
                result_w = CeilDivEight(out_w);
                result_h = CeilDivEight(out_h);
                if (request.width != 0 && request.height != 0 &&
                    (result_w != request.width || result_h != request.height))
                {
                    error = "libjxl: DC level is " + std::to_string(result_w) + "x" +
                        std::to_string(result_h) + ", block declares " +
                        std::to_string(request.width) + "x" +
                        std::to_string(request.height);
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                pixels = data_type == JXL_TYPE_UINT16
                    ? ShrinkByEight<uint16_t>(buffer, out_w, out_h)
                    : ShrinkByEight<uint8_t>(buffer, out_w, out_h);
            }
            else
            {
                pixels = std::move(buffer);
            }

            out.width = result_w;
            out.height = result_h;
            out.format = request.target_format;
            out.stride = result_w * bytes_per_pixel;
            out.pixels = std::move(pixels);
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



