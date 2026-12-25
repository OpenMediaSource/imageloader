#include "decoder_openjpeg.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

#ifdef IMAGELOADER_HAVE_OPENJPEG
#include <openjpeg.h>

#include "image_types.h"
#include "pixel_format.h"
#include "format_jpeg2000.h"
#endif

namespace imageloader
{
#ifdef IMAGELOADER_HAVE_OPENJPEG
    namespace
    {
        // OpenJPEG pulls its input through byte callbacks, so a tile is decoded
        // straight out of the buffer the adapter assembled: no temp file, no
        // copy into an internal stream.
        struct MemoryStream
        {
            const uint8_t* data = nullptr;
            size_t size = 0;
            size_t offset = 0;
        };

        OPJ_SIZE_T StreamRead(void* buffer, OPJ_SIZE_T bytes, void* user)
        {
            MemoryStream* stream = static_cast<MemoryStream*>(user);
            if (stream->offset >= stream->size)
                return static_cast<OPJ_SIZE_T>(-1);
            const size_t available = stream->size - stream->offset;
            const size_t want = std::min<size_t>(bytes, available);
            std::memcpy(buffer, stream->data + stream->offset, want);
            stream->offset += want;
            return static_cast<OPJ_SIZE_T>(want);
        }

        OPJ_OFF_T StreamSkip(OPJ_OFF_T bytes, void* user)
        {
            MemoryStream* stream = static_cast<MemoryStream*>(user);
            if (bytes <= 0)
                return static_cast<OPJ_OFF_T>(-1);
            if (stream->offset >= stream->size)
                return static_cast<OPJ_OFF_T>(-1);
            const size_t available = stream->size - stream->offset;
            const size_t want = std::min<size_t>(static_cast<size_t>(bytes),
                available);
            stream->offset += want;
            return static_cast<OPJ_OFF_T>(want);
        }

        OPJ_BOOL StreamSeek(OPJ_OFF_T bytes, void* user)
        {
            MemoryStream* stream = static_cast<MemoryStream*>(user);
            if (bytes < 0 || static_cast<uint64_t>(bytes) > stream->size)
                return OPJ_FALSE;
            stream->offset = static_cast<size_t>(bytes);
            return OPJ_TRUE;
        }

        // The codestream in a hostile file is untrusted: warnings would only be
        // echoed to stderr, so every message is dropped and the return status is
        // the single source of truth.
        void QuietMessage(const char* message, void* user)
        {
            (void)message;
            (void)user;
        }

        struct CodecGuard
        {
            opj_codec_t* raw = nullptr;
            ~CodecGuard()
            {
                if (raw != nullptr)
                    opj_destroy_codec(raw);
            }
        };

        struct StreamGuard
        {
            opj_stream_t* raw = nullptr;
            ~StreamGuard()
            {
                if (raw != nullptr)
                    opj_stream_destroy(raw);
            }
        };

        struct ImageGuard
        {
            opj_image_t* raw = nullptr;
            ~ImageGuard()
            {
                if (raw != nullptr)
                    opj_image_destroy(raw);
            }
        };

        IvpStatus Failure(const std::string& text, std::string& error)
        {
            error = "openjpeg: " + text;
            return IVP_STATUS_PLUGIN_ERROR;
        }

        // Components may be subsampled (4:2:0 J2K) and differently sized at the
        // edge. Mapping proportionally onto the reference component is the nearest
        // neighbour upsample, and it also copes with components whose origins
        // differ by a pixel.
        uint32_t MapIndex(uint32_t index, uint32_t source_count,
            uint32_t target_count)
        {
            if (target_count <= 1 || source_count <= 1)
                return 0;
            const uint64_t mapped =
                static_cast<uint64_t>(index) * source_count / target_count;
            return static_cast<uint32_t>(std::min<uint64_t>(mapped,
                source_count - 1));
        }

        uint16_t ComponentToSixteen(const opj_image_comp_t& component,
            uint32_t cx, uint32_t cy)
        {
            if (component.data == nullptr || cx >= component.w || cy >= component.h)
                return 0;
            int32_t value = component.data[
                static_cast<size_t>(cy) * component.w + cx];
            if (component.sgnd)
                value += 1 << (component.prec - 1);
            if (component.prec >= 16)
                return static_cast<uint16_t>(
                    std::clamp<int32_t>(value >> (component.prec - 16), 0, 0xffff));
            const int32_t max_value = (1 << component.prec) - 1;
            value = std::clamp<int32_t>(value, 0, max_value);
            // Scale up so an 8-bit codestream lands on the same 16-bit grid as
            // every other decoded tile in the cache.
            const uint32_t scaled = static_cast<uint32_t>(
                (static_cast<uint64_t>(value) * 0xffffull) / max_value);
            return static_cast<uint16_t>(scaled);
        }

        // Raw unsigned sample. Palette indices are not colour values, so they must
        // not be rescaled onto the 16-bit grid the way samples are.
        uint32_t ComponentUnsigned(const opj_image_comp_t& component, uint32_t cx,
            uint32_t cy)
        {
            if (component.data == nullptr || cx >= component.w || cy >= component.h)
                return 0;
            int32_t value = component.data[
                static_cast<size_t>(cy) * component.w + cx];
            if (component.sgnd)
                value += 1 << (component.prec - 1);
            return value < 0 ? 0u : static_cast<uint32_t>(value);
        }

        // Sample mapped onto [0, 1] on the component's own scale. Needed by the
        // colour transforms, which are defined on normalised code values and not
        // on the 16-bit grid every decoded tile is normalised to.
        double ComponentToUnit(const opj_image_comp_t& component, uint32_t cx,
            uint32_t cy)
        {
            if (component.data == nullptr || cx >= component.w || cy >= component.h ||
                component.prec == 0)
                return 0.0;
            double value = static_cast<double>(component.data[
                static_cast<size_t>(cy) * component.w + cx]);
            if (component.sgnd)
                value += static_cast<double>(1 << (component.prec - 1));
            const double maximum = static_cast<double>((1u << component.prec) - 1);
            if (value < 0.0)
                value = 0.0;
            if (value > maximum)
                value = maximum;
            return value / maximum;
        }

        uint16_t UnitToSixteen(double value)
        {
            if (value <= 0.0)
                return 0;
            if (value >= 1.0)
                return 0xffffu;
            // Round rather than truncate: the sYCC matrix already costs a rounding
            // step, and truncating twice biases every channel downwards.
            return static_cast<uint16_t>(value * 65535.0 + 0.5);
        }

        IvpStatus DecodeTile(const DecodeBlockRequest& request, DecodedTile& out,
            std::string& error)
        {
            const auto started = std::chrono::steady_clock::now();
            if (request.data == nullptr || request.size == 0)
            {
                error = "openjpeg: empty codestream block";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint32_t target = request.target_format;
            const uint32_t bytes_per_pixel = FormatBytesPerPixel(target);
            if (bytes_per_pixel == 0 || !IsSupportedOutputFormat(target))
            {
                error = "openjpeg: unsupported output format " +
                    std::to_string(target);
                return IVP_STATUS_INVALID_ARGUMENT;
            }

            CodecGuard codec;
            codec.raw = opj_create_decompress(OPJ_CODEC_J2K);
            if (codec.raw == nullptr)
                return Failure("cannot create a decoder", error);
            opj_set_info_handler(codec.raw, QuietMessage, nullptr);
            opj_set_warning_handler(codec.raw, QuietMessage, nullptr);
            opj_set_error_handler(codec.raw, QuietMessage, nullptr);

            opj_dparameters_t parameters;
            opj_set_default_decoder_parameters(&parameters);
            if (!opj_setup_decoder(codec.raw, &parameters))
                return Failure("cannot set up the decoder", error);

            MemoryStream memory;
            memory.data = request.data;
            memory.size = request.size;
            StreamGuard stream;
            stream.raw = opj_stream_default_create(OPJ_TRUE);
            if (stream.raw == nullptr)
                return Failure("cannot create the input stream", error);
            opj_stream_set_user_data(stream.raw, &memory, nullptr);
            opj_stream_set_user_data_length(stream.raw,
                static_cast<OPJ_UINT64>(memory.size));
            opj_stream_set_read_function(stream.raw, StreamRead);
            opj_stream_set_skip_function(stream.raw, StreamSkip);
            opj_stream_set_seek_function(stream.raw, StreamSeek);

            ImageGuard image;
            if (!opj_read_header(stream.raw, codec.raw, &image.raw))
            {
                image.raw = nullptr; // OpenJPEG frees it on a failed header read
                return Failure("cannot read the codestream header", error);
            }
            if (image.raw == nullptr)
                return Failure("decoder returned no image", error);
            if (request.resolution_reduction > 0)
            {
                // Called after the header, exactly like opj_decompress -r: the
                // tile decoder then produces the reduced image directly instead of
                // decoding full resolution and throwing most of it away.
                if (!opj_set_decoded_resolution_factor(codec.raw,
                        request.resolution_reduction))
                    return Failure("resolution factor rejected", error);
            }
            // A viewport window is expressed in the codestream's own reference
            // grid, the same coordinates SIZ declares, so the decoder can stop
            // before it produces the parts nobody asked for.
            if (request.area_width != 0 && request.area_height != 0)
            {
                if (!opj_set_decode_area(codec.raw, image.raw,
                        static_cast<OPJ_INT32>(request.area_x),
                        static_cast<OPJ_INT32>(request.area_y),
                        static_cast<OPJ_INT32>(request.area_x + request.area_width),
                        static_cast<OPJ_INT32>(request.area_y + request.area_height)))
                    return Failure("decode area rejected", error);
            }
            // opj_decode would rebuild the whole image grid and leave every other
            // tile blank; the block is one tile, so ask for that tile explicitly.
            // The coarsest levels have tiles smaller than one sample, and there
            // the decoder can only be asked for the whole reduced image.
            if (request.tile_index == kWholeImageTile)
            {
                if (!opj_decode(codec.raw, stream.raw, image.raw))
                    return Failure("whole-image decode failed", error);
            }
            else if (!opj_get_decoded_tile(codec.raw, stream.raw, image.raw,
                    request.tile_index))
            {
                return Failure("tile " + std::to_string(request.tile_index) +
                        " failed to decode", error);
            }
            (void)opj_end_decompress(codec.raw, stream.raw);

            const opj_image_t& decoded = *image.raw;
            if (decoded.numcomps == 0 || decoded.comps == nullptr ||
                decoded.comps[0].data == nullptr || decoded.comps[0].w == 0 ||
                decoded.comps[0].h == 0)
                return Failure("decoded tile has no samples", error);
            // The reference component drives the output grid; deeper channels can
            // be 10/12/16 bit while an alpha or a chroma plane is shallower.
            const opj_image_comp_t& reference = decoded.comps[0];
            if (decoded.numcomps > 4)
                return Failure("codestream has an unsupported component count " +
                        std::to_string(decoded.numcomps), error);
            for (OPJ_UINT32 i = 0; i < decoded.numcomps; ++i)
            {
                if (decoded.comps[i].prec == 0 || decoded.comps[i].prec > 16)
                    return Failure("component " + std::to_string(i) +
                            " has an unsupported precision", error);
            }

            const uint32_t out_w = reference.w;
            const uint32_t out_h = reference.h;
            out.width = out_w;
            out.height = out_h;
            out.format = target;
            out.stride = out_w * bytes_per_pixel;
            out.pixels.assign(static_cast<size_t>(out.stride) * out_h, 0);

            // The container decides which component is opacity (JP2 `cdef`) and
            // what the channels mean (`colr`); "the last component" is only the
            // default for files that declare nothing.
            uint32_t alpha_index = kNoAlphaComponent;
            if (request.alpha_component != kNoAlphaComponent)
            {
                if (request.alpha_component >= decoded.numcomps)
                    return Failure("declared alpha component " +
                            std::to_string(request.alpha_component) +
                            " is outside the codestream", error);
                alpha_index = request.alpha_component;
            }
            else if (decoded.numcomps == 2 || decoded.numcomps == 4)
            {
                alpha_index = decoded.numcomps - 1;
            }
            const bool sycc = request.colour_space == kDecodeColourSycc;
            if (sycc && decoded.numcomps < 3)
                return Failure("sYCC codestream has fewer than three components",
                    error);
            // A paletted JP2 carries one component of indices; the colour only
            // exists in the `pclr` table, so the samples alone are meaningless.
            const Jpeg2000Palette* palette = request.palette;
            if (palette != nullptr && !palette->Present())
                palette = nullptr;
            if (palette != nullptr && decoded.numcomps != 1)
                return Failure("paletted codestream has " +
                        std::to_string(decoded.numcomps) +
                        " components, expected one index component", error);
            const bool alpha_from_component = alpha_index != kNoAlphaComponent;
            const opj_image_comp_t& alpha_component =
                decoded.comps[alpha_from_component ? alpha_index : 0];
            for (uint32_t y = 0; y < out_h; ++y)
            {
                uint8_t* row = out.pixels.data() +
                    static_cast<size_t>(y) * out.stride;
                const uint32_t alpha_y = alpha_from_component
                    ? MapIndex(y, alpha_component.h, out_h)
                    : 0;
                for (uint32_t x = 0; x < out_w; ++x)
                {
                    Rgba16 pixel;
                    if (palette != nullptr)
                    {
                        // The index is the sample itself, not a colour value, so it
                        // is read unsigned and compared against the table size.
                        const uint32_t index = ComponentUnsigned(reference, x, y);
                        uint16_t rgba[4] = { 0, 0, 0, 0 };
                        if (!Jpeg2000PaletteLookup(*palette, index, rgba))
                            return Failure("palette index " +
                                    std::to_string(index) + " is outside a table of " +
                                    std::to_string(palette->entries) + " entries",
                                error);
                        pixel.r = rgba[0];
                        pixel.g = rgba[1];
                        pixel.b = rgba[2];
                        pixel.a = 0xffffu;
                    }
                    else if (sycc)
                    {
                        // sYCC (ITU-T T.800 annex E) is JPEG's YCbCr applied to the
                        // component values: luma as is, chroma centred on mid-scale
                        // and subsampled, which MapIndex upsamples by nearest.
                        const opj_image_comp_t& cb_component = decoded.comps[1];
                        const opj_image_comp_t& cr_component = decoded.comps[2];
                        const double luma = ComponentToUnit(reference, x, y);
                        const double cb = ComponentToUnit(cb_component,
                                              MapIndex(x, cb_component.w, out_w),
                                              MapIndex(y, cb_component.h, out_h)) -
                            0.5;
                        const double cr = ComponentToUnit(cr_component,
                                              MapIndex(x, cr_component.w, out_w),
                                              MapIndex(y, cr_component.h, out_h)) -
                            0.5;
                        pixel.r = UnitToSixteen(luma + 1.402 * cr);
                        pixel.g = UnitToSixteen(
                            luma - 0.344136 * cb - 0.714136 * cr);
                        pixel.b = UnitToSixteen(luma + 1.772 * cb);
                    }
                    else if (decoded.numcomps <= 2)
                    {
                        const uint16_t gray = ComponentToSixteen(reference, x, y);
                        pixel.r = gray;
                        pixel.g = gray;
                        pixel.b = gray;
                    }
                    else
                    {
                        const opj_image_comp_t& green = decoded.comps[1];
                        const opj_image_comp_t& blue = decoded.comps[2];
                        pixel.r = ComponentToSixteen(reference, x, y);
                        pixel.g = ComponentToSixteen(green,
                            MapIndex(x, green.w, out_w),
                            MapIndex(y, green.h, out_h));
                        pixel.b = ComponentToSixteen(blue,
                            MapIndex(x, blue.w, out_w),
                            MapIndex(y, blue.h, out_h));
                    }
                    pixel.a = alpha_from_component
                        ? ComponentToSixteen(alpha_component,
                              MapIndex(x, alpha_component.w, out_w), alpha_y)
                        : 0xffffu;
                    WriteRgba16(target, row, x, pixel);
                }
            }

            out.source_bytes = request.size;
            out.decode_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count());
            return IVP_STATUS_OK;
        }

        class OpenJpegBackend final : public IDecodeBackend
        {
        public:
            const char* Name() const override { return "openjpeg"; }
            uint32_t Kind() const override { return IVP_LOAD_BACKEND_CPU; }

            bool SupportsPixels(uint32_t codec) const override
            {
                // HTJ2K is Part 15 and goes through OpenJPH; claiming it here would
                // make a plain Part 1 decoder answer HTJ2K blocks.
                return codec == IVP_LOAD_CODEC_JPEG2000;
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
                return DecodeTile(request, out, error);
            }
        };
    } // namespace

    bool Jpeg2000SoftwareDecoderAvailable()
    {
        return true;
    }

    std::shared_ptr<IDecodeBackend> CreateOpenJpegBackend()
    {
        return std::make_shared<OpenJpegBackend>();
    }
#else
    bool Jpeg2000SoftwareDecoderAvailable()
    {
        return false;
    }

    std::shared_ptr<IDecodeBackend> CreateOpenJpegBackend()
    {
        return nullptr;
    }
#endif
} // namespace imageloader
