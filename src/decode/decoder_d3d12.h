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
        // D3D12_VIDEO_DECODE_TIER of the HEVC answer; 0 when unsupported.
        uint32_t hevc_decode_tier = 0;
        std::string error;
    };

    // Probes the D3D12 video device for the codecs the plugin can eventually
    // hand it. Safe to call on a machine without a D3D12 device: every field
    // stays false and error says why.
    D3d12ProbeResult ProbeD3d12(uint32_t width, uint32_t height);

    // Windows D3D12 Video backend seam (IVP_LOAD_BACKEND_HARDWARE), the
    // enhancement tier behind the D3D11 baseline (§7.2). Registered only in
    // builds configured with IMAGELOADER_WITH_D3D12.
    //
    // What this build owns: the device, the video interface, the profile
    // enumeration and the per-block decode-support query. What it deliberately
    // does not own yet: the decode submission (decoder heap, command lists,
    // resource barriers, read-back) and therefore any capability claim.
    // SupportsPixels stays false for every codec, exactly like the D3D11
    // backend before its bitstream parsers landed, because claiming a codec
    // without a working submission turns every block into a counted hardware
    // failure and can silently return a blank picture (§7.1, §7.2.2).
    std::shared_ptr<IDecodeBackend> CreateD3d12Backend();
} // namespace imageloader

#endif // IMAGELOADER_DECODER_D3D12_H
