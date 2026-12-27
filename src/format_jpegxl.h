#ifndef IMAGELOADER_FORMAT_JPEGXL_H
#define IMAGELOADER_FORMAT_JPEGXL_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "backend_select.h"
#include "file_reader.h"
#include "image_types.h"

namespace imageloader
{
    // Byte range of the codestream inside the file. A bare `.jxl` file and a
    // `jxlc` container each have exactly one; a `jxlp` container has one per
    // partial-codestream box, and their payloads concatenate (in index order)
    // into the single codestream the decoder expects.
    struct JxlCodestreamRange
    {
        uint64_t offset = 0;
        uint64_t size = 0;
    };

    struct JpegXlInfo
    {
        bool container = false;
        // `jxll` level box content (5 or 10), 0 when the box is absent.
        uint32_t level = 0;
        std::vector<JxlCodestreamRange> codestream;
        uint64_t codestream_bytes = 0;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    // Container and codestream-header probe (design §13.8): walks the boxes and
    // parses the SizeHeader only, so PROBE reports geometry without decoding a
    // single group. `head` is the bounded prefix the caller already read; the box
    // walk reads further headers from `file` when the container is long.
    IvpStatus ProbeJpegXl(FileReader& file, const uint8_t* head, size_t head_size,
        JpegXlInfo& out, std::string& error);

    // JPEG XL has no native tiling or pyramid: the whole codestream is one
    // opaquely compressed block, so every level covers the whole frame and there
    // is no random access. Two levels exist: level 0 at full resolution and level
    // 1 at the DC step (1/8), which the codestream already carries and which the
    // backend reaches without entropy-decoding the AC groups. Over-budget sources
    // surface as NEEDS_PRETILE on both.
    IvpStatus CreateJpegXlAdapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error);
} // namespace imageloader

#endif // IMAGELOADER_FORMAT_JPEGXL_H
