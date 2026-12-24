#include "decoder_d3d11.h"

#include <windows.h>

#include <d3d11.h>
#include <dxva.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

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

        // One hardware decode, start to finish: surfaces, decoder, the two
        // buffers the D3D11 video API takes, the frame, and the read-back.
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

            IvpStatus Decode(const GUID& profile, const D3D11_VIDEO_DECODER_CONFIG& config,
                const HevcDecodeUnit& unit, DecodedTile& out, std::string& error);

        private:
            bool CreateSurfaces(const GUID& profile, uint32_t width, uint32_t height,
                std::string& error);
            bool CreateDecoder(const GUID& profile, const D3D11_VIDEO_DECODER_CONFIG& config,
                uint32_t width, uint32_t height, std::string& error);
            bool Submit(const HevcDecodeUnit& unit, std::string& error);
            bool ReadBack(uint32_t width, uint32_t height, DecodedTile& out,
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

        bool DecodeFrame::Submit(const HevcDecodeUnit& unit, std::string& error)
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

            D3D11_VIDEO_DECODER_BUFFER_DESC buffers[2] = {};
            UINT buffer_count = 0;

            // Bitstream: the slice NAL units, start codes included.
            {
                UINT size = 0;
                void* data = nullptr;
                hr = video_context_->GetDecoderBuffer(decoder_.Get(),
                    D3D11_VIDEO_DECODER_BUFFER_BITSTREAM, &size, &data);
                if (FAILED(hr) || data == nullptr)
                {
                    video_context_->DecoderEndFrame(decoder_.Get());
                    error = "d3d11-video: GetDecoderBuffer(bitstream) failed " +
                        Hex(hr);
                    return false;
                }
                if (size < unit.bitstream.size())
                {
                    video_context_->ReleaseDecoderBuffer(decoder_.Get(),
                        D3D11_VIDEO_DECODER_BUFFER_BITSTREAM);
                    video_context_->DecoderEndFrame(decoder_.Get());
                    error = "d3d11-video: driver bitstream buffer too small (" +
                        std::to_string(size) + " < " +
                        std::to_string(unit.bitstream.size()) + ")";
                    return false;
                }
                std::memcpy(data, unit.bitstream.data(), unit.bitstream.size());
                D3D11_VIDEO_DECODER_BUFFER_DESC& desc = buffers[buffer_count++];
                desc.BufferType = D3D11_VIDEO_DECODER_BUFFER_BITSTREAM;
                desc.BufferIndex = 0;
                desc.DataOffset = 0;
                desc.DataSize = static_cast<UINT>(unit.bitstream.size());
            }

            // Slice control. Three entries are the API's documented minimum even
            // when the picture has a single slice, so the table is padded.
            {
                const size_t entries = std::max<size_t>(unit.slices.size(), 3);
                const UINT bytes = static_cast<UINT>(
                    entries * sizeof(DXVA_Slice_HEVC_Short));
                UINT size = 0;
                void* data = nullptr;
                hr = video_context_->GetDecoderBuffer(decoder_.Get(),
                    D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL, &size, &data);
                if (FAILED(hr) || data == nullptr || size < bytes)
                {
                    video_context_->ReleaseDecoderBuffer(decoder_.Get(),
                        D3D11_VIDEO_DECODER_BUFFER_BITSTREAM);
                    video_context_->DecoderEndFrame(decoder_.Get());
                    error = "d3d11-video: GetDecoderBuffer(slice control) failed " +
                        Hex(hr);
                    return false;
                }
                std::memset(data, 0, size);
                std::memcpy(data, unit.slices.data(),
                    unit.slices.size() * sizeof(DXVA_Slice_HEVC_Short));
                D3D11_VIDEO_DECODER_BUFFER_DESC& desc = buffers[buffer_count++];
                desc.BufferType = D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL;
                desc.BufferIndex = 0;
                desc.DataOffset = 0;
                desc.DataSize = bytes;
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

        bool DecodeFrame::ReadBack(uint32_t width, uint32_t height,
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
            ConvertNv12(plane_y, mapped.RowPitch, plane_uv, mapped.RowPitch, width,
                height, out.pixels);
            context_->Unmap(staging_.Get(), 0);

            out.width = width;
            out.height = height;
            out.stride = width * 4;
            out.format = IVP_FORMAT_RGBA8;
            out.source_bytes = 0;
            return true;
        }

        IvpStatus DecodeFrame::Decode(const GUID& profile,
            const D3D11_VIDEO_DECODER_CONFIG& config, const HevcDecodeUnit& unit,
            DecodedTile& out, std::string& error)
        {
            const uint32_t width = unit.coded_width;
            const uint32_t height = unit.coded_height;
            if ((width & 1u) != 0 || (height & 1u) != 0)
            {
                error = "d3d11-video: NV12 output needs even coded dimensions";
                return IVP_STATUS_UNSUPPORTED;
            }

            if (!CreateSurfaces(profile, width, height, error))
                return IVP_STATUS_UNSUPPORTED;
            if (!CreateDecoder(profile, config, width, height, error))
                return IVP_STATUS_UNSUPPORTED;
            if (!Submit(unit, error))
                return IVP_STATUS_UNSUPPORTED;
            if (!ReadBack(width, height, out, error))
                return IVP_STATUS_UNSUPPORTED;

            // The tile reports the picture as the container declared it: the
            // conformance window is cropped here rather than pushed to the
            // sampler, because the codec's padding is not image content.
            if (unit.display_width != width || unit.display_height != height)
            {
                if (unit.display_width == 0 || unit.display_height == 0 ||
                    unit.display_width > width || unit.display_height > height)
                {
                    error = "d3d11-video: conformance window outside the picture";
                    return IVP_STATUS_UNSUPPORTED;
                }
                std::vector<uint8_t> cropped(
                    static_cast<size_t>(unit.display_width) * unit.display_height * 4);
                for (uint32_t y = 0; y < unit.display_height; ++y)
                {
                    std::memcpy(
                        cropped.data() + static_cast<size_t>(y) * unit.display_width * 4,
                        out.pixels.data() + static_cast<size_t>(y) * out.stride,
                        static_cast<size_t>(unit.display_width) * 4);
                }
                out.pixels.swap(cropped);
                out.width = unit.display_width;
                out.height = unit.display_height;
                out.stride = unit.display_width * 4;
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
            // HEVC stays unclaimed unless the build opts in, and the reason is
            // measured rather than theoretical: on the only machine available
            // (Intel HD Graphics 530, Win11) the driver reports
            // HEVC_VLD_MAIN, accepts DecoderBeginFrame/SubmitDecoderBuffers/
            // DecoderEndFrame with S_OK, and then writes nothing at all — the
            // output surface reads back as zeros for every buffer layout tried
            // (start codes or length prefixes, whole access unit or slices only,
            // picture parameters last, AssociatedFlag set, 16-byte padded
            // bitstream, 1 or 2 DPB surfaces). ffmpeg's own d3d11va initialisation
            // fails on the same machine. Serving blocks from a path that silently
            // returns a blank picture would be worse than not having it, so the
            // code is compiled but not advertised until a machine decodes.
            bool SupportsPixels(uint32_t codec) const override
            {
#ifdef IMAGELOADER_D3D11_EXPERIMENTAL_DECODE
                if (codec != IVP_LOAD_CODEC_HEVC)
                    return false;
                return GpuContext::Instance().HasProfile(codec);
#else
                (void)codec;
                return false;
#endif
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
                if (request.codec != IVP_LOAD_CODEC_HEVC)
                {
                    error = "d3d11-video: no decoder for codec " +
                        std::to_string(request.codec);
                    return IVP_STATUS_UNSUPPORTED;
                }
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

                GpuDeviceHandles handles;
                if (!GpuContext::Instance().BindDevices(handles))
                {
                    error = "d3d11-video: " + GpuContext::Instance().LastError();
                    return IVP_STATUS_UNSUPPORTED;
                }
                GUID profile{};
                if (!GpuContext::Instance().DecoderProfile(request.codec, profile))
                {
                    error = "d3d11-video: driver exposes no HEVC decoder profile";
                    return IVP_STATUS_UNSUPPORTED;
                }
                D3D11_VIDEO_DECODER_CONFIG config{};
                if (!GpuContext::Instance().DriverConfig(request.codec,
                        unit.coded_width, unit.coded_height, config))
                {
                    error = "d3d11-video: driver rejected a " +
                        std::to_string(unit.coded_width) + "x" +
                        std::to_string(unit.coded_height) + " HEVC configuration";
                    return IVP_STATUS_UNSUPPORTED;
                }

                // The immediate context is not thread safe, and the hardware
                // decoder session is serialized by the driver anyway, so decodes
                // take turns instead of fighting over one device.
                std::lock_guard<std::mutex> lock(decode_mutex_);

                const uint64_t bytes_before = GpuContext::Instance().Bytes();
                (void)bytes_before;
                const uint64_t surface_bytes =
                    static_cast<uint64_t>(unit.coded_width) * unit.coded_height * 3 / 2;
                GpuContext::Instance().AddBytes(surface_bytes * 2);

                DecodeFrame frame(handles.device, handles.context, handles.video,
                    handles.video_context);
                const IvpStatus status =
                    frame.Decode(profile, config, unit, out, error);

                GpuContext::Instance().ReleaseBytes(surface_bytes * 2);
                return status;
            }

        private:
            std::mutex decode_mutex_;
        };
    } // namespace

    std::shared_ptr<IDecodeBackend> CreateD3d11Backend()
    {
        return std::make_shared<D3d11Backend>();
    }
} // namespace imageloader
