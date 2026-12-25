#ifndef IMAGELOADER_DECODER_HEVC_CPU_H
#define IMAGELOADER_DECODER_HEVC_CPU_H

#include <memory>

#include "decoder_backend.h"

namespace imageloader
{
    // Whether this build carries a software HEVC decoder at all. False when the
    // libde265 submodule was missing at configure time or the option was turned
    // off, which is what makes the backend registrable-or-not rather than
    // per-block.
    bool HevcSoftwareDecoderAvailable();

    // CPU reference path for HEVC (§7.3): every machine can run it, so a block
    // never depends on a driver exposing a decoder profile. Registered under
    // IVP_LOAD_BACKEND_CPU so a failure here is a bad block, not a hardware
    // fallback (§7.1).
    std::shared_ptr<IDecodeBackend> CreateHevcCpuBackend();
} // namespace imageloader

#endif // IMAGELOADER_DECODER_HEVC_CPU_H
