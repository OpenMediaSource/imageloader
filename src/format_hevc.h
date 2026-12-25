#ifndef IMAGELOADER_FORMAT_HEVC_H
#define IMAGELOADER_FORMAT_HEVC_H

#include <memory>
#include <string>

#include "backend_select.h"
#include "file_reader.h"
#include "image_types.h"

namespace imageloader
{
    // Bare HEVC (Annex B) elementary streams: one still, no random access, so
    // the whole stream is one opaquely compressed block decoded through the
    // pixel-yielding backend seam. Header probing uses the always-built SPS
    // parser and never decodes a picture.
    IvpStatus CreateHevcAdapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error);
} // namespace imageloader

#endif // IMAGELOADER_FORMAT_HEVC_H
