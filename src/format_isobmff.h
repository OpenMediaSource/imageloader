#ifndef IMAGELOADER_FORMAT_ISOBMFF_H
#define IMAGELOADER_FORMAT_ISOBMFF_H

#include <memory>
#include <string>

#include "image_types.h"

namespace imageloader
{
    class BackendSet;
    class FileReader;

    // Parses an AVIF/HEIF still image. Grid cells are exposed as tiles of a
    // single virtual level; non-grid items keep the single-block contract used
    // by the raw HEVC adapter.
    IvpStatus CreateIsobmffAdapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error);
} // namespace imageloader

#endif // IMAGELOADER_FORMAT_ISOBMFF_H
