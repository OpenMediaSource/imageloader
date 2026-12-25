#include "decoder_d3d12.h"

#include <windows.h>

#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "imageloader/loader_contract.h"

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
            void Reset()
            {
                if (ptr_ != nullptr)
                {
                    ptr_->Release();
                    ptr_ = nullptr;
                }
            }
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

        // Codec -> the one D3D12 decode profile this build would drive. The
        // GUIDs are the same values D3D11 Video announces for the same codecs;
        // D3D12 names its own constants for them. JPEG is absent on purpose:
        // the video decode profiles contain no JPEG entry at all (§7.2.1).
        struct ProfileMap
        {
            uint32_t codec;
            const GUID* profile;
        };

        const ProfileMap kProfiles[] = {
            {IVP_LOAD_CODEC_HEVC, &D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN},
            {IVP_LOAD_CODEC_AV1, &D3D12_VIDEO_DECODE_PROFILE_AV1_PROFILE0},
        };

        bool SameGuid(const GUID& a, const GUID& b)
        {
            return std::memcmp(&a, &b, sizeof(GUID)) == 0;
        }

        struct State
        {
            std::mutex mutex;
            bool tried = false;
            bool available = false;
            std::string error;
            std::string adapter_name;
            uint32_t vendor_id = 0;
            uint32_t device_id = 0;
            std::vector<GUID> profiles;
            Com<ID3D12Device> device;
            Com<ID3D12VideoDevice> video;
        };

        State& GetState()
        {
            static State state;
            return state;
        }

        void ReleaseState(State& state)
        {
            state.video.Reset();
            state.device.Reset();
            state.profiles.clear();
        }

        // The D3D12 device is process-wide and created on first use, like the
        // D3D11 one: a device is expensive, and every source would otherwise
        // pay for its own. A device removed event drops everything and the next
        // call rebuilds (§7.1 device loss).
        bool EnsureDevice(State& state)
        {
            if (state.device)
            {
                // A removed device must stop answering the capability questions
                // before the next source trusts them (§7.1 device loss); the next
                // call after that rebuilds.
                const HRESULT removed = state.device->GetDeviceRemovedReason();
                if (SUCCEEDED(removed))
                    return state.available;
                ReleaseState(state);
                state.tried = false;
                state.available = false;
                state.error = "d3d12-video: device removed (" + Hex(removed) + ")";
                return false;
            }
            // A machine that already failed stays failed: creating a D3D12 device
            // per block would cost more than the CPU decode it replaces.
            if (state.tried)
                return state.available;
            state.tried = true;

            {
                // No adapter override and no debug layer: the plugin has to work
                // inside whatever process the host already started. Feature level
                // 11_0 is the floor the video decode interfaces require.
                const HRESULT hr = D3D12CreateDevice(nullptr,
                    D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device),
                    reinterpret_cast<void**>(state.device.Put()));
                if (FAILED(hr))
                {
                    state.error = "d3d12-video: D3D12CreateDevice failed " + Hex(hr);
                    return false;
                }

                IDXGIDevice* dxgi = nullptr;
                if (SUCCEEDED(state.device->QueryInterface(__uuidof(IDXGIDevice),
                        reinterpret_cast<void**>(&dxgi))))
                {
                    IDXGIAdapter* adapter = nullptr;
                    if (SUCCEEDED(dxgi->GetAdapter(&adapter)))
                    {
                        DXGI_ADAPTER_DESC desc{};
                        if (SUCCEEDED(adapter->GetDesc(&desc)))
                        {
                            char name[128] = {};
                            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1,
                                name, sizeof(name), nullptr, nullptr);
                            state.adapter_name = name;
                            state.vendor_id = desc.VendorId;
                            state.device_id = desc.DeviceId;
                        }
                        adapter->Release();
                    }
                    dxgi->Release();
                }

                // A device without the video interface is a normal machine (a
                // remote session, a driver that ships the runtime without video
                // decode). It is not an error: the CPU path serves everything.
                const HRESULT video_hr = state.device->QueryInterface(
                    __uuidof(ID3D12VideoDevice),
                    reinterpret_cast<void**>(state.video.Put()));
                if (FAILED(video_hr))
                {
                    ReleaseState(state);
                    state.error =
                        "d3d12-video: ID3D12VideoDevice unavailable " +
                        Hex(video_hr);
                    return false;
                }
            }

            // Profile enumeration is the capability question the driver answers
            // once per device; the per-block query below is asked per geometry.
            UINT profile_count = 0;
            D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILE_COUNT count{};
            count.NodeIndex = 0;
            const HRESULT count_hr = state.video->CheckFeatureSupport(
                D3D12_FEATURE_VIDEO_DECODE_PROFILE_COUNT, &count, sizeof(count));
            if (FAILED(count_hr))
            {
                // The interface exists but reports no video decode profiles.
                // Keep the device: the capability is simply absent.
                state.profiles.clear();
                state.error =
                    "d3d12-video: no decoder profiles (" + Hex(count_hr) + ")";
                state.available = true;
                return true;
            }
            profile_count = count.ProfileCount;
            state.profiles.assign(profile_count, GUID{});
            if (profile_count > 0)
            {
                D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILES list{};
                list.NodeIndex = 0;
                list.ProfileCount = profile_count;
                list.pProfiles = state.profiles.data();
                const HRESULT list_hr = state.video->CheckFeatureSupport(
                    D3D12_FEATURE_VIDEO_DECODE_PROFILES, &list, sizeof(list));
                if (FAILED(list_hr))
                {
                    state.profiles.clear();
                    state.error = "d3d12-video: profile enumeration failed " +
                        Hex(list_hr);
                }
            }

            state.available = true;
            return true;
        }

        bool HasProfile(State& state, uint32_t codec)
        {
            for (const ProfileMap& entry : kProfiles)
            {
                if (entry.codec != codec)
                    continue;
                for (const GUID& profile : state.profiles)
                {
                    if (SameGuid(profile, *entry.profile))
                        return true;
                }
                return false;
            }
            return false;
        }

        const GUID* ProfileFor(uint32_t codec)
        {
            for (const ProfileMap& entry : kProfiles)
            {
                if (entry.codec == codec)
                    return entry.profile;
            }
            return nullptr;
        }

        // The per-block question: a profile can exist while the driver refuses a
        // picture of this geometry or this output format, which is exactly what
        // §7.1 wants decided per block rather than per codec name.
        bool QueryDecodeSupport(State& state, const GUID& profile, uint32_t width,
            uint32_t height, uint32_t& tier, std::string& error)
        {
            tier = 0;
            if (width == 0 || height == 0)
            {
                error = "d3d12-video: block geometry is empty";
                return false;
            }
            D3D12_FEATURE_DATA_VIDEO_DECODE_SUPPORT support{};
            support.NodeIndex = 0;
            support.Configuration.DecodeProfile = profile;
            support.Configuration.BitstreamEncryption =
                D3D12_BITSTREAM_ENCRYPTION_TYPE_NONE;
            support.Configuration.InterlaceType =
                D3D12_VIDEO_FRAME_CODED_INTERLACE_TYPE_NONE;
            support.Width = width;
            support.Height = height;
            // NV12 is the only output this seam would read back, matching the
            // D3D11 baseline; a 10-bit picture would need P010 and is not part
            // of the query.
            support.DecodeFormat = DXGI_FORMAT_NV12;
            support.FrameRate.Numerator = 30;
            support.FrameRate.Denominator = 1;
            support.BitRate = 0;
            const HRESULT hr = state.video->CheckFeatureSupport(
                D3D12_FEATURE_VIDEO_DECODE_SUPPORT, &support, sizeof(support));
            if (FAILED(hr))
            {
                error = "d3d12-video: decode support query failed " + Hex(hr);
                return false;
            }
            if ((support.SupportFlags &
                    D3D12_VIDEO_DECODE_SUPPORT_FLAG_SUPPORTED) == 0)
            {
                error = "d3d12-video: driver does not support " +
                    std::to_string(width) + "x" + std::to_string(height) +
                    " NV12 decode";
                return false;
            }
            tier = static_cast<uint32_t>(support.DecodeTier);
            return true;
        }

        class D3d12Backend : public IDecodeBackend
        {
        public:
            const char* Name() const override { return "d3d12-video"; }

            // The enhancement tier of §7.2. D3D12 has no separate backend kind in
            // the contract, and it is a hardware decoder like D3D11, so it
            // reports HARDWARE and sits behind D3D11 in registration order.
            uint32_t Kind() const override { return IVP_LOAD_BACKEND_HARDWARE; }

            bool Available() const override
            {
                State& state = GetState();
                std::lock_guard<std::mutex> lock(state.mutex);
                return EnsureDevice(state);
            }

            // No codec is claimed yet, on purpose. The submission path (decoder
            // heap, command lists, barriers, read-back) is not implemented, and
            // a claim without it would make every block a counted hardware
            // fallback — the same reason the D3D11 backend kept HEVC unclaimed
            // until its parser existed (§7.1, §7.2.2). A machine that happens to
            // expose a profile does not change that: this is about what the
            // build can actually do.
            bool SupportsPixels(uint32_t codec) const override
            {
                (void)codec;
                return false;
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
                (void)out;
                // Reachable only through a direct call, because SupportsPixels
                // answers false; say what is missing instead of failing silently.
                error = "d3d12-video: decode submission is not implemented, codec " +
                    std::to_string(request.codec) + " stays on the CPU path";
                return IVP_STATUS_UNSUPPORTED;
            }
        };
    } // namespace

    D3d12ProbeResult ProbeD3d12(uint32_t width, uint32_t height)
    {
        D3d12ProbeResult result;
        State& state = GetState();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (!EnsureDevice(state))
        {
            result.error = state.error;
            return result;
        }

        result.device_available = true;
        result.adapter_name = state.adapter_name;
        result.vendor_id = state.vendor_id;
        result.device_id = state.device_id;
        result.profile_count = static_cast<uint32_t>(state.profiles.size());
        result.error = state.error;
        result.hevc_main_profile = HasProfile(state, IVP_LOAD_CODEC_HEVC);
        result.av1_profile0 = HasProfile(state, IVP_LOAD_CODEC_AV1);

        std::string query_error;
        if (result.hevc_main_profile)
        {
            uint32_t tier = 0;
            result.hevc_decode_supported = QueryDecodeSupport(state,
                D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN, width, height, tier,
                query_error);
            if (result.hevc_decode_supported)
                result.hevc_decode_tier = tier;
        }
        if (result.av1_profile0)
        {
            uint32_t tier = 0;
            std::string av1_error;
            result.av1_decode_supported = QueryDecodeSupport(state,
                D3D12_VIDEO_DECODE_PROFILE_AV1_PROFILE0, width, height, tier,
                av1_error);
        }
        return result;
    }

    std::shared_ptr<IDecodeBackend> CreateD3d12Backend()
    {
        return std::make_shared<D3d12Backend>();
    }
} // namespace imageloader
