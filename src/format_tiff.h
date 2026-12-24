#ifndef IMAGELOADER_FORMAT_TIFF_H
#define IMAGELOADER_FORMAT_TIFF_H

#include <memory>
#include <string>

#include "file_reader.h"
#include "image_types.h"

namespace imageloader
{
    class BackendSet;

    // `backends` is not owned: the Source owns it and outlives the adapter.
    IvpStatus CreateTiffAdapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error);
} // namespace imageloader

#endif // IMAGELOADER_FORMAT_TIFF_H
