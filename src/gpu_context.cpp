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

#include "codec_claim.h"

#include "decode/adapter_plan.h"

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
        constexpr uint32_t kCodecSlots = kCodecClaimSlots;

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

        // Failed submissions and their limit live in `codec_claim.*`: that rule is
        // arithmetic, not a driver fact, so it is also tested on machines with no
        // device at all (design §7.1).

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

        // IMAGELOADER_D3D12_ADAPTER and the per-codec pins are resolved by
        // `adapter_plan` (decode/adapter_plan.h), not here: the same matcher has to
        // agree with what the pins mean for a codec that has its own, and that half
        // is hardware-free so it can be asserted without a device (N-17c).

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

        // What a successful adapter enumeration hands back: a device that is known
        // to expose ID3D12VideoDevice, plus the identity of the adapter it came
        // from. Kept apart from GpuContext::State because the enumeration runs
        // before the state struct is complete in this translation unit.
        struct AdapterCandidate
        {
            ID3D12Device* device = nullptr;
            ID3D12VideoDevice* video = nullptr;
            DXGI_ADAPTER_DESC1 desc{};
            uint32_t feature_level = 0;
        };

        // Description as UTF-8, without the LUID: this is the name a pin matches and
        // the one the plan prints.
        std::string NameOf(const DXGI_ADAPTER_DESC1& desc)
        {
            char name[160] = {};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name,
                sizeof(name), nullptr, nullptr);
            return name;
        }

        // Creates a device on every adapter that exposes a video interface, instead
        // of letting D3D12CreateDevice(nullptr) choose and stopping at the first
        // hit. On a machine with no display attached DXGI ranks the WARP render
        // driver first, so the default device answers E_NOINTERFACE for video decode
        // while the real GPU next to it decodes fine (measured on a 960M laptop
        // whose panel is driven by a disabled iGPU).
        //
        // Every candidate is kept, not just the first: which adapter serves which
        // codec is decided afterwards by `adapter_plan`, and one card may have HEVC
        // while another has AV1 (N-17c). A candidate that fails is noted with its
        // reason, so a machine that ends up with nothing says why for each card.
        bool CreateDevicesOnAdapters(std::vector<AdapterCandidate>& out,
            std::string& error)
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

            std::string tried;
            auto note = [&tried](const std::string& line)
            {
                if (!tried.empty())
                    tried += "; ";
                tried += line;
            };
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

                AdapterCandidate candidate;
                candidate.device = device;
                candidate.video = video;
                candidate.desc = desc;
                candidate.feature_level = MaxFeatureLevel(device);
                out.push_back(candidate);
                adapter->Release();
            }

            if (ranked != nullptr)
                ranked->Release();
            factory->Release();

            if (out.empty())
            {
                error = "d3d12-video: no adapter exposes ID3D12VideoDevice (" +
                    std::to_string(seen) + " enumerated: " +
                    (tried.empty() ? std::string("none") : tried) + ")";
                return false;
            }
            return true;
        }
    } // namespace

    // One device the context owns: the interfaces, the identity of the adapter it
    // came from, and everything whose answer depends on which card is asking —
    // the profile list, the report block, the per-codec withdrawal and the geometry
    // memo. Two cards must never share any of those (N-17c).
    struct DeviceSlot
    {
        ID3D12Device* device = nullptr;
        ID3D12VideoDevice* video = nullptr;
        DXGI_ADAPTER_DESC1 desc{};
        uint32_t feature_level = 0;
        std::vector<GUID> profiles;
        // One line per enumerated profile, as this device answered it.
        std::string report;
        // Why this device claims no codec, when it claims none ("no decoder
        // profiles"): a capability answer worth keeping for the log.
        std::string note;
        // 1u << IVP_LOAD_CODEC_* for every codec a profile was resolved for, which
        // is the only thing the assignment is allowed to believe about a card.
        uint32_t codecs = 0;
        CodecClaims claims;
        SupportMemo support[kCodecSlots];
    };

    namespace
    {
        // No device serves a codec. Kept out of the valid range of slots rather
        // than spelled as 0, which is a real slot.
        constexpr uint32_t kNoDevice = 0xFFFFFFFFu;
    }

    struct GpuContext::State
    {
        State() { codec_device.assign(kCodecSlots, kNoDevice); }

        std::mutex mutex;
        bool tried = false;
        bool available = false;
        bool lost = false;
        std::string error;
        GpuAdapterInfo adapter;
        // One entry per adapter that serves at least one codec (or, on a machine
        // whose video interfaces have no decoder profile at all, the first one, so
        // "device present, nothing decodable" stays distinguishable from "no
        // device").
        std::vector<DeviceSlot> devices;
        // codec -> index into devices, or kNoDevice.
        std::vector<uint32_t> codec_device;
        // The report one line per enumerated profile (N-17b), built once per device
        // set: it answers "what did the driver actually offer" per card, prefixed by
        // the codec -> device assignment (N-17c).
        std::string profile_report;
        // "HEVC -> 0 <name> (pinned); AV1 -> 1 <name> (preferred)".
        std::string assignment;
        // IMAGELOADER_D3D12_PROFILE: drive this GUID instead of the catalog's pick,
        // for a driver that speaks a profile the catalog does not register. Off
        // unless the variable parses; never a compiled-in exception. It is a
        // property of the build's session, not of a card, so it stays here.
        bool forced = false;
        profile::ProfileId forced_id{};
        profile::Entry forced_entry{};
        uint64_t bytes = 0;
        uint64_t peak = 0;
        uint64_t resident = 0;
        uint64_t resident_peak = 0;
        uint64_t peak_total = 0;
        uint64_t generation = 1;
        uint64_t pool_hits = 0;
        uint64_t pool_misses = 0;
        uint64_t pool_device_budget = 0;
        uint64_t pool_staging_budget = 0;
        std::string warning;
        uint32_t warnings = 0;
        uint64_t decodes = 0;
    };

    namespace
    {
        // Every device the set holds, released; the routing goes with them.
        void ReleaseDevices(GpuContext::State* state)
        {
            for (DeviceSlot& slot : state->devices)
            {
                if (slot.video != nullptr)
                    slot.video->Release();
                if (slot.device != nullptr)
                    slot.device->Release();
                slot.video = nullptr;
                slot.device = nullptr;
                slot.profiles.clear();
                slot.report.clear();
            }
            state->devices.clear();
            state->codec_device.assign(kCodecSlots, kNoDevice);
            state->profile_report.clear();
            state->assignment.clear();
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

        bool CheckSupport(const DeviceSlot& slot, const GUID& profile,
            uint32_t width, uint32_t height, uint32_t& tier, std::string& error);
        std::string BuildDeviceReport(const GpuContext::State* state,
            const DeviceSlot& slot);
        bool FindProfile(const GpuContext::State* state, const DeviceSlot& slot,
            const profile::Request& request, const profile::Entry** out,
            std::string& error);

        // A per-device question, so a card that announces no profiles does not
        // poison the answers of the card next to it (N-17c). An empty list is a
        // capability answer, not a failure: the note is kept for the log and every
        // codec routed to this card stays on the CPU path.
        void EnumerateProfiles(DeviceSlot& slot)
        {
            slot.profiles.clear();
            slot.note.clear();
            D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILE_COUNT count{};
            count.NodeIndex = 0;
            const HRESULT count_hr = slot.video->CheckFeatureSupport(
                D3D12_FEATURE_VIDEO_DECODE_PROFILE_COUNT, &count, sizeof(count));
            if (FAILED(count_hr) || count.ProfileCount == 0)
            {
                slot.note = "d3d12-video: no decoder profiles (" + Hex(count_hr) +
                    ")";
                return;
            }
            slot.profiles.assign(count.ProfileCount, GUID{});
            D3D12_FEATURE_DATA_VIDEO_DECODE_PROFILES list{};
            list.NodeIndex = 0;
            list.ProfileCount = count.ProfileCount;
            list.pProfiles = slot.profiles.data();
            const HRESULT list_hr = slot.video->CheckFeatureSupport(
                D3D12_FEATURE_VIDEO_DECODE_PROFILES, &list, sizeof(list));
            if (FAILED(list_hr))
            {
                slot.profiles.clear();
                slot.note = "d3d12-video: profile enumeration failed " + Hex(list_hr);
            }
        }

        // The codecs this card answered a profile for: the only thing the routing
        // is allowed to believe about an adapter, because a device that enumerates a
        // GUID and refuses the block is still not a decoder for that codec (§7.2.2,
        // the unknown-profile archive).
        uint32_t CodecMask(const GpuContext::State* state, const DeviceSlot& slot)
        {
            uint32_t mask = 0;
            const uint32_t codecs[] = {IVP_LOAD_CODEC_HEVC, IVP_LOAD_CODEC_AV1};
            for (const uint32_t codec : codecs)
            {
                profile::Request shape;
                shape.codec = codec;
                std::string ignored;
                if (FindProfile(state, slot, shape, nullptr, ignored))
                    mask |= 1u << codec;
            }
            return mask;
        }

        // Everything the assignment can act on: identity plus the mask above.
        std::vector<adapter_plan::Adapter> DescribeAdapters(
            const std::vector<AdapterCandidate>& candidates,
            const std::vector<DeviceSlot>& slots)
        {
            std::vector<adapter_plan::Adapter> described;
            described.reserve(candidates.size());
            for (size_t index = 0; index < candidates.size(); ++index)
            {
                adapter_plan::Adapter card;
                card.luid.high = static_cast<uint32_t>(
                    candidates[index].desc.AdapterLuid.HighPart);
                card.luid.low = static_cast<uint32_t>(
                    candidates[index].desc.AdapterLuid.LowPart);
                card.name = NameOf(candidates[index].desc);
                card.codecs = slots[index].codecs;
                described.push_back(card);
            }
            return described;
        }

        bool CheckSupport(GpuContext::State* state, const GUID& profile,
            uint32_t width, uint32_t height, uint32_t& tier, std::string& error);
        std::string BuildProfileReport(GpuContext::State* state);

        bool EnsureDevice(GpuContext::State* state)
        {
            if (!state->devices.empty())
            {
                // A removed device must stop answering capability questions before
                // the next source trusts them (§7.1 device loss); the call after
                // that rebuilds. One card going away invalidates the whole
                // assignment — the codec that ran there has no device any more —
                // so the set is dropped and the next call re-plans.
                for (const DeviceSlot& slot : state->devices)
                {
                    const HRESULT removed = slot.device->GetDeviceRemovedReason();
                    if (SUCCEEDED(removed))
                        continue;
                    ReleaseDevices(state);
                    state->tried = false;
                    state->available = false;
                    ++state->generation;
                    state->error = "d3d12-video: device removed (" + Hex(removed) +
                        ")";
                    return false;
                }
                return state->available;
            }
            // A machine that already failed stays failed for the life of the
            // process: creating a D3D12 device per block would cost more than the
            // CPU decode it replaces.
            if (state->tried)
                return state->available;
            state->tried = true;

            // Read once per device set; a forced profile is a session property, so
            // it is in place before any card is asked what it can decode.
            LoadProfileOverride(state);

            // Every adapter that exposes a video interface becomes a candidate; the
            // per-codec routing decides which of them are kept (N-17c). Failure here
            // is a capability answer, not an error: the CPU serves everything.
            std::vector<AdapterCandidate> candidates;
            std::string adapter_error;
            if (!CreateDevicesOnAdapters(candidates, adapter_error))
            {
                state->error = adapter_error;
                return false;
            }

            std::vector<DeviceSlot> slots(candidates.size());
            for (size_t index = 0; index < candidates.size(); ++index)
            {
                DeviceSlot& slot = slots[index];
                slot.device = candidates[index].device;
                slot.video = candidates[index].video;
                slot.desc = candidates[index].desc;
                slot.feature_level = candidates[index].feature_level;
                EnumerateProfiles(slot);
                slot.codecs = CodecMask(state, slot);
                slot.report = BuildDeviceReport(state, slot);
            }

            // IMAGELOADER_D3D12_ADAPTER_HEVC / _AV1 pin a codec to a card;
            // IMAGELOADER_D3D12_ADAPTER stays the pin for codecs without their own,
            // which is the single-card behaviour unchanged (adapter_plan_test).
            std::vector<adapter_plan::Want> wants;
            wants.push_back({IVP_LOAD_CODEC_HEVC,
                EnvString("IMAGELOADER_D3D12_ADAPTER_HEVC")});
            wants.push_back({IVP_LOAD_CODEC_AV1,
                EnvString("IMAGELOADER_D3D12_ADAPTER_AV1")});
            const std::vector<adapter_plan::Adapter> described =
                DescribeAdapters(candidates, slots);
            const std::vector<adapter_plan::Choice> choices = adapter_plan::Assign(
                described, wants, EnvString("IMAGELOADER_D3D12_ADAPTER"));
            state->assignment = adapter_plan::Describe(choices, described);

            // Which candidates are kept: those that serve at least one codec. The
            // rest are released, so a machine with four adapters does not pay for
            // three devices nothing runs on.
            std::vector<bool> keep(candidates.size(), false);
            bool any_assigned = false;
            for (const adapter_plan::Choice& choice : choices)
            {
                if (choice.adapter < 0)
                    continue;
                keep[static_cast<size_t>(choice.adapter)] = true;
                any_assigned = true;
            }
            if (!any_assigned)
            {
                // A video interface with no decoder profile at all is still a device
                // present: keep the first one so INFO and the probe can tell "a
                // device exists, it just decodes nothing" from "no device".
                keep[0] = true;
            }

            std::vector<uint32_t> kept_slot(candidates.size(), kNoDevice);
            state->devices.clear();
            state->codec_device.assign(kCodecSlots, kNoDevice);
            for (size_t index = 0; index < candidates.size(); ++index)
            {
                if (!keep[index])
                {
                    candidates[index].video->Release();
                    candidates[index].device->Release();
                    continue;
                }
                kept_slot[index] = static_cast<uint32_t>(state->devices.size());
                state->devices.push_back(std::move(slots[index]));
            }
            for (const adapter_plan::Choice& choice : choices)
            {
                if (choice.adapter < 0 || choice.codec >= kCodecSlots)
                    continue;
                state->codec_device[choice.codec] =
                    kept_slot[static_cast<size_t>(choice.adapter)];
            }

            // The device that serves the most codecs speaks for the context in INFO
            // and the probe; ties go to the first, which is also DXGI's ranking.
            size_t primary = 0;
            size_t best = 0;
            for (size_t index = 0; index < state->devices.size(); ++index)
            {
                size_t served = 0;
                for (uint32_t codec = 0; codec < kCodecSlots; ++codec)
                {
                    if (state->codec_device[codec] == index)
                        ++served;
                }
                if (served > best)
                {
                    best = served;
                    primary = index;
                }
            }
            const DeviceSlot& primary_slot = state->devices[primary];
            state->adapter.name = NameOf(primary_slot.desc);
            state->adapter.vendor_id = primary_slot.desc.VendorId;
            state->adapter.device_id = primary_slot.desc.DeviceId;
            state->adapter.dedicated_bytes =
                static_cast<uint64_t>(primary_slot.desc.DedicatedVideoMemory);
            state->adapter.feature_level = primary_slot.feature_level;

            // Built once per device set: the report is what a new machine can be
            // triaged from, so it is computed while the answers are still cheap and
            // kept for ProbeD3d12 and the optional log line.
            state->profile_report = "d3d12-video: " +
                std::to_string(state->devices.size()) + " device(s): " +
                state->assignment + "\n";
            for (const DeviceSlot& slot : state->devices)
                state->profile_report += slot.report;
            if (FlagEnabled("IMAGELOADER_D3D12_PROFILE_REPORT"))
                std::fprintf(stderr, "%s", state->profile_report.c_str());

            // A card that announced no decoder profile at all leaves its note as the
            // context's error, so the log says why nothing here decodes.
            if (state->error.empty() && !state->devices[primary].note.empty())
                state->error = state->devices[primary].note;

            // A new device set invalidates every pooled object the previous one
            // handed out, so the generation moves with it (§9: a lost device must
            // never be reused through a stale surface). The pool also keys each
            // object on its device slot, so a rebuild that keeps the same codec on
            // the same slot still cannot hand out a dead card's surface (N-17c).
            ++state->generation;
            state->available = true;
            return true;
        }

        // The catalog row the device behind `slot` can serve for `request`, or
        // false with the catalog's own reason. The intersection happens here and
        // only here: the catalog never learns about a machine, and this device code
        // never learns which GUID means which codec (§7.2.2). Which device asks is
        // now part of the question (N-17c): two cards enumerate different lists and
        // answer differently for the same stream shape.
        bool FindProfile(const GpuContext::State* state, const DeviceSlot& slot,
            const profile::Request& request, const profile::Entry** out,
            std::string& error)
        {
            // IMAGELOADER_D3D12_PROFILE wins over the catalog, for a driver whose
            // profile has no row. It still has to be a profile the driver itself
            // enumerated: an id the driver never announced is a typo or a profile
            // from another machine, not a capability.
            if (state->forced)
            {
                bool enumerated = false;
                for (const GUID& id : slot.profiles)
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
                // does not. The entry is per-context because it is one diagnostic
                // answer, not a capability of any one card.
                GpuContext::State* mutable_state =
                    const_cast<GpuContext::State*>(state);
                mutable_state->forced_entry.codec = request.codec;
                mutable_state->forced_entry.bit_depth = request.bit_depth;
                mutable_state->forced_entry.chroma = request.chroma;
                mutable_state->forced_entry.id = state->forced_id;
                mutable_state->forced_entry.name = "forced-profile";
                if (out != nullptr)
                    *out = &mutable_state->forced_entry;
                return true;
            }
            std::vector<profile::ProfileId> available;
            available.reserve(slot.profiles.size());
            for (const GUID& id : slot.profiles)
                available.push_back(ToProfileId(id));
            const profile::Entry* entry = profile::Resolve(request, available, error);
            if (entry == nullptr)
                return false;
            if (out != nullptr)
                *out = entry;
            return true;
        }

        bool QuerySupport(const GpuContext::State* state, DeviceSlot& slot,
            uint32_t codec, uint32_t width, uint32_t height, uint32_t& tier,
            std::string& error)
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
            // memo lives in the slot, which a rebuild replaces), so it does not
            // have to carry the profile.
            SupportMemo* memo = codec < kCodecSlots ? &slot.support[codec] : nullptr;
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
            if (!FindProfile(state, slot, shape, &entry, reason))
            {
                error = "d3d12-video: " + reason;
                return false;
            }
            const bool supported = CheckSupport(slot, ToGuid(entry->id), width,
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
        // (the only format this backend reads back), asked on one card. Two
        // callers: the per-block gate above, and the profile report below, which
        // asks every enumerated profile the same question without knowing which
        // codec it belongs to.
        bool CheckSupport(const DeviceSlot& slot, const GUID& profile,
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
            const HRESULT hr = slot.video->CheckFeatureSupport(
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

        // One line per enumerated profile: what this card offers, which of those
        // rows this build knows, and what the card itself answers for NV12 at
        // 1080p and 4K. A profile nobody registered is printed by GUID and asked
        // anyway, so a new machine can be triaged from a log instead of from code
        // (§7.2.2). With more than one device (N-17c) each block names its card, so
        // "the iGPU has HEVC, the dGPU does not" is readable instead of averaged.
        std::string BuildDeviceReport(const GpuContext::State* state,
            const DeviceSlot& slot)
        {
            std::string report = "d3d12-video: " +
                std::to_string(slot.profiles.size()) + " decoder profile(s) on " +
                AdapterLabel(slot.desc);
            if (state->forced)
                report += ", forced " + profile::Format(state->forced_id);
            report += "\n";
            if (!slot.note.empty())
                report += "  " + slot.note + "\n";
            for (size_t index = 0; index < slot.profiles.size(); ++index)
            {
                const profile::ProfileId id = ToProfileId(slot.profiles[index]);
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
                    if (CheckSupport(slot, slot.profiles[index], width, height,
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

        // The device a codec runs on, or nullptr when nothing serves it. Every
        // codec-shaped question goes through here, so "this codec has no card" is
        // one answer instead of a per-method special case (N-17c).
        DeviceSlot* DeviceFor(GpuContext::State* state, uint32_t codec)
        {
            if (codec >= state->codec_device.size())
                return nullptr;
            const uint32_t index = state->codec_device[codec];
            if (index == kNoDevice || index >= state->devices.size())
                return nullptr;
            return &state->devices[index];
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
        ReleaseDevices(state_);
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

    uint32_t GpuContext::DeviceCount()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return 0;
        return static_cast<uint32_t>(state_->devices.size());
    }

    std::string GpuContext::Assignment()
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return std::string();
        return state_->assignment;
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
        DeviceSlot* slot = DeviceFor(state_, codec);
        if (slot == nullptr)
            return false;
        // The claim question is asked for the shape this build can submit; a
        // bitstream that needs more is rejected by the backend before it gets
        // here (§7.2.2, the NV12 gate).
        profile::Request shape;
        shape.codec = codec;
        std::string ignored;
        return FindProfile(state_, *slot, shape, nullptr, ignored);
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
        DeviceSlot* slot = DeviceFor(state_, codec);
        if (slot == nullptr)
        {
            // Not a device failure: no card was assigned this codec (a pin that
            // names nothing, or a card without that decoder), so the answer is the
            // CPU path plus the reason.
            error = "d3d12-video: no device serves codec " +
                std::to_string(codec) + " (" +
                (state_->assignment.empty() ? "no assignment" : state_->assignment) +
                ")";
            tier = 0;
            return false;
        }
        return QuerySupport(state_, *slot, codec, width, height, tier, error);
    }

    bool GpuContext::BindDevices(uint32_t codec, GpuDeviceHandles& out)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return false;
        DeviceSlot* slot = DeviceFor(state_, codec);
        if (slot == nullptr)
            return false;
        out.device = slot->device;
        out.video = slot->video;
        out.slot = state_->codec_device[codec];
        return out.device != nullptr && out.video != nullptr;
    }

    bool GpuContext::DecoderProfile(uint32_t codec, GUID& profile)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->lost || !EnsureDevice(state_))
            return false;
        DeviceSlot* slot = DeviceFor(state_, codec);
        if (slot == nullptr)
            return false;
        profile::Request shape;
        shape.codec = codec;
        const profile::Entry* entry = nullptr;
        std::string ignored;
        if (!FindProfile(state_, *slot, shape, &entry, ignored))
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
        DeviceSlot* slot = DeviceFor(state_, request.codec);
        if (slot == nullptr)
        {
            error = "d3d12-video: no device serves codec " +
                std::to_string(request.codec) + " (" +
                (state_->assignment.empty() ? "no assignment" : state_->assignment) +
                ")";
            return false;
        }
        const profile::Entry* entry = nullptr;
        std::string reason;
        if (!FindProfile(state_, *slot, request, &entry, reason))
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

    void GpuContext::NotePoolBudget(uint64_t device_bytes, uint64_t staging_bytes)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->pool_device_budget = device_bytes;
        state_->pool_staging_budget = staging_bytes;
    }

    void GpuContext::PoolBudget(uint64_t& device_bytes, uint64_t& staging_bytes)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        device_bytes = state_->pool_device_budget;
        staging_bytes = state_->pool_staging_budget;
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
        // Withdrawal and memo lived in the dead device slots and go with them, so
        // a codec that failed here gets a fair attempt on the next set.
        state_->error = "d3d12-video: device lost";
        ReleaseDevices(state_);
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
        // The streak belongs to the card the codec runs on: two cards can differ in
        // whether they serve the same codec, so one card's failures must not
        // withdraw the other's claim (N-17c).
        DeviceSlot* slot = DeviceFor(state_, codec);
        if (slot == nullptr)
            return;
        if (!slot->claims.NoteFailure(codec))
            return;
        // Withdrawing the claim is the fallback itself, not a decode failure: the
        // block was already served by the software decoder. Recorded through the
        // warning channel (a log line, not INFO.hardware_fallbacks) so the reason
        // the machine stopped using its GPU stays visible.
        state_->warning = "d3d12-video: codec " + std::to_string(codec) +
            " falls back to software after " +
            std::to_string(slot->claims.Failures(codec)) +
            " failed decodes (" + reason + ")";
        ++state_->warnings;
    }

    void GpuContext::NoteDecodeSuccess(uint32_t codec)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        DeviceSlot* slot = DeviceFor(state_, codec);
        if (slot == nullptr)
            return;
        slot->claims.NoteSuccess(codec);
    }

    bool GpuContext::Disabled(uint32_t codec)
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        DeviceSlot* slot = DeviceFor(state_, codec);
        if (slot == nullptr)
            return false;
        return slot->claims.Disabled(codec);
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
