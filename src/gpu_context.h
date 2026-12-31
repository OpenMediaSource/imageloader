#ifndef IMAGELOADER_GPU_CONTEXT_H
#define IMAGELOADER_GPU_CONTEXT_H

// Headless D3D12 device owned by the plugin process (§3.4: the plugin never
// borrows the host's graphics context). Everything the hardware decode backend
// needs to decide "can this machine decode this block" lives here, so a test can
// ask the question without creating a decoder, and INFO can report honest
// capability bits.
//
// D3D12 is the only graphics API the hardware path drives (P1-2). One device used
// to serve every codec; since N-17c a machine can spread codecs over more than one
// adapter (design §7.2.2), so the context owns one device per adapter that ends up
// serving at least one codec and routes a codec to its own device. The rule that
// decides the routing is `adapter_plan` (decode/adapter_plan.h), which has no D3D
// header in it. JPEG is deliberately absent from the profile catalog: the video
// decode profiles contain no JPEG entry at all (§7.2.1), so JPEG never leaves the
// CPU path.

#include <cstdint>
#include <string>

#include <guiddef.h>

#include "decode/profile_catalog.h"

// d3d12.h is deliberately not included here: it drags in windows/rpcndr headers
// whose macros collide with ordinary identifiers in the decode tests. The two
// types this header names are forward-declared instead, and only
// gpu_context.cpp and the D3D12 backend see the real declarations.
struct ID3D12Device;
struct ID3D12VideoDevice;

namespace imageloader
{
    struct GpuAdapterInfo
    {
        std::string name;
        uint32_t vendor_id = 0;
        uint32_t device_id = 0;
        uint64_t dedicated_bytes = 0;
        uint32_t feature_level = 0;
    };

    // Borrowed interfaces for a decode. Valid only while the context is
    // available: a device-lost event releases them, so a backend re-binds for
    // every decode instead of caching them.
    struct GpuDeviceHandles
    {
        ID3D12Device* device = nullptr;
        ID3D12VideoDevice* video = nullptr;
        // Which of the context's devices handed these out. Everything a decode
        // creates is bound to that device, so the pool keys on it: the same profile
        // and geometry exist on every card that can decode the codec, and an object
        // from one card can never be submitted on another (N-17c).
        uint32_t slot = 0;
    };

    class GpuContext
    {
    public:
        // Opaque device state. Declared public only so the helpers in
        // gpu_context.cpp can name the type; no other file should touch it.
        struct State;

        // Process-wide: the device set serves every source, because a D3D12 device
        // is expensive to create and each source would otherwise pay for its own.
        static GpuContext& Instance();

        GpuContext(const GpuContext&) = delete;
        GpuContext& operator=(const GpuContext&) = delete;

        // True once at least one hardware D3D12 device and its video interface
        // exist. A machine without a usable adapter (RDP session, no GPU, driver
        // removed) answers false and every caller must stay on the CPU path.
        bool Available();
        // The adapter of the device that serves the most codecs (ties: the first).
        // This is what INFO reports; per-codec identities are in Assignment().
        const GpuAdapterInfo& Adapter();
        std::string LastError();
        // How many devices the context owns, and which codec runs on which of them:
        // "HEVC -> 0 <name> (pinned); AV1 -> 1 <name> (preferred)".
        uint32_t DeviceCount();
        std::string Assignment();

        // IVP_LOAD_CODEC_* the driver exposes a decoder profile for, resolved for
        // the 8-bit 4:2:0 shape this build submits. JPEG answers false by
        // construction; see the note at the top of this file.
        bool HasProfile(uint32_t codec);

        // Whether the driver accepts a decoder configuration for a block of this
        // geometry. This is the per-block decision §7.1 requires: a profile can
        // exist while a tile is too large for the driver's surfaces.
        bool AcceptsBlock(uint32_t codec, uint32_t width, uint32_t height);

        // The same question, with the driver's decode tier and its own reason for
        // a refusal. The backend uses it to decide whether a decoder heap can be
        // created before it allocates anything.
        bool DecodeSupport(uint32_t codec, uint32_t width, uint32_t height,
            uint32_t& tier, std::string& error);

        // The interfaces a decode of `codec` needs, plus the slot they belong to.
        // False when nothing serves that codec (the codec stays on the CPU path) or
        // the context is lost.
        bool BindDevices(uint32_t codec, GpuDeviceHandles& out);

        // The profile GUID the driver exposes for this codec, which the decoder
        // descriptor and the decoder heap descriptor must carry. This is the
        // resolution for the shape the backend submits today (8-bit 4:2:0);
        // ResolveProfile answers for any shape.
        bool DecoderProfile(uint32_t codec, GUID& profile);

        // The catalog row this driver can serve for a stream of the given shape
        // (codec + bit depth + chroma, read off the bitstream). Capability
        // discovery is split in two here on purpose (§7.2.2): the catalog
        // (decode/profile_catalog.h) is hardware-free and standards-only, and only
        // this half knows what the machine enumerated. A refusal names its reason
        // (no-profile-on-this-driver / profile-not-supported-for-this-stream), so a
        // log tells "this machine cannot" from "this stream does not fit".
        bool ResolveProfile(const profile::Request& request,
            profile::Entry& out, std::string& error);

        // One line per decoder profile each device enumerated: its GUID, the catalog
        // row if this build knows it, and the driver's own NV12 answer at 1080p and
        // 4K asked with that GUID (N-17b), preceded by the codec -> device
        // assignment. Empty when the context is unavailable. This is the triage
        // view for a machine nothing decodes on: a profile the catalog does not
        // register shows up here by GUID instead of disappearing into "no hardware".
        std::string ProfileReport();

        // Byte accounting for the GPU half of INFO.gpu_peak_bytes and the
        // GPU texture budget (P1-4b). Surfaces, staging copies and decoder scratch
        // all go through here. These two counters are the *in flight* half: they
        // are added before a submission and released once its pixels are on the
        // CPU side, so Bytes() is 0 at rest.
        void AddBytes(uint64_t bytes);
        void ReleaseBytes(uint64_t bytes);
        uint64_t Bytes();
        uint64_t PeakBytes();

        // The *resident* half: objects the backend keeps in its pool between
        // decodes (decoder/heap pairs, NV12 surfaces, read-back and upload
        // buffers). Pooling is what removes the per-decode creation cost
        // (measured 13~19 ms of a tile, design §9), so these bytes stay accounted
        // while the objects sit in the pool and must be bounded by a budget.
        void AddResidentBytes(uint64_t bytes);
        void ReleaseResidentBytes(uint64_t bytes);
        uint64_t ResidentBytes();
        uint64_t PeakResidentBytes();
        // Peak of in flight + resident over the process lifetime: the honest
        // number for INFO.gpu_peak_bytes, since the pool is real GPU memory even
        // when nothing is being decoded.
        uint64_t PeakTotalBytes();

        // Bumped whenever the device is created or lost. A pool keyed on this
        // generation can tell that every object a dead device handed out is
        // unusable and must be dropped rather than reused.
        uint64_t Generation();

        // Pool effectiveness, for the tests and the probes: a hit means an object
        // was handed out again instead of being created.
        void NotePoolHit();
        void NotePoolMiss();
        uint64_t PoolHits();
        uint64_t PoolMisses();

        // The two resident books the pool is bounded by (P1-4b, design §7.2.4):
        // the decode working set (decoder pairs, surfaces, command pairs) and the
        // transfer buffers (read-back, upload). They are reported once by the pool
        // when it is built, so a log or a test can say what the running process was
        // actually allowed to keep instead of assuming the compiled-in default.
        void NotePoolBudget(uint64_t device_bytes, uint64_t staging_bytes);
        void PoolBudget(uint64_t& device_bytes, uint64_t& staging_bytes);

        // DXGI_ERROR_DEVICE_REMOVED / driver upgrade: the backend must stop
        // claiming work, fall back to the CPU, and rebuild on first use.
        bool Lost();
        void MarkLost();

        // A codec the hardware path has stopped claiming on this device. The CPU
        // path is already the retry target for a single failed submission, but a
        // driver that cannot serve a codec fails every block of it the same way,
        // so after kCodecFailureLimit consecutive failures the claim itself is
        // withdrawn: the source goes straight to the software decoder instead of
        // paying a doomed submission per tile, and INFO stops advertising
        // HARDWARE_DECODE for a codec nothing will decode. Missing is still not
        // failed (§7.1): a machine without a device never reaches this counter.
        bool Disabled(uint32_t codec);
        void NoteDecodeFailure(uint32_t codec, const std::string& reason);
        // One decoded picture: clears the failure streak, because the driver just
        // proved it serves this codec.
        void NoteDecodeSuccess(uint32_t codec);

        // Something the decode path noticed but must not treat as a failure:
        // today that is a driver that reports success and then hands back an
        // all-zero surface (measured on Intel HD Graphics 530 for HEVC). The
        // block is served — the pixels are just wrong — so the honest place for
        // it is INFO and the log, not hardware_fallbacks.
        void NoteWarning(const std::string& warning);
        std::string LastWarning();
        uint32_t WarningCount();

        // A block the hardware backend really decoded and handed back: counted
        // once, after the picture survived the display crop. The contract has no
        // per-decode INFO field, so this counter is how the tests and the probe
        // prove that the backend did work instead of merely claiming it. It stays
        // 0 on a build whose per-codec switches are off, which is the honest
        // answer for a machine that never submitted anything.
        void NoteDecode();
        uint64_t Decodes();

    private:
        GpuContext();
        ~GpuContext();
        State* state_;
    };

} // namespace imageloader

#endif // IMAGELOADER_GPU_CONTEXT_H
