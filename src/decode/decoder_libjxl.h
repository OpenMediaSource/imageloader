#ifndef IMAGELOADER_DECODER_LIBJXL_H
#define IMAGELOADER_DECODER_LIBJXL_H

#include <memory>

#include "decoder_backend.h"

namespace imageloader
{
    bool JpegXlSoftwareDecoderAvailable();

    // CPU reference path for JPEG XL. JPEG XL has no tile grid, so a "block" is
    // the whole codestream and the backend yields the whole frame; it registers
    // as IVP_LOAD_BACKEND_CPU, where a failure is a bad codestream rather than a
    // hardware fallback (§7.1, §13.8).
    std::shared_ptr<IDecodeBackend> CreateLibJxlBackend();
} // namespace imageloader

#endif // IMAGELOADER_DECODER_LIBJXL_H
