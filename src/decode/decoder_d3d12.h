#ifndef IMAGELOADER_DECODER_D3D12_H
#define IMAGELOADER_DECODER_D3D12_H

#include <cstdint>
#include <memory>
#include <string>

#include "decoder_backend.h"

namespace imageloader
{
    // What this machine's D3D12 video interface can decode, asked without
    // creating a decoder. The fields are plain integers so no D3D12 header
    // reaches a caller (d3d12video.h drags in the whole COM surface, and the
    // decode test includes this header).
    struct D3d12ProbeResult
    {
        bool device_available = false;
        std::string adapter_name;
        uint32_t vendor_id = 0;
        uint32_t device_id = 0;
        // Number of decoder profiles the driver enumerates at all.
        uint32_t profile_count = 0;
        bool hevc_main_profile = false;
        bool av1_profile0 = false;
        // D3D12_FEATURE_VIDEO_DECODE_SUPPORT answers for an NV12 picture of the
        // requested geometry, which is the per-block question §7.1 asks.
        bool hevc_decode_supported = false;
        bool av1_decode_supported = false;
        // D3D12_VIDEO_DECODE_TIER of each answer; 0 when unsupported.
        uint32_t hevc_decode_tier = 0;
        uint32_t av1_decode_tier = 0;
        // One line per enumerated profile with the driver's own answer per geometry
        // (GpuContext::ProfileReport): what this machine offers, including profiles
        // the catalog does not register, per device.
        std::string profile_report;
        // Which codec runs on which device (GpuContext::Assignment, N-17c):
        // "HEVC -> 0 <name> (pinned); AV1 -> 1 <name> (preferred)".
        std::string adapter_assignment;
        std::string error;
    };

    // Probes the D3D12 video device for the codecs the plugin can hand it. Safe
    // to call on a machine without a D3D12 device: every field stays false and
    // error says why.
    D3d12ProbeResult ProbeD3d12(uint32_t width, uint32_t height);

    // Windows D3D12 Video backend (IVP_LOAD_BACKEND_HARDWARE), the only hardware
    // decoder in this build (§7.2). Registered only in builds configured with
    // IMAGELOADER_WITH_D3D12.
    //
    // The submission is complete for HEVC and for AV1 Profile 0: decoder and
    // decoder heap, a video-decode command list, the picture parameters as a
    // D3D12_VIDEO_DECODE_ARGUMENT_TYPE_PICTURE_PARAMETERS frame argument, the
    // slice/tile table as SLICE_CONTROL, the bitstream in an upload buffer, an
    // NV12 output surface and a read-back through a copy. Whether a codec is
    // claimed still depends on its own switch (IMAGELOADER_D3D12_DECODE_HEVC /
    // _AV1, both off by default): a claim without a machine that really decodes
    // the picture turns every block into a counted hardware failure and can
    // silently return a blank image (§7.1, §7.2.2).
    std::shared_ptr<IDecodeBackend> CreateD3d12Backend();
} // namespace imageloader

#endif // IMAGELOADER_DECODER_D3D12_H
