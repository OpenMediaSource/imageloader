#ifndef IMAGELOADER_DECODER_OPENJPH_H
#define IMAGELOADER_DECODER_OPENJPH_H

#include <memory>

#include "decoder_backend.h"

namespace imageloader
{
    bool Htj2kSoftwareDecoderAvailable();

    // CPU path for JPEG 2000 Part 15 (HTJ2K). OpenJPH's public API decodes a
    // whole codestream at a chosen resolution reduction and offers no tile or
    // region selection, so a call here returns the entire (possibly reduced)
    // image and the adapter crops the requested tile out of it (§13.3).
    std::shared_ptr<IDecodeBackend> CreateOpenJphBackend();
} // namespace imageloader

#endif // IMAGELOADER_DECODER_OPENJPH_H
