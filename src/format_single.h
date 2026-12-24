#ifndef IMAGELOADER_FORMAT_SINGLE_H
#define IMAGELOADER_FORMAT_SINGLE_H

#include <memory>
#include <string>

#include "file_reader.h"
#include "image_types.h"

namespace imageloader
{
    IvpStatus CreateSingleImageAdapter(std::shared_ptr<FileReader> file,
        uint32_t container, std::unique_ptr<FormatAdapter>& out,
        std::string& error);
} // namespace imageloader

#endif // IMAGELOADER_FORMAT_SINGLE_H
