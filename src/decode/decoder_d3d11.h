#ifndef IMAGELOADER_DECODER_D3D11_H
#define IMAGELOADER_DECODER_D3D11_H

#include <memory>

#include "decoder_backend.h"

namespace imageloader
{
    // Windows D3D11 Video backend (IVP_LOAD_BACKEND_HARDWARE). Registered only in
    // builds configured with IMAGELOADER_WITH_D3D11; on a machine whose driver
    // exposes no usable decoder profile it stays registered but unavailable, so
    // the set skips it without counting a fallback and INFO keeps saying CPU
    // (§7.1: a missing capability is not a hardware failure).
    //
    // The submission path is complete for HEVC and for AV1 Profile 0 (surfaces,
    // decoder, the D3D11 video buffers, NV12 -> RGBA BT.709 read-back, display
    // crop, device-loss handling, GPU byte accounting). Whether a codec is
    // *claimed* is a separate, per-codec build switch
    // (IMAGELOADER_D3D11_DECODE_HEVC / IMAGELOADER_D3D11_DECODE_AV1), both off
    // by default: on the machine this was developed on the driver accepted every
    // HEVC submission with S_OK and wrote a blank surface, so advertising it
    // would replace "CPU did it" with "hardware silently returned black"
    // (§7.2.2).
    std::shared_ptr<IDecodeBackend> CreateD3d11Backend();
} // namespace imageloader

#endif // IMAGELOADER_DECODER_D3D11_H
