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
    // Decode is staged: this build owns the device, the profile and the per-block
    // capability query, and leaves the codec bitstream parsers (HEVC, AV1) to the
    // follow-up, which is why SupportsBytes/SupportsPixels still answer false for
    // every codec. Until then every block takes the CPU reference path.
    std::shared_ptr<IDecodeBackend> CreateD3d11Backend();
} // namespace imageloader

#endif // IMAGELOADER_DECODER_D3D11_H
