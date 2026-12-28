#ifndef IMAGELOADER_GPU_CONTEXT_H
#define IMAGELOADER_GPU_CONTEXT_H

// Headless D3D11 device owned by the plugin process (§3.4: the plugin never
// borrows the host's graphics context). Everything the hardware decode backend
// needs to decide "can this machine decode this block" lives here, so a test can
// ask the question without creating a decoder, and INFO can report honest
// capability bits.
//
// JPEG is deliberately absent from the profile table: D3D11 Video has no JPEG
// decoder profile at all (the SDK header carries none and drivers do not invent
// them), so JPEG never leaves the CPU path.

#include <cstdint>
#include <string>

#include <guiddef.h>

// d3d11.h is deliberately not included here: it drags in rpcndr.h, whose
// `small` macro turns any local named `small` into `char` (the decode tests use
// one). The two types this header names are forward-declared instead, and only
// gpu_context.cpp and the D3D11 backend see the real declarations.
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11VideoDevice;
struct ID3D11VideoContext;
struct D3D11_VIDEO_DECODER_CONFIG;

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
        ID3D11Device* device = nullptr;
        ID3D11DeviceContext* context = nullptr;
        ID3D11VideoDevice* video = nullptr;
        ID3D11VideoContext* video_context = nullptr;
    };

    class GpuContext
    {
    public:
        // Opaque device state. Declared public only so the helpers in
        // gpu_context.cpp can name the type; no other file should touch it.
        struct State;

        // Process-wide: one device serves every source, because a D3D11 device is
        // expensive to create and each source would otherwise pay for its own.
        static GpuContext& Instance();

        GpuContext(const GpuContext&) = delete;
        GpuContext& operator=(const GpuContext&) = delete;

        // True once a hardware D3D11 device and its video interface exist. A
        // machine without a usable adapter (RDP session, no GPU, driver removed)
        // answers false and every caller must stay on the CPU path.
        bool Available();
        const GpuAdapterInfo& Adapter();
        std::string LastError();

        // IVP_LOAD_CODEC_* the driver exposes a decoder profile for. JPEG answers
        // false by construction; see the note at the top of this file.
        bool HasProfile(uint32_t codec);
        // Whether the driver accepts a decoder configuration for a block of this
        // geometry. This is the per-block decision §7.1 requires: a profile can
        // exist while a tile is too large for the driver's surfaces.
        bool AcceptsBlock(uint32_t codec, uint32_t width, uint32_t height);

        // The interfaces a decode needs. False when the context is unavailable or
        // lost, in which case the backend must stay on the CPU path.
        bool BindDevices(GpuDeviceHandles& out);

        // The decoder configuration the driver itself recommends for this
        // profile and geometry. Asking the driver instead of writing a constant
        // keeps ConfigBitstreamRaw and friends correct per codec and per vendor.
        bool DriverConfig(uint32_t codec, uint32_t width, uint32_t height,
            struct D3D11_VIDEO_DECODER_CONFIG& config);

        // The profile GUID the driver exposes for this codec, which the decoder
        // descriptor and the output views must carry.
        bool DecoderProfile(uint32_t codec, GUID& profile);

        // Byte accounting for the GPU half of INFO.gpu_peak_bytes and, later, the
        // GPU texture budget (P1-4b). Surfaces, staging copies and decoder scratch
        // all go through here.
        void AddBytes(uint64_t bytes);
        void ReleaseBytes(uint64_t bytes);
        uint64_t Bytes();
        uint64_t PeakBytes();

        // DXGI_ERROR_DEVICE_REMOVED / driver upgrade: the backend must stop
        // claiming work, fall back to the CPU, and rebuild on first use.
        bool Lost();
        void MarkLost();

        // Something the decode path noticed but must not treat as a failure:
        // today that is a driver that reports success and then hands back an
        // all-zero surface (measured on Intel HD Graphics 530 for HEVC). The
        // block is served — the pixels are just wrong — so the honest place for
        // it is INFO and the log, not hardware_fallbacks.
        void NoteWarning(const std::string& warning);
        std::string LastWarning();
        uint32_t WarningCount();

    private:
        GpuContext();
        ~GpuContext();
        State* state_;
    };

} // namespace imageloader

#endif // IMAGELOADER_GPU_CONTEXT_H
