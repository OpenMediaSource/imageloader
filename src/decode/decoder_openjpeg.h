#ifndef IMAGELOADER_DECODER_OPENJPEG_H
#define IMAGELOADER_DECODER_OPENJPEG_H

#include <memory>

#include "decoder_backend.h"

namespace imageloader
{
    bool Jpeg2000SoftwareDecoderAvailable();

    // CPU reference path for JPEG 2000 (Part 1) tiles. Registered under
    // IVP_LOAD_BACKEND_CPU: a failure here is a bad codestream, not a hardware
    // fallback. HTJ2K is claimed by the OpenJPH backend instead.
    std::shared_ptr<IDecodeBackend> CreateOpenJpegBackend();
} // namespace imageloader

#endif // IMAGELOADER_DECODER_OPENJPEG_H
