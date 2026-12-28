#include "gpu_context.h"

#include <windows.h>

#include <d3d11.h>
#include <dxgi.h>

#include <cstdio>
#include <cstring>
#include <mutex>

#include "imageloader/loader_contract.h"

namespace imageloader
{
    namespace
    {
        // Codec -> the one profile this build is willing to drive. Keys are the
        // contract's IVP_LOAD_CODEC_* values, not TIFF compression codes; the
        // format adapter maps compression before asking (see decoder_d3d11.cpp).
        struct ProfileMap
        {
            uint32_t codec;
            const GUID* profile;
        };

        const ProfileMap kProfiles[] = {
            {IVP_LOAD_CODEC_AV1, &D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0},
            {IVP_LOAD_CODEC_HEVC, &D3D11_DECODER_PROFILE_HEVC_VLD_MAIN},
        };

        bool SameGuid(const GUID& a, const GUID& b)
        {
            return memcmp(&a, &b, sizeof(GUID)) == 0;
        }
    } // namespace

    struct GpuContext::State
    {
        std::mutex mutex;
        bool tried = false;
        bool available = false;
        bool lost = false;
        std::string error;
        GpuAdapterInfo adapter;
        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* context = nullptr;
        ID3D11VideoDevice* video = nullptr;
        ID3D11VideoContext* video_context = nullptr;
        uint64_t bytes = 0;
        uint64_t peak = 0;
        std::string warning;
        uint32_t warnings = 0;
    };

    namespace
    {
        void ReleaseState(GpuContext::State* state)
        {
            if (state->video_context != nullptr)
                state->video_context->Release();
            if (state->video != nullptr)
                state->video->Release();
            if (state->context != nullptr)
                state->context->Release();
            if (state->device != nullptr)
                state->device->Release();
        }

        bool EnsureDevice(GpuContext::State* state)
        {
            if (state->tried)
                return state->available;
            state->tried = true;

            D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1,
                D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
            D3D_FEATURE_LEVEL reached = D3D_FEATURE_LEVEL_11_0;
            // D3D11_CREATE_DEVICE_VIDEO_SUPPORT is what makes the video interface
            // exist at all; BGRA_SUPPORT keeps a later GPU sampler (P1-4b) able to
            // wrap these textures. Multithread protection because decode runs on
            // pool workers, not the calling thread.
            const UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT |
                D3D11_CREATE_DEVICE_BGRA_SUPPORT;
            HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE,
                nullptr, flags, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                &state->device, &reached, &state->context);
            if (FAILED(hr))
            {
                char buffer[160] = {};
                std::snprintf(buffer, sizeof(buffer),
                    "D3D11CreateDevice failed (0x%08lx)", (unsigned long)hr);
                state->error = buffer;
                return false;
            }
            state->adapter.feature_level = static_cast<uint32_t>(reached);

            IDXGIDevice* dxgi = nullptr;
            if (SUCCEEDED(state->device->QueryInterface(__uuidof(IDXGIDevice),
                    reinterpret_cast<void**>(&dxgi))))
            {
                IDXGIAdapter* adapter = nullptr;
                if (SUCCEEDED(dxgi->GetAdapter(&adapter)))
                {
                    DXGI_ADAPTER_DESC desc{};
                    if (SUCCEEDED(adapter->GetDesc(&desc)))
                    {
                        char name[128] = {};
                        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name,
                            sizeof(name), nullptr, nullptr);
                        state->adapter.name = name;
                        state->adapter.vendor_id = desc.VendorId;
                        state->adapter.device_id = desc.DeviceId;
                        state->adapter.dedicated_bytes =
                            static_cast<uint64_t>(desc.DedicatedVideoMemory);
                    }
                    adapter->Release();
                }
                dxgi->Release();
            }

            hr = state->device->QueryInterface(__uuidof(ID3D11VideoDevice),
                reinterpret_cast<void**>(&state->video));
            if (FAILED(hr))
            {
                char buffer[160] = {};
                std::snprintf(buffer, sizeof(buffer),
                    "ID3D11VideoDevice unavailable (0x%08lx)",
                    (unsigned long)hr);
                state->error = buffer;
                ReleaseState(state);
                state->video = nullptr;
                state->context = nullptr;
                state->device = nullptr;
                return false;
            }
            hr = state->context->QueryInterface(__uuidof(ID3D11VideoContext),
                reinterpret_cast<void**>(&state->video_context));
            if (FAILED(hr))
            {
                char buffer[160] = {};
                std::snprintf(buffer, sizeof(buffer),
                    "ID3D11VideoContext unavailable (0x%08lx)",
                    (unsigned long)hr);
                state->error = buffer;
                ReleaseState(state);
                state->video_context = nullptr;
                state->video = nullptr;
                state->context = nullptr;
                state->device = nullptr;
                return false;
            }
            state->available = true;
            return true;
        }

        bool FindProfile(GpuContext::State* state, uint32_t codec,
            const GUID** out)
        {
            for (const ProfileMap& entry : kProfiles)
            {
                if (entry.codec != codec)
                    continue;
                const UINT count = state->video->GetVideoDecoderProfileCount();
                for (UINT i = 0; i < count; ++i)
                {
                    GUID profile{};
                    if (FAILED(state->video->GetVideoDecoderProfile(i, &profile)))
                        continue;
                    if (SameGuid(profile, *entry.profile))
                    {
                        if (out != nullptr)
                            *out = entry.profile;
                        return true;
                    }
                }
                return false;
            }
            return false;
        }
    } // namespace

    GpuContext& GpuContext::Instance()
    {
        static GpuContext context;
        return context;
    }

    GpuContext::GpuContext() : state_(new State()) {}

    GpuContext::~GpuContext()
    {
        ReleaseState(state_);
        delete state_;
    }

    bool GpuContext::Available()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost)
            return false;
        return EnsureDevice(state_);
    }

    const GpuAdapterInfo& GpuContext::Adapter()
    {
        Available();
        return state_->adapter;
    }

    std::string GpuContext::LastError()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost)
            return "D3D11 device lost";
        return state_->error;
    }

    bool GpuContext::HasProfile(uint32_t codec)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return false;
        return FindProfile(state_, codec, nullptr);
    }

    bool GpuContext::AcceptsBlock(uint32_t codec, uint32_t width, uint32_t height)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return false;
        const GUID* profile = nullptr;
        if (!FindProfile(state_, codec, &profile))
            return false;
        if (width == 0 || height == 0 || (width & 1u) != 0 || (height & 1u) != 0)
            return false;

        // Ask the driver, not a table of our own: the same profile can refuse a
        // tile that is too large for the surfaces the descriptor implies.
        D3D11_VIDEO_DECODER_DESC desc{};
        desc.Guid = *profile;
        desc.SampleWidth = width;
        desc.SampleHeight = height;
        desc.OutputFormat = DXGI_FORMAT_NV12;
        UINT configs = 0;
        if (FAILED(state_->video->GetVideoDecoderConfigCount(&desc, &configs)))
            return false;
        return configs > 0;
    }

    bool GpuContext::BindDevices(GpuDeviceHandles& out)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return false;
        out.device = state_->device;
        out.context = state_->context;
        out.video = state_->video;
        out.video_context = state_->video_context;
        return out.device != nullptr && out.video != nullptr &&
            out.video_context != nullptr;
    }

    bool GpuContext::DriverConfig(uint32_t codec, uint32_t width,
        uint32_t height, D3D11_VIDEO_DECODER_CONFIG& config)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return false;
        const GUID* profile = nullptr;
        if (!FindProfile(state_, codec, &profile))
            return false;

        D3D11_VIDEO_DECODER_DESC desc{};
        desc.Guid = *profile;
        desc.SampleWidth = width;
        desc.SampleHeight = height;
        desc.OutputFormat = DXGI_FORMAT_NV12;
        UINT configs = 0;
        if (FAILED(state_->video->GetVideoDecoderConfigCount(&desc, &configs)) ||
            configs == 0)
        {
            return false;
        }
        // Index 0 is the driver's own recommendation (profile/bit depth/entry
        // count already chosen); taking it avoids guessing ConfigBitstreamRaw.
        return SUCCEEDED(state_->video->GetVideoDecoderConfig(&desc, 0, &config));
    }

    bool GpuContext::DecoderProfile(uint32_t codec, GUID& profile)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return false;
        const GUID* found = nullptr;
        if (!FindProfile(state_, codec, &found))
            return false;
        profile = *found;
        return true;
    }

    void GpuContext::AddBytes(uint64_t bytes)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->bytes += bytes;
        if (state_->bytes > state_->peak)
            state_->peak = state_->bytes;
    }

    void GpuContext::ReleaseBytes(uint64_t bytes)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->bytes = bytes > state_->bytes ? 0 : state_->bytes - bytes;
    }

    uint64_t GpuContext::Bytes()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->bytes;
    }

    uint64_t GpuContext::PeakBytes()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->peak;
    }

    bool GpuContext::Lost()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->lost;
    }

    void GpuContext::MarkLost()
    {
        std::unique_lock<std::mutex> lock(state_->mutex);
        if (state_->lost)
            return;
        state_->lost = true;
        state_->available = false;
        state_->tried = false;
        state_->error = "D3D11 device lost";
        ReleaseState(state_);
        state_->video = nullptr;
        state_->context = nullptr;
        state_->device = nullptr;
    }

    void GpuContext::NoteWarning(const std::string& warning)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->warning = warning;
        ++state_->warnings;
    }

    std::string GpuContext::LastWarning()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->warning;
    }

    uint32_t GpuContext::WarningCount()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->warnings;
    }
} // namespace imageloader
