#ifndef IMAGELOADER_DECODER_DAV1D_H
#define IMAGELOADER_DECODER_DAV1D_H

#include <memory>

#include "decoder_backend.h"

namespace imageloader
{
    bool Av1SoftwareDecoderAvailable();

    // CPU reference path for AV1 still images and grid cells. Registered under
    // IVP_LOAD_BACKEND_CPU: a failure here is a bad block, not a hardware
    // fallback.
    std::shared_ptr<IDecodeBackend> CreateDav1dBackend();
} // namespace imageloader

#endif // IMAGELOADER_DECODER_DAV1D_H
