#ifndef IMAGELOADER_FORMAT_JPEG2000_H
#define IMAGELOADER_FORMAT_JPEG2000_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "backend_select.h"
#include "file_reader.h"
#include "image_types.h"

namespace imageloader
{
    // One SOT-delimited tile-part: everything the decoder needs to locate is
    // "where does this tile's coded data start and how long is it". Packet
    // headers and code-block data are never interpreted here.
    struct Jpeg2000TilePart
    {
        uint64_t offset = 0; // absolute file offset of the SOT marker
        uint64_t size = 0;   // Psot bytes counted from the SOT marker
        uint32_t tile = 0;   // Isot
        uint32_t part = 0;   // TPsot
    };

    struct Jpeg2000Component
    {
        uint8_t bit_depth = 8;
        bool is_signed = false;
        uint8_t x_subsampling = 1;
        uint8_t y_subsampling = 1;
    };

    // A JPEG 2000 datastream held in another container's block (a TIFF tile, a
    // DICOM fragment): the payload may be a whole JP2/JPH file, while a decoder
    // can only be handed a codestream, so callers need where the codestream is.
    struct Jpeg2000Payload
    {
        uint64_t offset = 0; // codestream start inside the payload
        uint64_t size = 0;   // codestream bytes
        bool ht = false;     // SIZ Rsiz HT bit
        uint32_t width = 0;  // SIZ reference grid minus image origin
        uint32_t height = 0;
    };

    // Walks the boxes of an in-memory JP2/JPH payload (or accepts a bare
    // codestream) and reads only SIZ. No allocation, no pixel decode, so it is
    // safe to run on a tile payload before the backend is asked for pixels.
    IvpStatus LocateJpeg2000Payload(const uint8_t* data, size_t size,
        Jpeg2000Payload& out, std::string& error);

    // What PROBE can report without touching pixels: the tile grid, the DWT
    // depth and the component layout all live in SIZ/COD, so the level table is
    // derivable from the main header alone.
    struct Jpeg2000Header
    {
        bool boxed = false; // JP2 box container; false = raw codestream
        bool ht = false;    // SIZ Rsiz HT bit (JPEG 2000 Part 15)
        uint64_t codestream_offset = 0;
        uint64_t codestream_size = 0;
        // Absolute offset of the first SOT. The span before it is the main header
        // (SOC..SIZ..COD..QCD), which every single-tile decode has to resend.
        uint64_t first_tile_part_offset = 0;
        uint32_t rsiz = 0;
        // Reference grid as declared by SIZ; the per-level sizes are derived from
        // these by halving, so they are kept alongside the level 0 extent.
        uint32_t reference_x = 0;
        uint32_t reference_y = 0;
        uint32_t origin_x = 0;
        uint32_t origin_y = 0;
        uint32_t tile_origin_x = 0;
        uint32_t tile_origin_y = 0;
        uint32_t width = 0;  // reference grid minus image origin, level 0
        uint32_t height = 0;
        uint32_t tile_width = 0;
        uint32_t tile_height = 0;
        uint32_t tiles_x = 0;
        uint32_t tiles_y = 0;
        uint32_t resolution_count = 1; // COD decomposition levels + 1
        uint8_t progression = 0;
        uint8_t transform = 1; // 0 = 9/7 irreversible, 1 = 5/3 reversible
        uint8_t maximum_bit_depth = 8;
        std::vector<Jpeg2000Component> components;
        std::vector<Jpeg2000TilePart> tile_parts;
    };

    // Parses the JP2 boxes (when present), the SIZ/COD markers and the SOT index.
    // Reads marker headers only: a 12-byte SOT per tile-part, nothing from the
    // entropy-coded data, so a multi-gigabyte codestream costs O(tile-parts).
    IvpStatus ParseJpeg2000Header(const std::shared_ptr<FileReader>& file,
        Jpeg2000Header& out, std::string& error);

    // Each DWT resolution level becomes one contract level (footprint 2^r), which
    // is what lets a zoomed-out viewport decode only the low-resolution data
    // instead of downsampling a full-resolution tile set.
    IvpStatus CreateJpeg2000Adapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error);
} // namespace imageloader

#endif // IMAGELOADER_FORMAT_JPEG2000_H
