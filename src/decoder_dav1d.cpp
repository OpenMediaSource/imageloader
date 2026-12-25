#include "decoder_dav1d.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>

#ifdef IMAGELOADER_HAVE_DAV1D
#include <dav1d/dav1d.h>

#include "image_types.h"
#include "pixel_format.h"
#endif

namespace imageloader
{
#ifdef IMAGELOADER_HAVE_DAV1D
    namespace
    {
        struct ContextGuard
        {
            Dav1dContext* raw = nullptr;

            ~ContextGuard()
            {
                if (raw != nullptr)
                    dav1d_close(&raw);
            }
        };

        struct DataGuard
        {
            Dav1dData data{};

            ~DataGuard() { dav1d_data_unref(&data); }
        };

        struct PictureGuard
        {
            Dav1dPicture picture{};

            ~PictureGuard()
            {
                if (picture.ref != nullptr || picture.data[0] != nullptr ||
                    picture.data[1] != nullptr || picture.data[2] != nullptr)
                {
                    dav1d_picture_unref(&picture);
                }
            }
        };

        IvpStatus Failure(const std::string& text, std::string& error)
        {
            error = "dav1d: " + text;
            return IVP_STATUS_PLUGIN_ERROR;
        }

        int ReadSample(const void* plane, ptrdiff_t stride, int x, int y,
            int bits)
        {
            const uint8_t* row = static_cast<const uint8_t*>(plane) +
                static_cast<size_t>(y) * static_cast<size_t>(stride);
            if (bits <= 8)
                return row[x];
            return reinterpret_cast<const uint16_t*>(row)[x];
        }

        double ClampUnit(double unit)
        {
            if (unit <= 0.0)
                return 0.0;
            if (unit >= 1.0)
                return 1.0;
            return unit;
        }

        double SampleUnit(int sample, int bits, bool full_range, bool chroma)
        {
            const int max_value = (1 << bits) - 1;
            if (full_range)
                return ClampUnit(static_cast<double>(sample) / max_value);
            const int scale = 1 << (bits - 8);
            const int black = 16 * scale;
            const int span = (chroma ? 224 : 219) * scale;
            return ClampUnit(
                static_cast<double>(sample - black) / static_cast<double>(span));
        }

        uint16_t ToSixteen(double unit)
        {
            if (unit <= 0.0)
                return 0;
            if (unit >= 1.0)
                return 0xffffu;
            return static_cast<uint16_t>(std::lround(unit * 65535.0));
        }

        bool ResolveMatrix(Dav1dMatrixCoefficients matrix, bool& identity,
            double& kr, double& kb)
        {
            identity = false;
            switch (matrix)
            {
            case DAV1D_MC_IDENTITY:
                identity = true;
                return true;
            case DAV1D_MC_BT709:
                kr = 0.2126;
                kb = 0.0722;
                return true;
            case DAV1D_MC_UNKNOWN:
            case DAV1D_MC_BT470BG:
            case DAV1D_MC_BT601:
                kr = 0.299;
                kb = 0.114;
                return true;
            case DAV1D_MC_BT2020_NCL:
                kr = 0.2627;
                kb = 0.0593;
                return true;
            default:
                return false;
            }
        }

        IvpStatus DecodeStill(const DecodeBlockRequest& request, DecodedTile& out,
            std::string& error)
        {
            if (request.data == nullptr || request.size == 0)
            {
                error = "dav1d: empty block";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            if (request.codec != IVP_LOAD_CODEC_AV1)
            {
                error = "dav1d: unsupported codec";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint32_t target = request.target_format;
            if (!IsSupportedOutputFormat(target))
            {
                error = "dav1d: unknown output format " +
                    std::to_string(target);
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const auto started = std::chrono::steady_clock::now();

            uint64_t pixel_limit = kDefaultMaxTilePixels;
            if (request.width != 0 && request.height != 0)
            {
                const uint64_t requested =
                    static_cast<uint64_t>(request.width) * request.height;
                if (requested <= pixel_limit / 4)
                    pixel_limit = requested * 4;
            }

            Dav1dSettings settings;
            dav1d_default_settings(&settings);
            settings.n_threads = 1;
            settings.max_frame_delay = 1;
            settings.all_layers = 1;
            settings.apply_grain = 1;
            settings.frame_size_limit = static_cast<unsigned>(
                std::min<uint64_t>(pixel_limit, 0xffffffffull));

            ContextGuard context;
            int status = dav1d_open(&context.raw, &settings);
            if (status < 0 || context.raw == nullptr)
                return Failure("cannot open a decoder context", error);

            DataGuard input;
            uint8_t* buffer = dav1d_data_create(&input.data, request.size);
            if (buffer == nullptr)
                return Failure("cannot allocate decoder input", error);
            std::memcpy(buffer, request.data, request.size);

            PictureGuard result;
            bool have_picture = false;
            bool finished = false;
            for (int step = 0; step < 64 && !finished; ++step)
            {
                if (input.data.sz > 0)
                {
                    status = dav1d_send_data(context.raw, &input.data);
                    if (status < 0 && status != DAV1D_ERR(EAGAIN))
                        return Failure("cannot submit the AV1 block", error);
                }

                Dav1dPicture candidate{};
                status = dav1d_get_picture(context.raw, &candidate);
                if (status == 0)
                {
                    if (!have_picture)
                    {
                        result.picture = candidate;
                        have_picture = true;
                    }
                    else
                    {
                        dav1d_picture_unref(&candidate);
                    }
                    if (input.data.sz == 0)
                        finished = true;
                }
                else if (status == DAV1D_ERR(EAGAIN))
                {
                    if (input.data.sz == 0)
                        finished = true;
                }
                else
                {
                    return Failure("cannot decode the AV1 block", error);
                }
            }
            if (!have_picture)
                return Failure("no picture in the block", error);

            const Dav1dPicture& picture = result.picture;
            if (picture.p.w <= 0 || picture.p.h <= 0 ||
                picture.data[0] == nullptr)
            {
                return Failure("decoded picture has no size", error);
            }
            if (request.width != 0 && request.height != 0 &&
                (picture.p.w < static_cast<int>(request.width) ||
                    picture.p.h < static_cast<int>(request.height)))
            {
                error = "dav1d: picture is " + std::to_string(picture.p.w) +
                    "x" + std::to_string(picture.p.h) + ", block declares " +
                    std::to_string(request.width) + "x" +
                    std::to_string(request.height);
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const uint32_t out_w = request.width != 0
                ? request.width
                : static_cast<uint32_t>(picture.p.w);
            const uint32_t out_h = request.height != 0
                ? request.height
                : static_cast<uint32_t>(picture.p.h);
            if (static_cast<uint64_t>(out_w) * out_h > pixel_limit)
            {
                error = "dav1d: decoded picture exceeds the pixel budget";
                return IVP_STATUS_OUT_OF_MEMORY;
            }

            int sub_x = 0;
            int sub_y = 0;
            switch (picture.p.layout)
            {
            case DAV1D_PIXEL_LAYOUT_I400:
                sub_x = 0;
                sub_y = 0;
                break;
            case DAV1D_PIXEL_LAYOUT_I420:
                sub_x = 1;
                sub_y = 1;
                break;
            case DAV1D_PIXEL_LAYOUT_I422:
                sub_x = 1;
                sub_y = 0;
                break;
            case DAV1D_PIXEL_LAYOUT_I444:
                sub_x = 0;
                sub_y = 0;
                break;
            default:
                return Failure("unsupported pixel layout", error);
            }
            const int bits = picture.p.bpc;
            if (bits < 8 || bits > 12)
                return Failure("unsupported bits per component", error);
            const bool mono = picture.p.layout == DAV1D_PIXEL_LAYOUT_I400;
            if (!mono && (picture.data[1] == nullptr ||
                             picture.data[2] == nullptr ||
                             picture.stride[1] <= 0))
            {
                return Failure("missing chroma plane", error);
            }
            if (picture.stride[0] <= 0)
                return Failure("invalid luma stride", error);

            const Dav1dSequenceHeader* sequence = picture.seq_hdr;
            const bool full_range = sequence != nullptr && sequence->color_range;
            bool identity = false;
            double kr = 0.2126;
            double kb = 0.0722;
            const Dav1dMatrixCoefficients matrix =
                sequence != nullptr ? sequence->mtrx : DAV1D_MC_UNKNOWN;
            if (!ResolveMatrix(matrix, identity, kr, kb))
            {
                error = "dav1d: unsupported color matrix";
                return IVP_STATUS_UNSUPPORTED;
            }
            const double denom = 1.0 - kr - kb;
            const double cb_to_g = denom > 0.0 ? 2.0 * (1.0 - kb) * kb / denom : 0.0;
            const double cr_to_g = denom > 0.0 ? 2.0 * (1.0 - kr) * kr / denom : 0.0;

            const uint32_t bytes_per_pixel = FormatBytesPerPixel(target);
            if (bytes_per_pixel == 0)
            {
                error = "dav1d: unknown output format " + std::to_string(target);
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            out.width = out_w;
            out.height = out_h;
            out.format = target;
            out.stride = out_w * bytes_per_pixel;
            out.pixels.assign(static_cast<size_t>(out.stride) * out_h, 0);

            for (uint32_t y = 0; y < out_h; ++y)
            {
                uint8_t* row = out.pixels.data() +
                    static_cast<size_t>(y) * out.stride;
                const int chroma_y = static_cast<int>(y) >> sub_y;
                for (uint32_t x = 0; x < out_w; ++x)
                {
                    const int luma = ReadSample(picture.data[0],
                        picture.stride[0], static_cast<int>(x),
                        static_cast<int>(y), bits);
                    Rgba16 pixel;
                    if (mono)
                    {
                        pixel.r = pixel.g = pixel.b = ToSixteen(
                            SampleUnit(luma, bits, full_range, false));
                    }
                    else
                    {
                        const int chroma_x = static_cast<int>(x) >> sub_x;
                        const int cb = ReadSample(picture.data[1],
                            picture.stride[1], chroma_x, chroma_y, bits);
                        const int cr = ReadSample(picture.data[2],
                            picture.stride[1], chroma_x, chroma_y, bits);
                        const double luma_unit =
                            SampleUnit(luma, bits, full_range, false);
                        const double cb_unit =
                            SampleUnit(cb, bits, full_range, true);
                        const double cr_unit =
                            SampleUnit(cr, bits, full_range, true);
                        if (identity)
                        {
                            pixel.r = ToSixteen(cr_unit);
                            pixel.g = ToSixteen(luma_unit);
                            pixel.b = ToSixteen(cb_unit);
                        }
                        else
                        {
                            const double cb_offset = cb_unit - 0.5;
                            const double cr_offset = cr_unit - 0.5;
                            pixel.r = ToSixteen(
                                luma_unit + 2.0 * (1.0 - kr) * cr_offset);
                            pixel.g = ToSixteen(luma_unit -
                                cb_to_g * cb_offset - cr_to_g * cr_offset);
                            pixel.b = ToSixteen(
                                luma_unit + 2.0 * (1.0 - kb) * cb_offset);
                        }
                    }
                    pixel.a = 0xffffu;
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

        class Dav1dBackend final : public IDecodeBackend
        {
        public:
            const char* Name() const override { return "dav1d"; }
            uint32_t Kind() const override { return IVP_LOAD_BACKEND_CPU; }

            bool SupportsPixels(uint32_t codec) const override
            {
                return codec == IVP_LOAD_CODEC_AV1;
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
                return DecodeStill(request, out, error);
            }
        };
    } // namespace

    bool Av1SoftwareDecoderAvailable()
    {
        return true;
    }

    std::shared_ptr<IDecodeBackend> CreateDav1dBackend()
    {
        return std::make_shared<Dav1dBackend>();
    }
#else
    bool Av1SoftwareDecoderAvailable()
    {
        return false;
    }

    std::shared_ptr<IDecodeBackend> CreateDav1dBackend()
    {
        return nullptr;
    }
#endif
} // namespace imageloader
