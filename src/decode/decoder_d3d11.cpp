#include "decoder_d3d11.h"

#include <windows.h>

#include <d3d11.h>
#include <dxva.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "av1_dxva.h"
#include "av1_parser.h"
#include "gpu_context.h"
#include "hevc_parser.h"

namespace imageloader
{
    namespace
    {
        template <class T>
        class Com
        {
        public:
            Com() = default;
            Com(const Com&) = delete;
            Com& operator=(const Com&) = delete;
            ~Com()
            {
                if (ptr_ != nullptr)
                    ptr_->Release();
            }
            T** Put() { return &ptr_; }
            T* Get() const { return ptr_; }
            T* operator->() const { return ptr_; }
            explicit operator bool() const { return ptr_ != nullptr; }

        private:
            T* ptr_ = nullptr;
        };

        std::string Hex(HRESULT hr)
        {
            char buffer[32] = {};
            std::snprintf(buffer, sizeof(buffer), "0x%08lx",
                static_cast<unsigned long>(hr));
            return buffer;
        }

        bool IsDeviceLost(HRESULT hr)
        {
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR)
            {
                // The backend must stop claiming work and let the CPU take over;
                // GpuContext rebuilds on first use (§7.1 device loss).
                GpuContext::Instance().MarkLost();
                return true;
            }
            return false;
        }

        // BT.709 limited range, 8-bit. The hardware decoder returns NV12 in the
        // video's own matrix; stills are tagged BT.709 by every encoder that
        // matters, and the tile cache stores RGBA so the choice has to be made
        // once here rather than deferred to the sampler.
        uint8_t Clamp8(int value)
        {
            return static_cast<uint8_t>(value < 0 ? 0 : (value > 255 ? 255 : value));
        }

        void ConvertNv12(const uint8_t* plane_y, uint32_t stride_y,
            const uint8_t* plane_uv, uint32_t stride_uv, uint32_t width,
            uint32_t height, std::vector<uint8_t>& rgba)
        {
            rgba.resize(static_cast<size_t>(width) * height * 4);
            uint8_t* out = rgba.data();
            for (uint32_t y = 0; y < height; ++y)
            {
                const uint8_t* row_y = plane_y + static_cast<size_t>(y) * stride_y;
                const uint8_t* row_uv =
                    plane_uv + static_cast<size_t>(y / 2) * stride_uv;
                for (uint32_t x = 0; x < width; ++x)
                {
                    const int luma = (static_cast<int>(row_y[x]) - 16) * 298;
                    const int u = static_cast<int>(row_uv[(x / 2) * 2]) - 128;
                    const int v = static_cast<int>(row_uv[(x / 2) * 2 + 1]) - 128;
                    const int r = (luma + 409 * v + 128) >> 8;
                    const int g = (luma - 100 * u - 208 * v + 128) >> 8;
                    const int b = (luma + 516 * u + 128) >> 8;
                    uint8_t* pixel = out + (static_cast<size_t>(y) * width + x) * 4;
                    pixel[0] = Clamp8(r);
                    pixel[1] = Clamp8(g);
                    pixel[2] = Clamp8(b);
                    pixel[3] = 255;
                }
            }
        }

        // Everything a codec hands the driver for one picture. The buffers are
        // named the way D3D11_VIDEO_DECODER_BUFFER_DESC wants them and are
        // submitted in the order FFmpeg uses: picture parameters, bitstream,
        // slice control. HEVC codes no picture parameters (its picture
        // description travels inside the slice data), AV1 needs all three.
        struct DecodeSubmission
        {
            // IVP_LOAD_CODEC_* of the picture, for the profile/config lookups.
            uint32_t codec = IVP_LOAD_CODEC_UNKNOWN;
            const char* label = "d3d11-video";
            // AV1: DXVA_PicParams_AV1. Empty for HEVC.
            const void* picture = nullptr;
            size_t picture_size = 0;
            // NAL units with start codes (HEVC) or the tile group payload (AV1).
            const uint8_t* bitstream = nullptr;
            size_t bitstream_size = 0;
            // DXVA_Slice_HEVC_Short[] or DXVA_Tile_AV1[].
            const void* slices = nullptr;
            size_t slice_size = 0;
            uint32_t coded_width = 0;
            uint32_t coded_height = 0;
            // The picture as the container declares it; a difference against the
            // coded size is cropped after read-back, not decoded differently.
            uint32_t display_width = 0;
            uint32_t display_height = 0;
        };

        // One hardware decode, start to finish: surfaces, decoder, the buffers
        // the D3D11 video API takes, the frame, and the read-back.
        class DecodeFrame
        {
        public:
            DecodeFrame(ID3D11Device* device, ID3D11DeviceContext* context,
                ID3D11VideoDevice* video, ID3D11VideoContext* video_context)
                : device_(device)
                , context_(context)
                , video_(video)
                , video_context_(video_context)
            {
            }

            IvpStatus Decode(const GUID& profile,
                const D3D11_VIDEO_DECODER_CONFIG& config,
                const DecodeSubmission& submission, DecodedTile& out,
                std::string& error);

        private:
            bool CreateSurfaces(const GUID& profile, uint32_t width, uint32_t height,
                std::string& error);
            bool CreateDecoder(const GUID& profile, const D3D11_VIDEO_DECODER_CONFIG& config,
                uint32_t width, uint32_t height, std::string& error);
            bool Submit(const DecodeSubmission& submission, std::string& error);
            bool ReadBack(const DecodeSubmission& submission, DecodedTile& out,
                std::string& error);

            ID3D11Device* device_ = nullptr;
            ID3D11DeviceContext* context_ = nullptr;
            ID3D11VideoDevice* video_ = nullptr;
            ID3D11VideoContext* video_context_ = nullptr;

            Com<ID3D11Texture2D> output_;
            Com<ID3D11VideoDecoderOutputView> output_view_;
            Com<ID3D11VideoDecoder> decoder_;
            Com<ID3D11Texture2D> staging_;
            uint32_t width_ = 0;
            uint32_t height_ = 0;
        };

        bool DecodeFrame::CreateSurfaces(const GUID& profile, uint32_t width,
            uint32_t height, std::string& error)
        {
            // NV12 needs even dimensions; the parser has already refused odd
            // coded sizes, so a mismatch here is a bug rather than input.
            width_ = width;
            height_ = height;

            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_NV12;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_DEFAULT;
            // The Intel driver (and therefore most decode-only drivers) accepts
            // an NV12 decoder output view only on a texture bound for DECODER;
            // RENDER_TARGET and DECODER|RENDER_TARGET are both refused with
            // E_INVALIDARG, measured on HD Graphics 530. Read-back goes through a
            // separate staging copy, so no render-target binding is needed.
            desc.BindFlags = D3D11_BIND_DECODER;
            HRESULT hr = device_->CreateTexture2D(&desc, nullptr, output_.Put());
            if (FAILED(hr))
            {
                if (IsDeviceLost(hr))
                {
                    error = "d3d11-video: device lost creating the output surface";
                    return false;
                }
                error = "d3d11-video: CreateTexture2D(NV12) failed " + Hex(hr);
                return false;
            }

            D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC view_desc{};
            view_desc.DecodeProfile = profile;
            view_desc.ViewDimension = D3D11_VDOV_DIMENSION_TEXTURE2D;
            view_desc.Texture2D.ArraySlice = 0;
            hr = video_->CreateVideoDecoderOutputView(output_.Get(), &view_desc,
                output_view_.Put());
            if (FAILED(hr))
            {
                error = "d3d11-video: CreateVideoDecoderOutputView failed " +
                    Hex(hr);
                return false;
            }
            return true;
        }

        bool DecodeFrame::CreateDecoder(const GUID& profile,
            const D3D11_VIDEO_DECODER_CONFIG& config, uint32_t width,
            uint32_t height, std::string& error)
        {
            D3D11_VIDEO_DECODER_DESC desc{};
            desc.Guid = profile;
            desc.SampleWidth = width;
            desc.SampleHeight = height;
            desc.OutputFormat = DXGI_FORMAT_NV12;
            const HRESULT hr = video_->CreateVideoDecoder(&desc, &config,
                decoder_.Put());
            if (FAILED(hr))
            {
                if (IsDeviceLost(hr))
                {
                    error = "d3d11-video: device lost creating the decoder";
                    return false;
                }
                error = "d3d11-video: CreateVideoDecoder failed " + Hex(hr);
                return false;
            }
            return true;
        }

        // Copies one buffer into the slice of driver memory the API hands out for
        // it and records the descriptor SubmitDecoderBuffers needs.
        class BufferWriter
        {
        public:
            BufferWriter(ID3D11VideoContext* video_context,
                ID3D11VideoDecoder* decoder,
                D3D11_VIDEO_DECODER_BUFFER_DESC* descriptors, UINT& count)
                : video_context_(video_context)
                , decoder_(decoder)
                , descriptors_(descriptors)
                , count_(count)
            {
            }

            // `pad_to` is 1 for "copy exactly" and 128 for the bitstream buffer,
            // which some drivers read in fixed-size chunks; the padding never
            // exceeds the buffer capacity.
            bool Write(D3D11_VIDEO_DECODER_BUFFER_TYPE type, const void* data,
                size_t size, size_t pad_to, std::string& error)
            {
                UINT capacity = 0;
                void* target = nullptr;
                HRESULT hr = video_context_->GetDecoderBuffer(decoder_, type,
                    &capacity, &target);
                if (FAILED(hr) || target == nullptr)
                {
                    error = "d3d11-video: GetDecoderBuffer(" +
                        std::to_string(static_cast<int>(type)) + ") failed " +
                        Hex(hr);
                    return false;
                }
                if (capacity < size)
                {
                    video_context_->ReleaseDecoderBuffer(decoder_, type);
                    error = "d3d11-video: driver buffer " +
                        std::to_string(static_cast<int>(type)) + " too small (" +
                        std::to_string(capacity) + " < " +
                        std::to_string(size) + ")";
                    return false;
                }
                std::memcpy(target, data, size);
                size_t copied = size;
                if (pad_to > 1)
                {
                    const size_t remainder = size % pad_to;
                    if (remainder != 0)
                    {
                        const size_t pad = std::min(pad_to - remainder,
                            static_cast<size_t>(capacity) - size);
                        std::memset(static_cast<uint8_t*>(target) + size, 0, pad);
                        copied += pad;
                    }
                }
                video_context_->ReleaseDecoderBuffer(decoder_, type);

                D3D11_VIDEO_DECODER_BUFFER_DESC& desc = descriptors_[count_++];
                desc.BufferType = type;
                desc.BufferIndex = 0;
                desc.DataOffset = 0;
                desc.DataSize = static_cast<UINT>(copied);
                return true;
            }

        private:
            ID3D11VideoContext* video_context_ = nullptr;
            ID3D11VideoDecoder* decoder_ = nullptr;
            D3D11_VIDEO_DECODER_BUFFER_DESC* descriptors_ = nullptr;
            UINT& count_;
        };

        bool DecodeFrame::Submit(const DecodeSubmission& submission,
            std::string& error)
        {
            HRESULT hr = video_context_->DecoderBeginFrame(decoder_.Get(),
                output_view_.Get(), 0, nullptr);
            if (FAILED(hr))
            {
                if (IsDeviceLost(hr))
                {
                    error = "d3d11-video: device lost in DecoderBeginFrame";
                    return false;
                }
                error = "d3d11-video: DecoderBeginFrame failed " + Hex(hr);
                return false;
            }

            D3D11_VIDEO_DECODER_BUFFER_DESC buffers[3] = {};
            UINT buffer_count = 0;
            BufferWriter writer(video_context_, decoder_.Get(), buffers,
                buffer_count);

            // Picture parameters come first: AV1 carries the whole frame header
            // here, and drivers size the slice-control reads from it.
            if (submission.picture != nullptr && submission.picture_size > 0)
            {
                if (!writer.Write(D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS,
                        submission.picture, submission.picture_size, 1, error))
                {
                    video_context_->DecoderEndFrame(decoder_.Get());
                    return false;
                }
            }

            // Bitstream: the NAL units (HEVC) or the tile group payload (AV1).
            if (!writer.Write(D3D11_VIDEO_DECODER_BUFFER_BITSTREAM,
                    submission.bitstream, submission.bitstream_size, 128, error))
            {
                video_context_->DecoderEndFrame(decoder_.Get());
                return false;
            }

            // Slice control: DXVA_Slice_HEVC_Short entries (already padded to the
            // API's three-entry minimum by the caller) or one DXVA_Tile_AV1 per
            // tile.
            if (!writer.Write(D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL,
                    submission.slices, submission.slice_size, 1, error))
            {
                video_context_->DecoderEndFrame(decoder_.Get());
                return false;
            }

            const HRESULT submit = video_context_->SubmitDecoderBuffers(
                decoder_.Get(), buffer_count, buffers);
            const HRESULT end = video_context_->DecoderEndFrame(decoder_.Get());
            if (FAILED(submit))
            {
                if (IsDeviceLost(submit))
                {
                    error = "d3d11-video: device lost in SubmitDecoderBuffers";
                    return false;
                }
                error = "d3d11-video: SubmitDecoderBuffers failed " + Hex(submit);
                return false;
            }
            if (FAILED(end))
            {
                if (IsDeviceLost(end))
                {
                    error = "d3d11-video: device lost in DecoderEndFrame";
                    return false;
                }
                error = "d3d11-video: DecoderEndFrame failed " + Hex(end);
                return false;
            }
            return true;
        }

        bool DecodeFrame::ReadBack(const DecodeSubmission& submission,
            DecodedTile& out, std::string& error)
        {
            D3D11_TEXTURE2D_DESC desc{};
            output_->GetDesc(&desc);
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            desc.MiscFlags = 0;
            HRESULT hr = device_->CreateTexture2D(&desc, nullptr, staging_.Put());
            if (FAILED(hr))
            {
                error = "d3d11-video: CreateTexture2D(staging) failed " + Hex(hr);
                return false;
            }
            context_->CopyResource(staging_.Get(), output_.Get());

            D3D11_MAPPED_SUBRESOURCE mapped{};
            hr = context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
            if (FAILED(hr))
            {
                if (IsDeviceLost(hr))
                {
                    error = "d3d11-video: device lost mapping the read-back";
                    return false;
                }
                error = "d3d11-video: Map(staging) failed " + Hex(hr);
                return false;
            }

            const uint8_t* base = static_cast<const uint8_t*>(mapped.pData);
            const uint8_t* plane_y = base;
            const uint8_t* plane_uv = base + mapped.RowPitch * desc.Height;

            // A driver that returns S_OK and writes nothing leaves the surface at
            // its cleared state: luma all zero, meaning full black after the
            // matrix. That is a real decode failure for the caller but must not be
            // counted as a backend fallback (a fallback would silently switch a
            // whole session to the CPU), so it is reported as a warning and the
            // block is served as decoded.
            bool blank = true;
            for (uint32_t y = 0; y < submission.coded_height && blank; ++y)
            {
                const uint8_t* row = plane_y + static_cast<size_t>(y) * mapped.RowPitch;
                for (uint32_t x = 0; x < submission.coded_width; ++x)
                {
                    if (row[x] != 0)
                    {
                        blank = false;
                        break;
                    }
                }
            }
            if (blank && submission.coded_width != 0 && submission.coded_height != 0)
            {
                const std::string warning = std::string("d3d11-video: ") +
                    submission.label + " decode wrote an all-zero surface (" +
                    std::to_string(submission.coded_width) + "x" +
                    std::to_string(submission.coded_height) +
                    "); the driver accepted the submission but produced no "
                    "picture (design §7.2.2)";
                GpuContext::Instance().NoteWarning(warning);
            }

            ConvertNv12(plane_y, mapped.RowPitch, plane_uv, mapped.RowPitch,
                submission.coded_width, submission.coded_height, out.pixels);
            context_->Unmap(staging_.Get(), 0);

            out.width = submission.coded_width;
            out.height = submission.coded_height;
            out.stride = submission.coded_width * 4;
            out.format = IVP_FORMAT_RGBA8;
            out.source_bytes = 0;
            return true;
        }

        IvpStatus DecodeFrame::Decode(const GUID& profile,
            const D3D11_VIDEO_DECODER_CONFIG& config,
            const DecodeSubmission& submission, DecodedTile& out,
            std::string& error)
        {
            const uint32_t width = submission.coded_width;
            const uint32_t height = submission.coded_height;
            if ((width & 1u) != 0 || (height & 1u) != 0)
            {
                error = "d3d11-video: NV12 output needs even coded dimensions";
                return IVP_STATUS_UNSUPPORTED;
            }

            if (!CreateSurfaces(profile, width, height, error))
                return IVP_STATUS_UNSUPPORTED;
            if (!CreateDecoder(profile, config, width, height, error))
                return IVP_STATUS_UNSUPPORTED;
            if (!Submit(submission, error))
                return IVP_STATUS_UNSUPPORTED;
            if (!ReadBack(submission, out, error))
                return IVP_STATUS_UNSUPPORTED;

            // The tile reports the picture as the container declared it: the
            // codec's own padding (HEVC conformance window, AV1 render size) is
            // cropped here rather than pushed to the sampler, because it is not
            // image content.
            const uint32_t display_width = submission.display_width != 0
                ? submission.display_width
                : width;
            const uint32_t display_height = submission.display_height != 0
                ? submission.display_height
                : height;
            if (display_width != width || display_height != height)
            {
                if (display_width == 0 || display_height == 0 ||
                    display_width > width || display_height > height)
                {
                    error = "d3d11-video: conformance window outside the picture";
                    return IVP_STATUS_UNSUPPORTED;
                }
                std::vector<uint8_t> cropped(
                    static_cast<size_t>(display_width) * display_height * 4);
                for (uint32_t y = 0; y < display_height; ++y)
                {
                    std::memcpy(
                        cropped.data() + static_cast<size_t>(y) * display_width * 4,
                        out.pixels.data() + static_cast<size_t>(y) * out.stride,
                        static_cast<size_t>(display_width) * 4);
                }
                out.pixels.swap(cropped);
                out.width = display_width;
                out.height = display_height;
                out.stride = display_width * 4;
            }
            return IVP_STATUS_OK;
        }

        class D3d11Backend : public IDecodeBackend
        {
        public:
            const char* Name() const override { return "d3d11-video"; }

            uint32_t Kind() const override { return IVP_LOAD_BACKEND_HARDWARE; }

            // Unavailable on a machine without a hardware D3D11 device. The set
            // then behaves exactly as a CPU-only build, which is the contract's
            // requirement for "the plugin reports what it can actually do".
            bool Available() const override
            {
                return GpuContext::Instance().Available();
            }

            // Only codecs whose bitstream this build can describe to the driver
            // are claimed. Claiming without that would turn every block into a
            // hardware failure and pollute hardware_fallbacks. JPEG never appears
            // here: D3D11 Video has no JPEG profile at all (design §7.2.1).
            //
            // Each codec has its own switch (IMAGELOADER_D3D11_DECODE_HEVC /
            // IMAGELOADER_D3D11_DECODE_AV1) because the evidence is per codec:
            // on the only machine measured (Intel HD Graphics 530, Win11) the
            // driver reports HEVC_VLD_MAIN and accepts the whole submission with
            // S_OK, then writes nothing — the surface reads back as zeros for
            // every buffer layout tried. A codec is therefore claimed only when a
            // switch says a machine was found that really decodes it.
            bool SupportsPixels(uint32_t codec) const override
            {
#ifdef IMAGELOADER_D3D11_DECODE_HEVC
                if (codec == IVP_LOAD_CODEC_HEVC)
                    return GpuContext::Instance().HasProfile(codec);
#endif
#ifdef IMAGELOADER_D3D11_DECODE_AV1
                if (codec == IVP_LOAD_CODEC_AV1)
                    return GpuContext::Instance().HasProfile(codec);
#endif
                (void)codec;
                return false;
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
                switch (request.codec)
                {
                case IVP_LOAD_CODEC_HEVC:
#ifdef IMAGELOADER_D3D11_DECODE_HEVC
                    return DecodeHevc(request, out, error);
#else
                    error = "d3d11-video: HEVC submission is compiled out "
                            "(IMAGELOADER_D3D11_DECODE_HEVC=OFF)";
                    return IVP_STATUS_UNSUPPORTED;
#endif
                case IVP_LOAD_CODEC_AV1:
#ifdef IMAGELOADER_D3D11_DECODE_AV1
                    return DecodeAv1(request, out, error);
#else
                    error = "d3d11-video: AV1 submission is compiled out "
                            "(IMAGELOADER_D3D11_DECODE_AV1=OFF)";
                    return IVP_STATUS_UNSUPPORTED;
#endif
                default:
                    error = "d3d11-video: no decoder for codec " +
                        std::to_string(request.codec);
                    return IVP_STATUS_UNSUPPORTED;
                }
            }

        private:
            // Shared tail of both codec paths: bind the device, ask the driver for
            // its own decoder configuration, take the decode mutex (the immediate
            // context is not thread safe and the hardware decoder session is
            // serialized by the driver anyway) and account the surfaces.
            IvpStatus RunSubmission(const DecodeSubmission& submission,
                DecodedTile& out, std::string& error)
            {
                GpuDeviceHandles handles;
                if (!GpuContext::Instance().BindDevices(handles))
                {
                    error = "d3d11-video: " + GpuContext::Instance().LastError();
                    return IVP_STATUS_UNSUPPORTED;
                }
                GUID profile{};
                if (!GpuContext::Instance().DecoderProfile(submission.codec,
                        profile))
                {
                    error = std::string("d3d11-video: driver exposes no ") +
                        submission.label + " decoder profile";
                    return IVP_STATUS_UNSUPPORTED;
                }
                D3D11_VIDEO_DECODER_CONFIG config{};
                if (!GpuContext::Instance().DriverConfig(submission.codec,
                        submission.coded_width, submission.coded_height, config))
                {
                    error = std::string("d3d11-video: driver rejected a ") +
                        std::to_string(submission.coded_width) + "x" +
                        std::to_string(submission.coded_height) + " " +
                        submission.label + " configuration";
                    return IVP_STATUS_UNSUPPORTED;
                }

                std::lock_guard<std::mutex> lock(decode_mutex_);

                const uint64_t surface_bytes =
                    static_cast<uint64_t>(submission.coded_width) *
                    submission.coded_height * 3 / 2;
                GpuContext::Instance().AddBytes(surface_bytes * 2);

                DecodeFrame frame(handles.device, handles.context, handles.video,
                    handles.video_context);
                const IvpStatus status =
                    frame.Decode(profile, config, submission, out, error);

                GpuContext::Instance().ReleaseBytes(surface_bytes * 2);
                return status;
            }

            IvpStatus DecodeHevc(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error)
            {
                HevcDecodeUnit unit;
                if (!ParseHevcAccessUnit(request.data, request.size, unit, error))
                    return IVP_STATUS_UNSUPPORTED;
                // The driver profile is HEVC_VLD_MAIN, so anything that is not
                // Main (profile_idc 1) has no matching decoder here; Range
                // Extensions (4) in particular is what libx265 emits by default.
                if (unit.profile_idc != 1)
                {
                    error = "d3d11-video: HEVC profile_idc " +
                        std::to_string(unit.profile_idc) +
                        " is not Main, no MAIN_VLD decoder for it";
                    return IVP_STATUS_UNSUPPORTED;
                }
                if (request.width != 0 && request.height != 0 &&
                    (request.width != unit.display_width ||
                        request.height != unit.display_height))
                {
                    error = "d3d11-video: picture is " +
                        std::to_string(unit.display_width) + "x" +
                        std::to_string(unit.display_height) + ", block declares " +
                        std::to_string(request.width) + "x" +
                        std::to_string(request.height);
                    return IVP_STATUS_UNSUPPORTED;
                }

                // Three entries are the API's documented minimum even when the
                // picture has a single slice, so the table is padded.
                std::vector<DXVA_Slice_HEVC_Short> slices(
                    std::max<size_t>(unit.slices.size(), 3));
                if (!unit.slices.empty())
                {
                    std::memcpy(slices.data(), unit.slices.data(),
                        unit.slices.size() * sizeof(DXVA_Slice_HEVC_Short));
                }

                DecodeSubmission submission;
                submission.codec = request.codec;
                submission.label = "hevc";
                submission.bitstream = unit.bitstream.data();
                submission.bitstream_size = unit.bitstream.size();
                submission.slices = slices.data();
                submission.slice_size = slices.size() * sizeof(DXVA_Slice_HEVC_Short);
                submission.coded_width = unit.coded_width;
                submission.coded_height = unit.coded_height;
                submission.display_width = unit.display_width;
                submission.display_height = unit.display_height;
                return RunSubmission(submission, out, error);
            }

            IvpStatus DecodeAv1(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error)
            {
                Av1Picture picture;
                if (!ParseAv1AccessUnit(request.data, request.size, picture,
                        error))
                    return IVP_STATUS_UNSUPPORTED;
                if (!Av1DxvaSupported(picture, error))
                    return IVP_STATUS_UNSUPPORTED;

                // The container declares the displayed picture; a mismatch means
                // the block and the bitstream describe different images.
                const uint32_t display_width = picture.frame.render_width != 0
                    ? picture.frame.render_width
                    : picture.frame.width;
                const uint32_t display_height = picture.frame.render_height != 0
                    ? picture.frame.render_height
                    : picture.frame.height;
                if (request.width != 0 && request.height != 0 &&
                    ((request.width != display_width ||
                         request.height != display_height) &&
                        (request.width != picture.frame.width ||
                            request.height != picture.frame.height)))
                {
                    error = "av1-dxva: picture is " +
                        std::to_string(display_width) + "x" +
                        std::to_string(display_height) + ", block declares " +
                        std::to_string(request.width) + "x" +
                        std::to_string(request.height);
                    return IVP_STATUS_UNSUPPORTED;
                }

                DXVA_PicParams_AV1 params{};
                FillAv1PicParams(picture, 0, params);
                std::vector<DXVA_Tile_AV1> tiles;
                FillAv1Tiles(picture, tiles);

                DecodeSubmission submission;
                submission.codec = request.codec;
                submission.label = Av1DxvaCodecName();
                submission.picture = &params;
                submission.picture_size = sizeof(params);
                submission.bitstream = picture.tile_data.data();
                submission.bitstream_size = picture.tile_data.size();
                submission.slices = tiles.data();
                submission.slice_size = tiles.size() * sizeof(DXVA_Tile_AV1);
                submission.coded_width = picture.frame.width;
                submission.coded_height = picture.frame.height;
                submission.display_width = display_width;
                submission.display_height = display_height;
                return RunSubmission(submission, out, error);
            }

            std::mutex decode_mutex_;
        };
    } // namespace

    std::shared_ptr<IDecodeBackend> CreateD3d11Backend()
    {
        return std::make_shared<D3d11Backend>();
    }
} // namespace imageloader
