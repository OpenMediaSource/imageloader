#ifndef IMAGELOADER_ADAPTER_PLAN_H
#define IMAGELOADER_ADAPTER_PLAN_H

// Which GPU serves which codec (N-17c), decided without a GPU (design §7.2.2).
//
// One `GpuContext` used to own one device: `IMAGELOADER_D3D12_ADAPTER` pinned the
// only adapter there was, so a machine whose HEVC decoder lives on one card and
// whose AV1 decoder lives on another could only use one of them — and the pin
// applied to every codec at once, because there was nowhere for a per-codec
// decision to live.
//
// The decision itself is arithmetic over identities: an adapter is a LUID plus a
// description, what it can serve is a bitmask of codecs, and a pin is either a
// LUID ("0x00000000:0x00015e78") or a case-insensitive fragment of the name. That
// is why it lives here, free of d3d12.h/dxgi.h: `imageloader_adapter_plan_test`
// asserts the assignment on a machine with no device at all, including the two
// cases a device cannot easily reproduce — a pin that names nothing, and a pin
// whose card has no decoder for the codec that asked.
//
// The backend half (gpu_context.cpp) creates one device per adapter that ends up
// owning a codec, enumerates that device's profiles, feeds the bitmask in here,
// and keeps the codec -> slot routing this unit returns.

#include <cstdint>
#include <string>
#include <vector>

namespace imageloader
{
namespace adapter_plan
{
    // DXGI_ADAPTER_DESC1::AdapterLuid, without dxgi.h.
    struct Luid
    {
        uint32_t high = 0;
        uint32_t low = 0;
    };

    // "0xHHHHHHHH:0xLLLLLLLL", the spelling AdapterLabel and the logs use.
    std::string FormatLuid(const Luid& luid);

    // The same spelling, parsed back. "0x" is optional on either half and the
    // digits are case-insensitive, so a LUID copied from dxdiag or from our own
    // log line both work. Anything with a stray character is rejected rather than
    // half-read: a mis-typed pin must not silently become LUID 0.
    bool ParseLuid(const std::string& text, Luid& out);

    // A case-insensitive substring of the adapter description. An empty fragment
    // matches nothing: "no pin" is spelled by an empty pin string before this is
    // ever called.
    bool MatchesName(const std::string& name, const std::string& fragment);

    // One enumerated adapter, as the picker sees it: identity, plus the codecs a
    // device created on it answered a profile for (`1u << IVP_LOAD_CODEC_*`).
    // Adapters that never produced a device are not listed at all.
    struct Adapter
    {
        Luid luid;
        std::string name;
        uint32_t codecs = 0;
    };

    // One codec's own pin (IMAGELOADER_D3D12_ADAPTER_HEVC / _AV1). An empty pin
    // means "no opinion", which is what the environment gives when unset.
    struct Want
    {
        uint32_t codec = 0;
        std::string pin;
    };

    enum class Verdict
    {
        // An adapter serves this codec.
        Assigned,
        // The pin names an adapter that was not enumerated (unplugged, disabled,
        // software, or no ID3D12VideoDevice).
        NoSuchAdapter,
        // The pinned adapter exists but has no decoder profile for this codec, so
        // the codec stays on the CPU path instead of quietly running on another
        // card: a pin is an instruction, not a suggestion.
        CodecMissing,
    };

    const char* VerdictName(Verdict verdict);

    struct Choice
    {
        uint32_t codec = 0;
        // Index into the adapter list, -1 when nothing serves this codec.
        int adapter = -1;
        Verdict verdict = Verdict::NoSuchAdapter;
        // "pinned" / "preferred" / "pinned-not-listed" / "pinned-without-codec" /
        // "no-capable-adapter": the label that goes into the log line.
        std::string reason;
        bool pinned = false;
    };

    // Decides one adapter per wanted codec. `fallback_pin` is
    // IMAGELOADER_D3D12_ADAPTER, the pin that used to apply to everything: a
    // codec with no pin of its own inherits it, which keeps a single-card pin
    // working exactly as before. A codec with no candidate and no pin gets
    // adapter -1 rather than the first capable one of another codec.
    std::vector<Choice> Assign(const std::vector<Adapter>& adapters,
        const std::vector<Want>& wants, const std::string& fallback_pin);

    // "HEVC -> 0 GeForce ... (pinned); AV1 -> 1 Intel ... (preferred)", or
    // "AV1 -> none (no-capable-adapter)". One fragment, no newline.
    std::string Describe(const std::vector<Choice>& choices,
        const std::vector<Adapter>& adapters);
}
}

#endif // IMAGELOADER_ADAPTER_PLAN_H
