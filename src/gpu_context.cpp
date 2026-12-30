#include "gpu_context.h"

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
        // Codec -> the one decode profile this build is willing to drive. Keys are
        // the contract's IVP_LOAD_CODEC_* values, not TIFF compression codes; the
        // format adapter maps compression before asking (see decoder_d3d12.cpp).
        struct ProfileMap
        {
            uint32_t codec;
            const GUID* profile;
        };

        const ProfileMap kProfiles[] = {
            {IVP_LOAD_CODEC_AV1, &D3D12_VIDEO_DECODE_PROFILE_AV1_PROFILE0},
            {IVP_LOAD_CODEC_HEVC, &D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN},
        };

        bool SameGuid(const GUID& a, const GUID& b)
        {
            return std::memcmp(&a, &b, sizeof(GUID)) == 0;
        }

        std::string Hex(HRESULT hr)
        {
            char buffer[32] = {};
            std::snprintf(buffer, sizeof(buffer), "0x%08lx",
                static_cast<unsigned long>(hr));
            return buffer;
        }

        // Room for every IVP_LOAD_CODEC_* the contract defines (1..15) with slack,
        // so a codec id from a future adapter can never index out of bounds.
        constexpr uint32_t kCodecSlots = 32;

        // Failed submissions before the hardware claim is withdrawn. One failure
        // is already retried on the CPU for that block; three in a row means the
        // driver will not serve this codec and retrying only costs time.
        constexpr uint32_t kCodecFailureLimit = 3;

        struct CodecFailure
        {
            uint32_t failures = 0;
            bool disabled = false;
        };

        // Last answer for one codec's block geometry. A source asks the same
        // question once per tile, and CheckFeatureSupport is a driver call, so the
        // per-block gate in §7.1 must not become a per-tile round trip.
        struct SupportMemo
        {
            uint32_t width = 0;
            uint32_t height = 0;
            uint32_t tier = 0;
            bool queried = false;
            bool supported = false;
        };
    } // namespace

    struct GpuContext::State
    {
        std::mutex mutex;
        bool tried = false;
        bool available = false;
        bool lost = false;
        std::string error;
        GpuAdapterInfo adapter;
        ID3D12Device* device = nullptr;
        ID3D12VideoDevice* video = nullptr;
        std::vector<GUID> profiles;
        // Per-codec withdrawal and per-codec geometry memo, both keyed by
        // IVP_LOAD_CODEC_* and both cleared when a new device is built.
        CodecFailure codecs[kCodecSlots];
        SupportMemo support[kCodecSlots];
        uint64_t bytes = 0;
        uint64_t peak = 0;
        uint64_t resident = 0;
        uint64_t resident_peak = 0;
        uint64_t peak_total = 0;
        uint64_t generation = 1;
        uint64_t pool_hits = 0;
        uint64_t pool_misses = 0;
        std::string warning;
        uint32_t warnings = 0;
        uint64_t decodes = 0;
    };

    namespace
    {
        void ReleaseState(GpuContext::State* state)
        {
            if (state->video != nullptr)
                state->video->Release();
            if (state->device != nullptr)
                state->device->Release();
            state->video = nullptr;
            state->device = nullptr;
            state->profiles.clear();
        }

        bool EnumerateProfiles(GpuContext::State* state)
        {
            state->profiles.clear();
            D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILE_COUNT count{};
            count.NodeIndex = 0;
            const HRESULT count_hr = state->video->CheckFeatureSupport(
                D3D12_FEATURE_VIDEO_DECODE_PROFILE_COUNT, &count, sizeof(count));
            if (FAILED(count_hr) || count.ProfileCount == 0)
            {
                // The interface exists but announces no decode profiles. That is a
                // capability answer, not a device failure: keep the device and let
                // every codec stay on the CPU path.
                state->error = "d3d12-video: no decoder profiles (" +
                    Hex(count_hr) + ")";
                return true;
            }
            state->profiles.assign(count.ProfileCount, GUID{});
            D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILES list{};
            list.NodeIndex = 0;
            list.ProfileCount = count.ProfileCount;
            list.pProfiles = state->profiles.data();
            const HRESULT list_hr = state->video->CheckFeatureSupport(
                D3D12_FEATURE_VIDEO_DECODE_PROFILES, &list, sizeof(list));
            if (FAILED(list_hr))
            {
                state->profiles.clear();
                state->error = "d3d12-video: profile enumeration failed " +
                    Hex(list_hr);
            }
            return true;
        }

        bool EnsureDevice(GpuContext::State* state)
        {
            if (state->device != nullptr)
            {
                // A removed device must stop answering capability questions before
                // the next source trusts them (§7.1 device loss); the call after
                // that rebuilds.
                const HRESULT removed = state->device->GetDeviceRemovedReason();
                if (SUCCEEDED(removed))
                    return state->available;
                ReleaseState(state);
                state->tried = false;
                state->available = false;
                state->error = "d3d12-video: device removed (" + Hex(removed) + ")";
                return false;
            }
            // A machine that already failed stays failed for the life of the
            // process: creating a D3D12 device per block would cost more than the
            // CPU decode it replaces.
            if (state->tried)
                return state->available;
            state->tried = true;

            // No adapter override and no debug layer: the plugin has to work
            // inside whatever process the host already started. Feature level
            // 11_0 is the floor the video decode interfaces require.
            HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0,
                __uuidof(ID3D12Device),
                reinterpret_cast<void**>(&state->device));
            if (FAILED(hr))
            {
                state->error = "d3d12-video: D3D12CreateDevice failed " + Hex(hr);
                return false;
            }
            state->adapter.feature_level = static_cast<uint32_t>(
                D3D_FEATURE_LEVEL_11_0);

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

            // A device without the video interface is a normal machine (a remote
            // session, a driver that ships the runtime without video decode), not
            // an error: the CPU path serves everything.
            hr = state->device->QueryInterface(__uuidof(ID3D12VideoDevice),
                reinterpret_cast<void**>(&state->video));
            if (FAILED(hr))
            {
                state->error = "d3d12-video: ID3D12VideoDevice unavailable " +
                    Hex(hr);
                ReleaseState(state);
                return false;
            }

            EnumerateProfiles(state);

            // A new device is a new set of answers: clear the per-codec withdrawal
            // and the geometry memo, so a codec that failed on the previous device
            // gets a fair attempt on this one.
            for (uint32_t slot = 0; slot < kCodecSlots; ++slot)
            {
                state->codecs[slot] = CodecFailure{};
                state->support[slot] = SupportMemo{};
            }

            // A new device invalidates every pooled object the previous one handed
            // out, so the generation moves with it (§9: a lost device must never
            // be reused through a stale surface).
            ++state->generation;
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
                for (const GUID& profile : state->profiles)
                {
                    if (!SameGuid(profile, *entry.profile))
                        continue;
                    if (out != nullptr)
                        *out = entry.profile;
                    return true;
                }
                return false;
            }
            return false;
        }

        bool QuerySupport(GpuContext::State* state, uint32_t codec, uint32_t width,
            uint32_t height, uint32_t& tier, std::string& error)
        {
            tier = 0;
            if (width == 0 || height == 0)
            {
                error = "d3d12-video: block geometry is empty";
                return false;
            }
            // One entry per codec: a source decodes tiles of a single geometry in
            // a burst, so the last answer is the answer it is about to ask for
            // again. A driver refusal is remembered too — asking again cannot make
            // a 4K block fit, it only makes every tile pay a round trip.
            SupportMemo* memo = codec < kCodecSlots ? &state->support[codec] : nullptr;
            if (memo != nullptr && memo->queried && memo->width == width &&
                memo->height == height)
            {
                tier = memo->tier;
                if (memo->supported)
                    return true;
                error = "d3d12-video: driver does not support " +
                    std::to_string(width) + "x" + std::to_string(height) +
                    " NV12 decode";
                return false;
            }
            const GUID* profile = nullptr;
            if (!FindProfile(state, codec, &profile))
            {
                error = "d3d12-video: no decoder profile for codec " +
                    std::to_string(codec);
                return false;
            }
            D3D12_FEATURE_DATA_VIDEO_DECODE_SUPPORT support{};
            support.NodeIndex = 0;
            support.Configuration.DecodeProfile = *profile;
            support.Configuration.BitstreamEncryption =
                D3D12_BITSTREAM_ENCRYPTION_TYPE_NONE;
            support.Configuration.InterlaceType =
                D3D12_VIDEO_FRAME_CODED_INTERLACE_TYPE_NONE;
            support.Width = width;
            support.Height = height;
            // NV12 is the only output this backend reads back; a 10-bit picture
            // would need P010 and is not part of the query.
            support.DecodeFormat = DXGI_FORMAT_NV12;
            support.FrameRate.Numerator = 30;
            support.FrameRate.Denominator = 1;
            support.BitRate = 0;
            const HRESULT hr = state->video->CheckFeatureSupport(
                D3D12_FEATURE_VIDEO_DECODE_SUPPORT, &support, sizeof(support));
            if (FAILED(hr))
            {
                error = "d3d12-video: decode support query failed " + Hex(hr);
                return false;
            }
            if ((support.SupportFlags &
                    D3D12_VIDEO_DECODE_SUPPORT_FLAG_SUPPORTED) == 0)
            {
                if (memo != nullptr)
                {
                    memo->width = width;
                    memo->height = height;
                    memo->tier = 0;
                    memo->queried = true;
                    memo->supported = false;
                }
                error = "d3d12-video: driver does not support " +
                    std::to_string(width) + "x" + std::to_string(height) +
                    " NV12 decode";
                return false;
            }
            tier = static_cast<uint32_t>(support.DecodeTier);
            if (memo != nullptr)
            {
                memo->width = width;
                memo->height = height;
                memo->tier = tier;
                memo->queried = true;
                memo->supported = true;
            }
            return true;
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
            return "d3d12-video: device lost";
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
        uint32_t tier = 0;
        std::string error;
        return DecodeSupport(codec, width, height, tier, error);
    }

    bool GpuContext::DecodeSupport(uint32_t codec, uint32_t width,
        uint32_t height, uint32_t& tier, std::string& error)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
        {
            error = state_->error;
            tier = 0;
            return false;
        }
        return QuerySupport(state_, codec, width, height, tier, error);
    }

    bool GpuContext::BindDevices(GpuDeviceHandles& out)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return false;
        out.device = state_->device;
        out.video = state_->video;
        return out.device != nullptr && out.video != nullptr;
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
        const uint64_t total = state_->bytes + state_->resident;
        if (total > state_->peak_total)
            state_->peak_total = total;
    }

    void GpuContext::ReleaseBytes(uint64_t bytes)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->bytes = bytes > state_->bytes ? 0 : state_->bytes - bytes;
    }

    void GpuContext::AddResidentBytes(uint64_t bytes)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->resident += bytes;
        if (state_->resident > state_->resident_peak)
            state_->resident_peak = state_->resident;
        const uint64_t total = state_->bytes + state_->resident;
        if (total > state_->peak_total)
            state_->peak_total = total;
    }

    void GpuContext::ReleaseResidentBytes(uint64_t bytes)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->resident = bytes > state_->resident ? 0 : state_->resident - bytes;
    }

    uint64_t GpuContext::ResidentBytes()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->resident;
    }

    uint64_t GpuContext::PeakResidentBytes()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->resident_peak;
    }

    uint64_t GpuContext::PeakTotalBytes()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->peak_total;
    }

    uint64_t GpuContext::Generation()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->generation;
    }

    void GpuContext::NotePoolHit()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->pool_hits;
    }

    void GpuContext::NotePoolMiss()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->pool_misses;
    }

    uint64_t GpuContext::PoolHits()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->pool_hits;
    }

    uint64_t GpuContext::PoolMisses()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->pool_misses;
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
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost)
            return;
        state_->lost = true;
        state_->available = false;
        state_->tried = false;
        // Anything the pool still holds came from a device that is gone.
        ++state_->generation;
        // Withdrawal and memo described the dead device, not the next one.
        for (uint32_t slot = 0; slot < kCodecSlots; ++slot)
        {
            state_->codecs[slot] = CodecFailure{};
            state_->support[slot] = SupportMemo{};
        }
        state_->error = "d3d12-video: device lost";
        ReleaseState(state_);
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

    void GpuContext::NoteDecodeFailure(uint32_t codec, const std::string& reason)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (codec >= kCodecSlots)
            return;
        CodecFailure& slot = state_->codecs[codec];
        if (slot.disabled)
            return;
        ++slot.failures;
        if (slot.failures < kCodecFailureLimit)
            return;
        slot.disabled = true;
        // Withdrawing the claim is the fallback itself, not a decode failure: the
        // block was already served by the software decoder. Recorded through the
        // warning channel (a log line, not INFO.hardware_fallbacks) so the reason
        // the machine stopped using its GPU stays visible.
        state_->warning = "d3d12-video: codec " + std::to_string(codec) +
            " falls back to software after " + std::to_string(slot.failures) +
            " failed decodes (" + reason + ")";
        ++state_->warnings;
    }

    void GpuContext::NoteDecodeSuccess(uint32_t codec)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (codec >= kCodecSlots)
            return;
        state_->codecs[codec].failures = 0;
    }

    bool GpuContext::Disabled(uint32_t codec)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (codec >= kCodecSlots)
            return false;
        return state_->codecs[codec].disabled;
    }

    void GpuContext::NoteDecode()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        ++state_->decodes;
    }

    uint64_t GpuContext::Decodes()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->decodes;
    }
} // namespace imageloader
