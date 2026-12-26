#ifndef IMAGELOADER_FORMAT_DICOM_H
#define IMAGELOADER_FORMAT_DICOM_H

#include <memory>
#include <string>

#include "file_reader.h"
#include "image_types.h"

namespace imageloader
{
    class BackendSet;

    // DICOM Part 10 whole-slide imaging: one file carries one pyramid level, and
    // every frame of its Pixel Data covers one tile of the total pixel matrix, so
    // a frame is exactly the random-access unit the tile opcodes expect. Pyramid
    // levels of a real slide are separate files, which the contract's single-path
    // OPEN cannot express; this adapter therefore reports one level and lets the
    // host open the coarser level explicitly.
    //
    // `backends` is not owned: the Source owns it and outlives the adapter.
    IvpStatus CreateDicomAdapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error);
} // namespace imageloader

#endif // IMAGELOADER_FORMAT_DICOM_H
