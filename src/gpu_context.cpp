#include "gpu_context.h"

#include <windows.h>

#include <d3d12.h>
#include <d3d12video.h>
#include <dxgi1_6.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "imageloader/loader_contract.h"

namespace imageloader
{
    namespace
    {
        // Codec -> the profile this build drives is a *catalog* (profile_catalog.h),
        // not a row here: the catalog is hardware-free and bit-depth aware, and this
        // file only intersects it with what the driver enumerated (§7.2.2). Keys
        // there are the contract's IVP_LOAD_CODEC_* values, not TIFF compression
        // codes; the format adapter maps compression before asking.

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

        // A profile identity is the 16 bytes of a GUID in both spellings, so the
        // crossing between the driver's type and the catalog's is a copy.
        profile::ProfileId ToProfileId(const GUID& id)
        {
            static_assert(sizeof(GUID) == sizeof(profile::ProfileId),
                "a decode profile is the 16 bytes of a GUID");
            profile::ProfileId out{};
            std::memcpy(&out, &id, sizeof(out));
            return out;
        }

        GUID ToGuid(const profile::ProfileId& id)
        {
            GUID out{};
            std::memcpy(&out, &id, sizeof(out));
            return out;
        }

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

        std::string EnvString(const char* name)
        {
            const char* raw = std::getenv(name);
            if (raw == nullptr)
                return {};
            std::string value(raw);
            const size_t first = value.find_first_not_of(" \t");
            if (first == std::string::npos)
                return {};
            const size_t last = value.find_last_not_of(" \t");
            return value.substr(first, last - first + 1);
        }

        // Description plus LUID: a log line has to be matchable against dxdiag or
        // another process's own enumeration, and the name alone repeats on laptops
        // that expose the same GPU twice.
        std::string AdapterLabel(const DXGI_ADAPTER_DESC1& desc)
        {
            char name[160] = {};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name,
                sizeof(name), nullptr, nullptr);
            char luid[48] = {};
            std::snprintf(luid, sizeof(luid), "0x%08lx:0x%08lx",
                static_cast<unsigned long>(desc.AdapterLuid.HighPart),
                static_cast<unsigned long>(desc.AdapterLuid.LowPart));
            return std::string(name) + " [" + luid + "]";
        }

        // "Microsoft Basic Render Driver" (vendor 0x1414, device 0x008c) is WARP.
        // With no display attached DXGI ranks it as adapter 0 without setting the
        // software flag, so it must be filtered by identity as well.
        bool IsSoftwareAdapter(const DXGI_ADAPTER_DESC1& desc)
        {
            return (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
                (desc.VendorId == 0x1414 && desc.DeviceId == 0x008c);
        }

        // IMAGELOADER_D3D12_ADAPTER pins the adapter by LUID ("0x00000000:0x00015e78")
        // or by a case-insensitive fragment of its name. Unset means "whatever DXGI
        // ranks highest and actually decodes".
        bool MatchesAdapterOverride(const DXGI_ADAPTER_DESC1& desc,
            const std::string& want)
        {
            if (want.empty())
                return true;
            char luid[48] = {};
            std::snprintf(luid, sizeof(luid), "0x%08lx:0x%08lx",
                static_cast<unsigned long>(desc.AdapterLuid.HighPart),
                static_cast<unsigned long>(desc.AdapterLuid.LowPart));
            if (want == luid)
                return true;
            char name[160] = {};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name,
                sizeof(name), nullptr, nullptr);
            std::string haystack(name);
            std::string needle(want);
            for (char& c : haystack)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            for (char& c : needle)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return haystack.find(needle) != std::string::npos;
        }

        uint32_t MaxFeatureLevel(ID3D12Device* device)
        {
            D3D12_FEATURE_DATA_FEATURE_LEVELS levels{};
            const D3D_FEATURE_LEVEL wanted[] = {
                D3D_FEATURE_LEVEL_12_2,
                D3D_FEATURE_LEVEL_12_1,
                D3D_FEATURE_LEVEL_12_0,
                D3D_FEATURE_LEVEL_11_1,
                D3D_FEATURE_LEVEL_11_0,
            };
            levels.NumFeatureLevels = static_cast<UINT>(sizeof(wanted) /
                sizeof(wanted[0]));
            levels.pFeatureLevelsRequested = wanted;
            if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS,
                    &levels, sizeof(levels))))
            {
                return static_cast<uint32_t>(D3D_FEATURE_LEVEL_11_0);
            }
            return static_cast<uint32_t>(levels.MaxSupportedFeatureLevel);
        }

        // What a successful adapter pick hands back: a device that is known to
        // expose ID3D12VideoDevice, plus the identity of the adapter it came from.
        // Kept apart from GpuContext::State because the pick runs before the state
        // struct is complete in this translation unit.
        struct AdapterPick
        {
            ID3D12Device* device = nullptr;
            ID3D12VideoDevice* video = nullptr;
            DXGI_ADAPTER_DESC1 desc{};
            uint32_t feature_level = 0;
        };

        // Chooses the adapter instead of letting D3D12CreateDevice(nullptr) choose.
        // On a machine with no display attached DXGI ranks the WARP render driver
        // first, so the default device answers E_NOINTERFACE for video decode while
        // the real GPU next to it decodes fine (measured on a 960M laptop whose
        // panel is driven by a disabled iGPU). Every adapter is asked, not just the
        // first: the plugin only needs the one that exposes a decoder.
        bool CreateDeviceOnBestAdapter(AdapterPick& pick, std::string& error)
        {
            IDXGIFactory1* factory = nullptr;
            HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1),
                reinterpret_cast<void**>(&factory));
            if (FAILED(hr))
            {
                error = "d3d12-video: CreateDXGIFactory1 failed " + Hex(hr);
                return false;
            }
            // The GPU-preference ranking needs Windows 10 1803+; older systems
            // fall back to plain enumeration, which is still better than nullptr.
            IDXGIFactory6* ranked = nullptr;
            factory->QueryInterface(__uuidof(IDXGIFactory6),
                reinterpret_cast<void**>(&ranked));

            const std::string want = EnvString("IMAGELOADER_D3D12_ADAPTER");
            std::string tried;
            auto note = [&tried](const std::string& line)
            {
                if (!tried.empty())
                    tried += "; ";
                tried += line;
            };
            bool matched_override = want.empty();
            uint32_t seen = 0;

            for (UINT index = 0;; ++index)
            {
                IDXGIAdapter1* adapter = nullptr;
                if (ranked != nullptr)
                {
                    hr = ranked->EnumAdapterByGpuPreference(index,
                        DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                        __uuidof(IDXGIAdapter1),
                        reinterpret_cast<void**>(&adapter));
                }
                else
                {
                    hr = factory->EnumAdapters1(index, &adapter);
                }
                if (hr == DXGI_ERROR_NOT_FOUND)
                    break;
                if (FAILED(hr))
                {
                    note("enumeration stopped (" + Hex(hr) + ")");
                    break;
                }

                DXGI_ADAPTER_DESC1 desc{};
                adapter->GetDesc1(&desc);
                const std::string label = AdapterLabel(desc);
                ++seen;
                if (IsSoftwareAdapter(desc))
                {
                    note(label + ": software adapter");
                    adapter->Release();
                    continue;
                }
                if (!MatchesAdapterOverride(desc, want))
                {
                    note(label + ": not the requested adapter");
                    adapter->Release();
                    continue;
                }
                matched_override = true;

                ID3D12Device* device = nullptr;
                hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0,
                    __uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
                if (FAILED(hr))
                {
                    note(label + ": D3D12CreateDevice " + Hex(hr));
                    adapter->Release();
                    continue;
                }
                // A device without the video interface is a normal machine (a
                // remote session, a driver that ships the runtime without video
                // decode), not an error: the next adapter may still have it, and
                // the CPU path serves everything if none does.
                ID3D12VideoDevice* video = nullptr;
                hr = device->QueryInterface(__uuidof(ID3D12VideoDevice),
                    reinterpret_cast<void**>(&video));
                if (FAILED(hr))
                {
                    note(label + ": no ID3D12VideoDevice " + Hex(hr));
                    device->Release();
                    adapter->Release();
                    continue;
                }

                pick.device = device;
                pick.video = video;
                pick.desc = desc;
                pick.feature_level = MaxFeatureLevel(device);
                adapter->Release();
                break;
            }

            if (ranked != nullptr)
                ranked->Release();
            factory->Release();

            if (pick.device == nullptr)
            {
                if (!matched_override)
                    note("no adapter matched IMAGELOADER_D3D12_ADAPTER=" + want);
                error = "d3d12-video: no adapter exposes ID3D12VideoDevice (" +
                    std::to_string(seen) + " enumerated: " +
                    (tried.empty() ? std::string("none") : tried) + ")";
                return false;
            }
            return true;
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
        ID3D12Device* device = nullptr;
        ID3D12VideoDevice* video = nullptr;
        std::vector<GUID> profiles;
        // The report one line per enumerated profile (N-17b), built once per device:
        // it answers "what did the driver actually offer", which is the question a
        // new machine asks before anything can be driven.
        std::string profile_report;
        // IMAGELOADER_D3D12_PROFILE: drive this GUID instead of the catalog's pick,
        // for a driver that speaks a profile the catalog does not register. Off
        // unless the variable parses; never a compiled-in exception.
        bool forced = false;
        profile::ProfileId forced_id{};
        profile::Entry forced_entry{};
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
            state->profile_report.clear();
            state->forced = false;
        }

        // Environment flags elsewhere in the tree spell "off" as absent or "0"; a
        // profile report that costs nine driver queries must not be on by default.
        bool FlagEnabled(const char* name)
        {
            const std::string value = EnvString(name);
            return !value.empty() && value != "0" && value != "false";
        }

        // IMAGELOADER_D3D12_PROFILE=<guid|name>: drive that profile instead of the
        // catalog's pick. Read once per device; a value that parses to neither is a
        // warning rather than an error, so a typo cannot quietly take the hardware
        // path down (§7.2.2).
        void LoadProfileOverride(GpuContext::State* state)
        {
            state->forced = false;
            state->forced_id = profile::ProfileId{0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0}};
            const std::string text = EnvString("IMAGELOADER_D3D12_PROFILE");
            if (text.empty())
                return;
            profile::ProfileId id{0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0}};
            const profile::Entry* named = profile::FindByName(text);
            if (named != nullptr)
                id = named->id;
            else if (!profile::ParseId(text, id))
            {
                state->warning = "IMAGELOADER_D3D12_PROFILE=" + text +
                    " is neither a catalog profile name nor a GUID";
                return;
            }
            state->forced = true;
            state->forced_id = id;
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

        bool CheckSupport(GpuContext::State* state, const GUID& profile,
            uint32_t width, uint32_t height, uint32_t& tier, std::string& error);
        std::string BuildProfileReport(GpuContext::State* state);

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

            // Pick the adapter instead of taking DXGI's default one: with no display
            // attached the default is WARP, which answers E_NOINTERFACE for video
            // decode while the real GPU next to it decodes fine (§7.2.2). Failure
            // here is a capability answer, not an error: the CPU serves everything.
            AdapterPick pick;
            std::string adapter_error;
            if (!CreateDeviceOnBestAdapter(pick, adapter_error))
            {
                state->error = adapter_error;
                return false;
            }
            char adapter_name[160] = {};
            WideCharToMultiByte(CP_UTF8, 0, pick.desc.Description, -1, adapter_name,
                sizeof(adapter_name), nullptr, nullptr);
            state->adapter.name = adapter_name;
            state->adapter.vendor_id = pick.desc.VendorId;
            state->adapter.device_id = pick.desc.DeviceId;
            state->adapter.dedicated_bytes =
                static_cast<uint64_t>(pick.desc.DedicatedVideoMemory);
            state->adapter.feature_level = pick.feature_level;
            state->device = pick.device;
            state->video = pick.video;

            EnumerateProfiles(state);
            LoadProfileOverride(state);
            // Built once per device: the report is what a new machine can be triaged
            // from, so it is computed while the answers are still cheap and kept for
            // ProbeD3d12 and the optional log line.
            state->profile_report = BuildProfileReport(state);
            if (FlagEnabled("IMAGELOADER_D3D12_PROFILE_REPORT"))
                std::fprintf(stderr, "%s", state->profile_report.c_str());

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

        bool CheckSupport(GpuContext::State* state, const GUID& profile,
            uint32_t width, uint32_t height, uint32_t& tier, std::string& error);

        // The catalog row this driver can serve for `request`, or false with the
        // catalog's own reason. The intersection happens here and only here: the
        // catalog never learns about a machine, and this device code never learns
        // which GUID means which codec (§7.2.2).
        bool FindProfile(GpuContext::State* state, const profile::Request& request,
            const profile::Entry** out, std::string& error)
        {
            // IMAGELOADER_D3D12_PROFILE wins over the catalog, for a driver whose
            // profile has no row. It still has to be a profile the driver itself
            // enumerated: an id the driver never announced is a typo or a profile
            // from another machine, not a capability.
            if (state->forced)
            {
                bool enumerated = false;
                for (const GUID& id : state->profiles)
                {
                    if (profile::Equal(ToProfileId(id), state->forced_id))
                    {
                        enumerated = true;
                        break;
                    }
                }
                if (!enumerated)
                {
                    error = "forced-profile-not-enumerated: " +
                        profile::Format(state->forced_id) +
                        " (IMAGELOADER_D3D12_PROFILE) is not in the driver's list";
                    return false;
                }
                const profile::Entry* known = profile::Identify(state->forced_id);
                if (known != nullptr)
                {
                    if (out != nullptr)
                        *out = known;
                    return true;
                }
                // A profile the catalog does not register: report it under the codec
                // that asked, so the submission below is exactly the diagnostic —
                // the driver either accepts this bitstream under that GUID or it
                // does not.
                state->forced_entry.codec = request.codec;
                state->forced_entry.bit_depth = request.bit_depth;
                state->forced_entry.chroma = request.chroma;
                state->forced_entry.id = state->forced_id;
                state->forced_entry.name = "forced-profile";
                if (out != nullptr)
                    *out = &state->forced_entry;
                return true;
            }
            std::vector<profile::ProfileId> available;
            available.reserve(state->profiles.size());
            for (const GUID& id : state->profiles)
                available.push_back(ToProfileId(id));
            const profile::Entry* entry = profile::Resolve(request, available, error);
            if (entry == nullptr)
                return false;
            if (out != nullptr)
                *out = entry;
            return true;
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
            // a 4K block fit, it only makes every tile pay a round trip. The
            // profile the answer belongs to cannot change under a live device (the
            // array is cleared on rebuild and on MarkLost), so the memo does not
            // have to carry it.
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
            // The geometry question carries the stream shape this build submits:
            // 8-bit 4:2:0. Asking for a Main10 profile because the driver has one
            // would describe a picture this backend cannot read back yet.
            profile::Request shape;
            shape.codec = codec;
            const profile::Entry* entry = nullptr;
            std::string reason;
            if (!FindProfile(state, shape, &entry, reason))
            {
                error = "d3d12-video: " + reason;
                return false;
            }
            const bool supported = CheckSupport(state, ToGuid(entry->id), width,
                height, tier, error);
            if (memo != nullptr)
            {
                memo->width = width;
                memo->height = height;
                memo->tier = supported ? tier : 0;
                memo->queried = true;
                memo->supported = supported;
            }
            return supported;
        }

        // The driver's own answer for one profile at one geometry, with NV12 out
        // (the only format this backend reads back). Two callers: the per-block gate
        // above, and the profile report below, which asks every enumerated profile
        // the same question without knowing which codec it belongs to.
        bool CheckSupport(GpuContext::State* state, const GUID& profile,
            uint32_t width, uint32_t height, uint32_t& tier, std::string& error)
        {
            tier = 0;
            D3D12_FEATURE_DATA_VIDEO_DECODE_SUPPORT support{};
            support.NodeIndex = 0;
            support.Configuration.DecodeProfile = profile;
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
                error = "d3d12-video: driver does not support " +
                    std::to_string(width) + "x" + std::to_string(height) +
                    " NV12 decode";
                return false;
            }
            tier = static_cast<uint32_t>(support.DecodeTier);
            return true;
        }

        // One line per enumerated profile: what the driver offers, which of those
        // rows this build knows, and what the driver itself answers for NV12 at
        // 1080p and 4K. A profile nobody registered is printed by GUID and asked
        // anyway, so a new machine can be triaged from a log instead of from code
        // (§7.2.2).
        std::string BuildProfileReport(GpuContext::State* state)
        {
            std::string report = "d3d12-video: " +
                std::to_string(state->profiles.size()) + " decoder profile(s) on " +
                (state->adapter.name.empty() ? "an unnamed adapter"
                                             : state->adapter.name);
            if (state->forced)
                report += ", forced " + profile::Format(state->forced_id);
            report += "\n";
            for (size_t index = 0; index < state->profiles.size(); ++index)
            {
                const profile::ProfileId id = ToProfileId(state->profiles[index]);
                const profile::Entry* known = profile::Identify(id);
                report += "  [" + std::to_string(index) + "] " + profile::Format(id);
                if (known != nullptr)
                {
                    report += " " + std::string(known->name) + " (codec " +
                        std::to_string(known->codec) + ", " +
                        std::to_string(known->bit_depth) + "-bit " +
                        profile::ChromaName(known->chroma) + ")";
                }
                else
                {
                    report += " unknown (not in this build's catalog)";
                }
                for (const uint32_t height : {1080u, 2160u})
                {
                    const uint32_t width = height == 1080u ? 1920u : 3840u;
                    uint32_t tier = 0;
                    std::string ignored;
                    if (CheckSupport(state, state->profiles[index], width, height,
                            tier, ignored))
                        report += ", " + std::to_string(width) + "x" +
                            std::to_string(height) + " tier " + std::to_string(tier);
                    else
                        report += ", " + std::to_string(width) + "x" +
                            std::to_string(height) + " refused";
                }
                report += "\n";
            }
            return report;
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
        // The claim question is asked for the shape this build can submit; a
        // bitstream that needs more is rejected by the backend before it gets
        // here (§7.2.2, the NV12 gate).
        profile::Request shape;
        shape.codec = codec;
        std::string ignored;
        return FindProfile(state_, shape, nullptr, ignored);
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
        profile::Request shape;
        shape.codec = codec;
        const profile::Entry* entry = nullptr;
        std::string ignored;
        if (!FindProfile(state_, shape, &entry, ignored))
            return false;
        profile = ToGuid(entry->id);
        return true;
    }

    bool GpuContext::ResolveProfile(const profile::Request& request,
        profile::Entry& out, std::string& error)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
        {
            error = state_->error.empty()
                ? "d3d12-video: no adapter exposes ID3D12VideoDevice"
                : state_->error;
            return false;
        }
        const profile::Entry* entry = nullptr;
        std::string reason;
        if (!FindProfile(state_, request, &entry, reason))
        {
            error = "d3d12-video: " + reason;
            return false;
        }
        out = *entry;
        return true;
    }

    std::string GpuContext::ProfileReport()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return std::string();
        if (state_->profile_report.empty())
            state_->profile_report = BuildProfileReport(state_);
        return state_->profile_report;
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
