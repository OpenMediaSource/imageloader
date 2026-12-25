#include "format_jpeg2000.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "imageloader/loader_contract.h"
#include "pixel_format.h"

namespace imageloader
{
    namespace
    {
        // Delimiter markers carry no segment length; every other marker does.
        constexpr uint8_t kMarkerSoc = 0x4f;
        constexpr uint8_t kMarkerSiz = 0x51;
        constexpr uint8_t kMarkerCod = 0x52;
        constexpr uint8_t kMarkerSot = 0x90;
        constexpr uint8_t kMarkerSod = 0x93;
        constexpr uint8_t kMarkerEoc = 0xd9;
        constexpr uint8_t kMarkerEph = 0x92;

        // Bounds. Every one of them is checked before an allocation or a read, so
        // a malformed codestream is rejected instead of steering the parser.
        constexpr uint64_t kMaxTilePartBytes = 256ull * 1024ull * 1024ull;
        constexpr uint32_t kMaxTileParts = 1u << 16;
        constexpr uint32_t kMaxTiles = 1u << 20;
        constexpr uint32_t kMaxComponents = 4;
        constexpr uint32_t kMaxResolutions = 33;
        constexpr uint32_t kMaxBoxes = 4096;
        constexpr uint32_t kMaxDimension = 1u << 30;
        constexpr uint32_t kMaxMarkerSegments = 4096;
        constexpr uint64_t kScanChunkBytes = 64ull * 1024ull;

        uint32_t Be16(const uint8_t* p)
        {
            return (static_cast<uint32_t>(p[0]) << 8) | p[1];
        }

        uint32_t Be32(const uint8_t* p)
        {
            return (static_cast<uint32_t>(p[0]) << 24) |
                (static_cast<uint32_t>(p[1]) << 16) |
                (static_cast<uint32_t>(p[2]) << 8) | p[3];
        }

        uint32_t CeilDiv32(uint64_t value, uint32_t divisor)
        {
            if (divisor == 0)
                return 0;
            const uint64_t result = (value + divisor - 1) / divisor;
            return result > 0xffffffffull ? 0xffffffffu
                                          : static_cast<uint32_t>(result);
        }

        bool MarkerCarriesLength(uint8_t marker)
        {
            return marker != kMarkerSoc && marker != kMarkerSod &&
                marker != kMarkerEoc && marker != kMarkerEph;
        }

        bool ReadAt(const std::shared_ptr<FileReader>& file, uint64_t offset,
            void* dst, size_t bytes, std::string& error)
        {
            if (offset > file->Size() || bytes > file->Size() - offset)
            {
                error = "JPEG 2000 marker extends past the end of the file";
                return false;
            }
            return file->ReadAt(offset, dst, bytes, error);
        }

        // Advanced template for the SIZ field layout. Kept separate from the
        // marker walk so the test can patch a single field and expect a specific
        // rejection instead of a generic "desync".
        bool ParseSiz(const std::vector<uint8_t>& payload, Jpeg2000Header& out,
            std::string& error)
        {
            // Payload after Lsiz: Rsiz(2), eight 4-byte grid fields (Xsiz..YTOsiz),
            // Csiz(2), then three bytes per component.
            if (payload.size() < 36)
            {
                error = "JPEG 2000 SIZ segment is truncated";
                return false;
            }
            out.rsiz = Be16(payload.data());
            out.ht = (out.rsiz & 0x4000u) != 0;
            out.reference_x = Be32(payload.data() + 2);
            out.reference_y = Be32(payload.data() + 6);
            out.origin_x = Be32(payload.data() + 10);
            out.origin_y = Be32(payload.data() + 14);
            out.tile_width = Be32(payload.data() + 18);
            out.tile_height = Be32(payload.data() + 22);
            out.tile_origin_x = Be32(payload.data() + 26);
            out.tile_origin_y = Be32(payload.data() + 30);
            const uint32_t components = Be16(payload.data() + 34);
            if (payload.size() < 36ull + 3ull * components)
            {
                error = "JPEG 2000 SIZ component table is truncated";
                return false;
            }
            if (components == 0 || components > kMaxComponents)
            {
                error = "JPEG 2000 image has an unsupported component count " +
                    std::to_string(components);
                return false;
            }
            if (out.tile_width == 0 || out.tile_height == 0)
            {
                error = "JPEG 2000 SIZ declares a zero-sized tile";
                return false;
            }
            if (out.reference_x <= out.origin_x || out.reference_y <= out.origin_y)
            {
                error = "JPEG 2000 SIZ reference grid is empty";
                return false;
            }
            if (out.tile_origin_x > out.reference_x ||
                out.tile_origin_y > out.reference_y)
            {
                error = "JPEG 2000 SIZ tile origin lies outside the reference grid";
                return false;
            }
            out.width = out.reference_x - out.origin_x;
            out.height = out.reference_y - out.origin_y;
            if (out.width > kMaxDimension || out.height > kMaxDimension)
            {
                error = "JPEG 2000 image dimensions exceed the supported limit";
                return false;
            }
            out.tiles_x = CeilDiv32(
                static_cast<uint64_t>(out.reference_x) - out.tile_origin_x,
                out.tile_width);
            out.tiles_y = CeilDiv32(
                static_cast<uint64_t>(out.reference_y) - out.tile_origin_y,
                out.tile_height);
            if (out.tiles_x == 0 || out.tiles_y == 0 ||
                out.tiles_x > kMaxTiles || out.tiles_y > kMaxTiles ||
                static_cast<uint64_t>(out.tiles_x) * out.tiles_y > kMaxTiles)
            {
                error = "JPEG 2000 tile grid exceeds the supported limit";
                return false;
            }

            out.components.clear();
            out.maximum_bit_depth = 1;
            for (uint32_t i = 0; i < components; ++i)
            {
                const uint8_t* entry = payload.data() + 36 + 3 * i;
                Jpeg2000Component component;
                component.is_signed = (entry[0] & 0x80u) != 0;
                component.bit_depth = static_cast<uint8_t>((entry[0] & 0x7fu) + 1);
                component.x_subsampling = entry[1];
                component.y_subsampling = entry[2];
                if (component.x_subsampling == 0 || component.y_subsampling == 0)
                {
                    error = "JPEG 2000 SIZ declares a zero component subsampling";
                    return false;
                }
                out.maximum_bit_depth =
                    std::max(out.maximum_bit_depth, component.bit_depth);
                out.components.push_back(component);
            }
            return true;
        }

        bool ParseCod(const std::vector<uint8_t>& payload, Jpeg2000Header& out,
            std::string& error)
        {
            if (payload.size() < 10)
            {
                error = "JPEG 2000 COD segment is truncated";
                return false;
            }
            out.progression = payload[1];
            const uint32_t decomposition = payload[5];
            if (decomposition + 1 > kMaxResolutions)
            {
                error = "JPEG 2000 COD declares too many resolution levels";
                return false;
            }
            out.resolution_count = decomposition + 1;
            out.transform = payload[9];
            if (out.transform > 1)
            {
                error = "JPEG 2000 COD declares an unknown wavelet transform";
                return false;
            }
            return true;
        }

        // `colr`: one byte of method, one of precedence, one of approximation, then
        // either a four-byte enumerated colour space (method 1) or an ICC profile
        // (method 2). Only the enumerated form can be acted on here: an ICC
        // profile would need a colour management module, so those files keep the
        // historical "assume RGB" reading instead of being refused.
        bool ParseColourBox(const std::shared_ptr<FileReader>& file,
            uint64_t payload, uint64_t size, Jpeg2000Header& out, std::string& error)
        {
            if (size < 3)
            {
                error = "JP2 colr box is truncated";
                return false;
            }
            uint8_t head[7] = {};
            const size_t want = static_cast<size_t>(std::min<uint64_t>(size, 7));
            if (!ReadAt(file, payload, head, want, error))
                return false;
            const uint8_t method = head[0];
            if (method == 2)
                return true; // ICC: no CMS, so leave the declaration unspecified.
            if (method != 1)
            {
                error = "JP2 colr box declares an unknown colour method";
                return false;
            }
            if (size < 7)
            {
                error = "JP2 colr box has no enumerated colour space";
                return false;
            }
            switch (Be32(head + 3))
            {
            case 16: // sRGB
                out.colour_space = kDecodeColourSrgb;
                break;
            case 17: // greyscale
                out.colour_space = kDecodeColourGrey;
                break;
            case 18: // sYCC
                out.colour_space = kDecodeColourSycc;
                break;
            default:
                // Applying a transform we do not know would be a silent colour
                // shift, which is exactly what this field exists to prevent.
                error = "JP2 colr box declares an unsupported colour space " +
                    std::to_string(Be32(head + 3));
                return false;
            }
            return true;
        }

        // `cdef`: one entry per channel, six bytes each (Cn, Typ, Asoc). Typ 1 is
        // opacity and Typ 2 is premultiplied opacity; the latter is refused
        // because undoing it needs a linear alpha this path does not produce.
        bool ParseChannelDefinitionBox(const std::shared_ptr<FileReader>& file,
            uint64_t payload, uint64_t size, Jpeg2000Header& out, std::string& error)
        {
            if (size < 2)
            {
                error = "JP2 cdef box is truncated";
                return false;
            }
            uint8_t count_bytes[2] = {};
            if (!ReadAt(file, payload, count_bytes, 2, error))
                return false;
            const uint32_t entries = Be16(count_bytes);
            if (entries > kMaxComponents * 2 ||
                size < 2 + static_cast<uint64_t>(entries) * 6)
            {
                error = "JP2 cdef box declares more channels than the codestream";
                return false;
            }
            if (entries == 0)
                return true;
            std::vector<uint8_t> table(static_cast<size_t>(entries) * 6, 0);
            if (!ReadAt(file, payload + 2, table.data(), table.size(), error))
                return false;
            for (uint32_t i = 0; i < entries; ++i)
            {
                const uint8_t* entry = table.data() + static_cast<size_t>(i) * 6;
                const uint32_t component = Be16(entry);
                const uint32_t type = Be16(entry + 2);
                if (component >= kMaxComponents)
                {
                    error = "JP2 cdef box references a component the codestream "
                        "does not have";
                    return false;
                }
                if (type == 2)
                {
                    error = "JP2 premultiplied alpha (cdef type 2) is not supported";
                    return false;
                }
                if (type == 1 && out.alpha_component == kNoAlphaComponent)
                    out.alpha_component = component;
            }
            return true;
        }

        // `pclr`: the colour table. NE entries of NPC channels, each channel with
        // its own declared bit depth, stored sample after sample as big-endian
        // values of that depth.
        bool ParsePaletteBox(const std::shared_ptr<FileReader>& file,
            uint64_t payload, uint64_t size, Jpeg2000Header& out, std::string& error)
        {
            if (size < 3)
            {
                error = "JP2 pclr box is truncated";
                return false;
            }
            uint8_t head[3] = {};
            if (!ReadAt(file, payload, head, 3, error))
                return false;
            const uint32_t entries = Be16(head);
            const uint32_t channels = head[2];
            if (entries == 0 || channels == 0 || channels > 3)
            {
                error = "JP2 pclr box declares an unsupported palette shape";
                return false;
            }
            const uint64_t table_end = 3 + channels;
            if (size < table_end)
            {
                error = "JP2 pclr box has no channel depths";
                return false;
            }
            uint8_t depths[3] = { 8, 8, 8 };
            if (!ReadAt(file, payload + 3, depths, channels, error))
                return false;
            uint64_t sample_bytes = 0;
            for (uint32_t c = 0; c < channels; ++c)
            {
                if (depths[c] == 0 || depths[c] > 16)
                {
                    error = "JP2 pclr box declares an unsupported channel depth";
                    return false;
                }
                sample_bytes += depths[c] > 8 ? 2u : 1u;
            }
            const uint64_t needed = entries * sample_bytes;
            if (size < table_end + needed)
            {
                error = "JP2 pclr box is shorter than the table it declares";
                return false;
            }
            std::vector<uint8_t> raw(static_cast<size_t>(needed), 0);
            if (!ReadAt(file, payload + table_end, raw.data(), raw.size(), error))
                return false;

            Jpeg2000Palette palette;
            palette.entries = entries;
            palette.channels = channels;
            for (uint32_t c = 0; c < channels; ++c)
                palette.depths[c] = depths[c];
            palette.values.reserve(static_cast<size_t>(entries) * channels);
            size_t cursor = 0;
            for (uint32_t entry = 0; entry < entries; ++entry)
            {
                for (uint32_t c = 0; c < channels; ++c)
                {
                    if (depths[c] > 8)
                    {
                        palette.values.push_back(static_cast<uint16_t>(
                            (raw[cursor] << 8) | raw[cursor + 1]));
                        cursor += 2;
                    }
                    else
                    {
                        palette.values.push_back(static_cast<uint16_t>(raw[cursor]));
                        ++cursor;
                    }
                }
            }
            out.palette = std::move(palette);
            return true;
        }

        // `cmap`: five bytes per channel (CMP, MTYP, PCOL, PIND). Only the
        // single-index form is acted on; a table fed by several components is
        // recorded as "no palette" so the samples stay as they are.
        bool ParseComponentMappingBox(const std::shared_ptr<FileReader>& file,
            uint64_t payload, uint64_t size, Jpeg2000Header& out, std::string& error)
        {
            const uint32_t entries = static_cast<uint32_t>(size / 5);
            if (entries == 0)
                return true;
            if (entries > kMaxComponents * 2)
            {
                error = "JP2 cmap box declares more channels than the codestream";
                return false;
            }
            std::vector<uint8_t> table(static_cast<size_t>(entries) * 5, 0);
            if (!ReadAt(file, payload, table.data(), table.size(), error))
                return false;
            bool first = true;
            uint32_t index_component = 0;
            for (uint32_t i = 0; i < entries; ++i)
            {
                const uint8_t* entry = table.data() + static_cast<size_t>(i) * 5;
                const uint32_t component = Be16(entry);
                const uint32_t mapping_type = entry[2];
                if (mapping_type != 1)
                    continue; // direct use of the component, not palette-driven
                if (!out.palette.Present())
                    return true; // no table to index; nothing to decide
                if (first)
                {
                    index_component = component;
                    first = false;
                }
                else if (component != index_component)
                {
                    return true; // spread over components: leave the samples alone
                }
            }
            if (!first)
            {
                out.palette_indexed = true;
                out.palette_index_component = index_component;
            }
            return true;
        }

        // The JP2 header boxes that matter live inside `jp2h`, so the top-level
        // walk descends one level. `colr` may also appear at the top level in
        // files written by tools that skip `jp2h`, which the same helper covers.
        bool ParseJp2HeaderBoxes(const std::shared_ptr<FileReader>& file,
            uint64_t begin, uint64_t end, Jpeg2000Header& out, std::string& error);

        bool ParseJp2ChildBoxes(const std::shared_ptr<FileReader>& file,
            uint64_t begin, uint64_t end, Jpeg2000Header& out, std::string& error)
        {
            uint64_t offset = begin;
            uint32_t boxes = 0;
            while (offset + 8 <= end)
            {
                if (++boxes > kMaxBoxes)
                {
                    error = "JP2 header has too many boxes";
                    return false;
                }
                uint8_t head[8] = {};
                if (!ReadAt(file, offset, head, 8, error))
                    return false;
                uint64_t length = Be32(head);
                uint64_t header_bytes = 8;
                if (length == 1)
                {
                    uint8_t extended[8] = {};
                    if (offset + 16 > end ||
                        !ReadAt(file, offset + 8, extended, 8, error))
                    {
                        error = "JP2 box declares an extended length outside its "
                            "container";
                        return false;
                    }
                    const uint64_t high = Be32(extended);
                    const uint64_t low = Be32(extended + 4);
                    if (high != 0 || low < 16)
                    {
                        error = "JP2 box declares an unsupported extended length";
                        return false;
                    }
                    length = low;
                    header_bytes = 16;
                }
                else if (length == 0)
                {
                    length = end - offset;
                }
                if (length < header_bytes || offset + length > end)
                {
                    error = "JP2 box length runs past the end of its container";
                    return false;
                }
                if (std::memcmp(head + 4, "jp2h", 4) == 0)
                {
                    if (!ParseJp2ChildBoxes(file, offset + header_bytes,
                            offset + length, out, error))
                        return false;
                }
                else if (std::memcmp(head + 4, "colr", 4) == 0)
                {
                    if (!ParseColourBox(file, offset + header_bytes,
                            length - header_bytes, out, error))
                        return false;
                }
                else if (std::memcmp(head + 4, "cdef", 4) == 0)
                {
                    if (!ParseChannelDefinitionBox(file, offset + header_bytes,
                            length - header_bytes, out, error))
                        return false;
                }
                else if (std::memcmp(head + 4, "pclr", 4) == 0)
                {
                    if (!ParsePaletteBox(file, offset + header_bytes,
                            length - header_bytes, out, error))
                        return false;
                }
                else if (std::memcmp(head + 4, "cmap", 4) == 0)
                {
                    if (!ParseComponentMappingBox(file, offset + header_bytes,
                            length - header_bytes, out, error))
                        return false;
                }
                offset += length;
            }
            return true;
        }

        bool ParseJp2HeaderBoxes(const std::shared_ptr<FileReader>& file,
            uint64_t begin, uint64_t end, Jpeg2000Header& out, std::string& error)
        {
            return ParseJp2ChildBoxes(file, begin, end, out, error);
        }

        // The same `colr` walk for a payload already in memory (a TIFF tile):
        // box lengths are validated, an ICC profile is ignored, and an
        // unrecognised enumerated space leaves the default in place because the
        // caller still has its own compression tag to fall back on.
        void ScanPayloadColour(const uint8_t* data, uint64_t begin, uint64_t end,
            uint32_t& colour_space)
        {
            uint64_t pos = begin;
            uint32_t boxes = 0;
            while (pos + 8 <= end && ++boxes <= kMaxBoxes)
            {
                const uint64_t lbox = Be32(data + pos);
                const uint8_t* type = data + pos + 4;
                uint64_t header = 8;
                uint64_t box_size = lbox;
                if (lbox == 1)
                {
                    if (pos + 16 > end)
                        return;
                    box_size = 0;
                    for (size_t i = 0; i < 8; ++i)
                        box_size = (box_size << 8) | data[pos + 8 + i];
                    header = 16;
                }
                else if (lbox == 0)
                {
                    box_size = end - pos;
                }
                if (box_size < header || box_size > end - pos)
                    return;
                if (std::memcmp(type, "jp2h", 4) == 0)
                {
                    ScanPayloadColour(data, pos + header, pos + box_size,
                        colour_space);
                }
                else if (std::memcmp(type, "colr", 4) == 0 &&
                    box_size - header >= 7 && data[pos + header] == 1)
                {
                    switch (Be32(data + pos + header + 3))
                    {
                    case 16:
                        colour_space = kDecodeColourSrgb;
                        break;
                    case 17:
                        colour_space = kDecodeColourGrey;
                        break;
                    case 18:
                        colour_space = kDecodeColourSycc;
                        break;
                    default:
                        break;
                    }
                }
                pos += box_size;
            }
        }

        // JP2 is a box tree: the top level carries `jp2c` (the codestream) and the
        // `jp2h` header, whose children declare the colour space and channel
        // meaning. Only those two levels matter here, and neither has its payload
        // read beyond a handful of header bytes.
        IvpStatus ParseJp2Boxes(const std::shared_ptr<FileReader>& file,
            Jpeg2000Header& out, std::string& error)
        {
            const uint64_t file_size = file->Size();
            uint64_t offset = 0;
            bool have_codestream = false;
            for (uint32_t boxes = 0; boxes < kMaxBoxes; ++boxes)
            {
                if (offset + 8 > file_size)
                    break;
                uint8_t head[16] = {};
                if (!ReadAt(file, offset, head, 8, error))
                    return IVP_STATUS_IO_ERROR;
                uint64_t length = Be32(head);
                const char* type = reinterpret_cast<const char*>(head + 4);
                uint64_t header_bytes = 8;
                if (length == 1)
                {
                    if (!ReadAt(file, offset + 8, head, 8, error))
                        return IVP_STATUS_IO_ERROR;
                    const uint64_t high = Be32(head);
                    const uint64_t low = Be32(head + 4);
                    if (high != 0 || low < 16)
                    {
                        error = "JP2 box declares an unsupported extended length";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    length = low;
                    header_bytes = 16;
                }
                else if (length == 0)
                {
                    length = file_size - offset;
                }
                if (length < 8 || offset + length > file_size)
                {
                    error = "JP2 box length runs past the end of the file";
                    return IVP_STATUS_PLUGIN_ERROR;
                }

                if (std::memcmp(type, "jp2c", 4) == 0)
                {
                    if (have_codestream)
                    {
                        error = "JP2 container has more than one codestream box";
                        return IVP_STATUS_UNSUPPORTED;
                    }
                    have_codestream = true;
                    out.codestream_offset = offset + header_bytes;
                    out.codestream_size = length - header_bytes;
                }
                else if (std::memcmp(type, "ftyp", 4) == 0 && length >= 12)
                {
                    // Brand list: major brand first, then compatible brands.
                    uint8_t brand[4] = {};
                    if (!ReadAt(file, offset + header_bytes, brand, 4, error))
                        return IVP_STATUS_IO_ERROR;
                    if (std::memcmp(brand, "jph ", 4) == 0)
                        out.ht = true;
                }
                else if (std::memcmp(type, "jp2h", 4) == 0)
                {
                    if (!ParseJp2HeaderBoxes(file, offset + header_bytes,
                            offset + length, out, error))
                        return IVP_STATUS_PLUGIN_ERROR;
                }
                else if (std::memcmp(type, "colr", 4) == 0)
                {
                    // Some writers put the colour box at the top level instead of
                    // inside jp2h; the same parser reads either placement.
                    if (!ParseColourBox(file, offset + header_bytes,
                            length - header_bytes, out, error))
                        return IVP_STATUS_PLUGIN_ERROR;
                }
                else if (std::memcmp(type, "cdef", 4) == 0)
                {
                    if (!ParseChannelDefinitionBox(file, offset + header_bytes,
                            length - header_bytes, out, error))
                        return IVP_STATUS_PLUGIN_ERROR;
                }
                offset += length;
            }
            if (!have_codestream || out.codestream_size < 4)
            {
                error = "JP2 container has no codestream box";
                return IVP_STATUS_UNSUPPORTED;
            }
            return IVP_STATUS_OK;
        }

        // Walks the main header up to the first SOT. Marker segments are skipped
        // by their declared length, so no packet data is ever parsed.
        IvpStatus ParseCodestreamHeader(const std::shared_ptr<FileReader>& file,
            Jpeg2000Header& out, uint64_t& first_sot, std::string& error)
        {
            const uint64_t end = out.codestream_offset + out.codestream_size;
            uint8_t head[2] = {};
            if (out.codestream_size < 4 ||
                !ReadAt(file, out.codestream_offset, head, 2, error))
                return IVP_STATUS_IO_ERROR;
            if (head[0] != 0xff || head[1] != kMarkerSoc)
            {
                error = "JPEG 2000 codestream does not start with SOC";
                return IVP_STATUS_UNSUPPORTED;
            }

            bool have_siz = false;
            uint64_t offset = out.codestream_offset + 2;
            for (uint32_t segments = 0; segments < kMaxMarkerSegments; ++segments)
            {
                if (offset + 2 > end)
                {
                    error = "JPEG 2000 codestream ended before its first tile-part";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (!ReadAt(file, offset, head, 2, error))
                    return IVP_STATUS_IO_ERROR;
                if (head[0] != 0xff)
                {
                    error = "JPEG 2000 codestream desynchronised in the main header";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                const uint8_t marker = head[1];
                if (marker == kMarkerSot)
                {
                    if (!have_siz)
                    {
                        error = "JPEG 2000 codestream has no SIZ before the first SOT";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    // The marker walk stops here, so handing the offset back keeps
                    // the tile index from having to re-scan the main header (whose
                    // segment payloads could contain FF90 by coincidence).
                    first_sot = offset;
                    return IVP_STATUS_OK;
                }
                if (marker == kMarkerEoc || marker == kMarkerSod)
                {
                    error = "JPEG 2000 codestream has no tile-part after its headers";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (!MarkerCarriesLength(marker))
                {
                    error = "unexpected delimiter marker in the JPEG 2000 main header";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                uint8_t length_bytes[2] = {};
                if (!ReadAt(file, offset + 2, length_bytes, 2, error))
                    return IVP_STATUS_IO_ERROR;
                const uint32_t segment = Be16(length_bytes);
                if (segment < 2 || offset + 2 + segment > end)
                {
                    error = "JPEG 2000 marker segment length runs past its codestream";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (marker == kMarkerSiz || marker == kMarkerCod)
                {
                    std::vector<uint8_t> payload;
                    if (!file->ReadVector(offset + 4, segment - 2, payload, error))
                        return IVP_STATUS_IO_ERROR;
                    if (marker == kMarkerSiz)
                    {
                        if (!ParseSiz(payload, out, error))
                            return IVP_STATUS_PLUGIN_ERROR;
                        have_siz = true;
                    }
                    else if (!ParseCod(payload, out, error))
                    {
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                }
                offset += 2 + segment;
            }
            error = "JPEG 2000 main header has too many marker segments";
            return IVP_STATUS_PLUGIN_ERROR;
        }

        // Finds the next SOT or EOC at or after `from`, for tile-parts whose Psot
        // is 0 (open length). Packet data cannot contain FF90/FFD9 because packet
        // headers are bit-stuffed after every 0xFF, so this scan is safe.
        bool ScanForTileBoundary(const std::shared_ptr<FileReader>& file,
            uint64_t from, uint64_t end, uint64_t& found, uint8_t& marker,
            std::string& error)
        {
            std::vector<uint8_t> chunk;
            uint64_t offset = from;
            while (offset + 1 < end)
            {
                const uint64_t want =
                    std::min<uint64_t>(kScanChunkBytes, end - offset);
                if (!file->ReadVector(offset, want, chunk, error))
                    return false;
                for (size_t i = 0; i + 1 < chunk.size(); ++i)
                {
                    if (chunk[i] != 0xff)
                        continue;
                    if (chunk[i + 1] != kMarkerSot &&
                        chunk[i + 1] != kMarkerEoc)
                        continue;
                    found = offset + i;
                    marker = chunk[i + 1];
                    return true;
                }
                // Step back one byte so a marker split across chunks is found.
                offset += want - 1;
            }
            return false;
        }

        IvpStatus BuildTileIndex(const std::shared_ptr<FileReader>& file,
            Jpeg2000Header& out, uint64_t first_sot, std::string& error)
        {
            const uint64_t end = out.codestream_offset + out.codestream_size;
            const uint64_t tiles =
                static_cast<uint64_t>(out.tiles_x) * out.tiles_y;
            uint64_t offset = first_sot;

            out.tile_parts.clear();
            while (out.tile_parts.size() < kMaxTileParts)
            {
                uint8_t sot[12] = {};
                if (offset + sizeof(sot) > end)
                {
                    error = "JPEG 2000 SOT header runs past the codestream";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (!ReadAt(file, offset, sot, sizeof(sot), error))
                    return IVP_STATUS_IO_ERROR;
                if (sot[0] != 0xff || sot[1] != kMarkerSot)
                {
                    error = "JPEG 2000 tile-part index desynchronised";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                const uint32_t lsot = Be16(sot + 2);
                if (lsot != 10)
                {
                    error = "JPEG 2000 SOT segment has an unexpected length";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                Jpeg2000TilePart part;
                part.offset = offset;
                part.tile = Be16(sot + 4);
                part.part = sot[10];
                const uint32_t psot = Be32(sot + 6);
                if (part.tile >= tiles)
                {
                    error = "JPEG 2000 SOT names a tile outside the grid";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (psot == 0)
                {
                    uint64_t boundary = 0;
                    uint8_t marker = 0;
                    if (!ScanForTileBoundary(file, offset + 2, end, boundary,
                            marker, error))
                    {
                        error = "JPEG 2000 tile-part has no terminating marker";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    part.size = boundary - offset;
                }
                else
                {
                    part.size = psot;
                }
                if (part.size < 14 || part.size > kMaxTilePartBytes ||
                    offset + part.size > end)
                {
                    error = "JPEG 2000 tile-part length runs past the codestream";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                out.tile_parts.push_back(part);
                offset += part.size;

                if (offset + 2 > end)
                {
                    error = "JPEG 2000 codestream ended without EOC";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (!ReadAt(file, offset, sot, 2, error))
                    return IVP_STATUS_IO_ERROR;
                if (sot[1] == kMarkerEoc)
                    return IVP_STATUS_OK;
                if (sot[1] != kMarkerSot)
                {
                    error = "JPEG 2000 codestream has trailing data after a tile-part";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
            }
            error = "JPEG 2000 codestream has too many tile-parts";
            return IVP_STATUS_PLUGIN_ERROR;
        }

        // Maps one DWT resolution level to a contract level. Level r is the image
        // sampled at 1/2^r in both axes, which is exactly the subset of packets
        // whose resolution index is <= r, so decoding it never needs full-res data.
        bool BuildLevel(const Jpeg2000Header& header, uint32_t level_index,
            LevelInfo& out)
        {
            const uint32_t scale =
                level_index < 31 ? (1u << level_index) : (1u << 31);
            const uint32_t x0 = CeilDiv32(header.origin_x, scale);
            const uint32_t x1 = CeilDiv32(header.reference_x, scale);
            const uint32_t y0 = CeilDiv32(header.origin_y, scale);
            const uint32_t y1 = CeilDiv32(header.reference_y, scale);
            if (x1 <= x0 || y1 <= y0)
                return false;
            const uint32_t width = x1 - x0;
            const uint32_t height = y1 - y0;

            const uint64_t tile_end_x =
                static_cast<uint64_t>(header.tile_origin_x) + header.tile_width;
            const uint64_t tile_end_y =
                static_cast<uint64_t>(header.tile_origin_y) + header.tile_height;
            const uint32_t tx0 = CeilDiv32(header.tile_origin_x, scale);
            const uint32_t tx1 = CeilDiv32(tile_end_x, scale);
            const uint32_t ty0 = CeilDiv32(header.tile_origin_y, scale);
            const uint32_t ty1 = CeilDiv32(tile_end_y, scale);
            uint32_t tile_width = tx1 > tx0 ? tx1 - tx0 : 1;
            uint32_t tile_height = ty1 > ty0 ? ty1 - ty0 : 1;
            tile_width = std::min(tile_width, width);
            tile_height = std::min(tile_height, height);

            out = LevelInfo{};
            out.width = width;
            out.height = height;
            out.tile_width = tile_width;
            out.tile_height = tile_height;
            out.tiles_x = CeilDiv32(width, tile_width);
            out.tiles_y = CeilDiv32(height, tile_height);
            out.format = header.maximum_bit_depth > 8 ? IVP_FORMAT_RGBA16
                                                      : IVP_FORMAT_RGBA8;
            out.compression =
                header.ht ? IVP_LOAD_CODEC_HTJ2K : IVP_LOAD_CODEC_JPEG2000;
            out.codec_profile = header.rsiz;
            out.flags = 0;
            if (header.resolution_count > 1)
                out.flags |= IVP_LOAD_LEVEL_RESOLUTION_LEVELS;
            if (static_cast<uint64_t>(header.tiles_x) * header.tiles_y == 1)
                out.flags |= IVP_LOAD_LEVEL_NO_RANDOM_ACCESS;
            return true;
        }

        class Jpeg2000Adapter : public FormatAdapter
        {
        public:
            Jpeg2000Adapter(std::shared_ptr<FileReader> file, BackendSet* backends,
                Jpeg2000Header header, std::vector<LevelInfo> levels)
                : file_(std::move(file)), backends_(backends),
                  header_(std::move(header)), levels_(std::move(levels))
            {
            }

            uint32_t Container() const override
            {
                return IVP_LOAD_CONTAINER_JPEG2000;
            }
            uint32_t SourceFlags() const override
            {
                uint32_t flags = 0;
                if (levels_.size() > 1)
                    flags |= IVP_LOAD_SOURCE_NATIVE_PYRAMID |
                        IVP_LOAD_SOURCE_PREVIEW_AVAILABLE;
                if (static_cast<uint64_t>(header_.tiles_x) * header_.tiles_y == 1)
                    flags |= IVP_LOAD_SOURCE_SINGLE_BLOCK |
                        IVP_LOAD_SOURCE_NO_RANDOM_ACCESS;
                return flags;
            }
            const char* FormatName() const override
            {
                return header_.ht ? "HTJ2K" : "JPEG2000";
            }
            uint32_t LevelCount() const override
            {
                return static_cast<uint32_t>(levels_.size());
            }
            const LevelInfo& Level(uint32_t index) const override
            {
                return levels_[index];
            }
            bool IsSingleBlock() const override
            {
                return static_cast<uint64_t>(header_.tiles_x) * header_.tiles_y == 1;
            }
            uint32_t PlaneCount(uint32_t level) const override
            {
                (void)level;
                return 1;
            }
            bool EnsureTileIndex(uint32_t level, std::string& error) override
            {
                if (level >= levels_.size())
                {
                    error = "level index out of range";
                    return false;
                }
                // The SOT index is codestream-global and built once at OPEN.
                if (header_.tile_parts.empty())
                {
                    error = "JPEG 2000 codestream has no tile-part index";
                    return false;
                }
                return true;
            }
            bool GetTileLocation(uint32_t level, uint32_t plane, uint32_t tx,
                uint32_t ty, TileLocation& out, std::string& error) override;
            IvpStatus DecodeTile(uint32_t level, uint32_t tx, uint32_t ty,
                uint32_t format, uint64_t max_pixels, DecodedTile& out,
                std::string& error) override;
            IvpStatus DecodeRegion(uint32_t level, uint32_t tx, uint32_t ty,
                uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                uint32_t format, uint64_t max_pixels, DecodedTile& out,
                std::string& error) override;
            uint64_t FileSize() const override { return file_->Size(); }

        private:
            // Whole reduced image kept for the last level that was decoded whole.
            // OpenJPH cannot decode a single tile, so one decode serves every tile
            // of that level and a level change replaces it (§13.3).
            struct HtLevelImage
            {
                uint32_t level = 0;
                uint32_t width = 0;
                uint32_t height = 0;
                uint32_t format = IVP_FORMAT_UNKNOWN;
                uint32_t stride = 0;
                std::vector<uint8_t> pixels;
                uint64_t source_bytes = 0;
                uint64_t decode_us = 0;
            };

            IvpStatus DecodeLevelImage(uint32_t level, uint32_t target,
                uint64_t max_pixels, std::shared_ptr<const HtLevelImage>& out,
                std::string& error);

            // One tile, optionally cropped to a window inside it. `area_width` or
            // `area_height` of zero means the whole tile.
            IvpStatus DecodeWindow(uint32_t level, uint32_t tx, uint32_t ty,
                uint32_t area_x, uint32_t area_y, uint32_t area_width,
                uint32_t area_height, uint32_t format, uint64_t max_pixels,
                DecodedTile& out, std::string& error);

            // Declared extent of one tile at a level, clamped by the right and
            // bottom edges of the image.
            bool TileExtent(uint32_t level, uint32_t tx, uint32_t ty,
                uint32_t& width, uint32_t& height, std::string& error) const;

            uint32_t TileIndex(uint32_t level, uint32_t tx, uint32_t ty) const
            {
                (void)level;
                // Isot is defined on the level 0 tile grid. Coarse resolution
                // levels only shrink the per-level tile extent, so tile (tx,ty)
                // still names the same tile of the codestream.
                return ty * header_.tiles_x + tx;
            }

            // File span of every tile-part of `tile`, merged into one range.
            // The adapter refuses non-contiguous parts because a single-tile
            // decode needs them back to back.
            bool TileSpan(uint32_t tile, uint64_t& begin, uint64_t& end,
                std::string& error) const
            {
                uint32_t parts = 0;
                for (const Jpeg2000TilePart& part : header_.tile_parts)
                {
                    if (part.tile != tile)
                        continue;
                    if (parts == 0)
                    {
                        begin = part.offset;
                        end = part.offset + part.size;
                    }
                    else if (part.offset == end)
                    {
                        end += part.size;
                    }
                    else
                    {
                        error = "JPEG 2000 tile " + std::to_string(tile) +
                            " has non-contiguous tile-parts";
                        return false;
                    }
                    ++parts;
                }
                if (parts == 0)
                {
                    error = "JPEG 2000 tile " + std::to_string(tile) +
                        " has no tile-part in the codestream";
                    return false;
                }
                return true;
            }

            std::shared_ptr<FileReader> file_;
            BackendSet* backends_ = nullptr;
            Jpeg2000Header header_;
            std::vector<LevelInfo> levels_;
            std::mutex ht_mutex_;
            std::shared_ptr<const HtLevelImage> ht_image_;
        };

        bool Jpeg2000Adapter::GetTileLocation(uint32_t level, uint32_t plane,
            uint32_t tx, uint32_t ty, TileLocation& out, std::string& error)
        {
            (void)plane;
            if (level >= levels_.size())
            {
                error = "level index out of range";
                return false;
            }
            const LevelInfo& info = levels_[level];
            if (tx >= info.tiles_x || ty >= info.tiles_y)
            {
                error = "tile coordinates are outside the JPEG 2000 tile grid";
                return false;
            }
            if (tx >= header_.tiles_x || ty >= header_.tiles_y)
            {
                error = "tile coordinates are outside the codestream tile grid";
                return false;
            }
            const uint32_t tile = TileIndex(level, tx, ty);
            uint64_t begin = 0;
            uint64_t end = 0;
            if (!TileSpan(tile, begin, end, error))
                return false;
            if (begin < header_.first_tile_part_offset || end > begin + kMaxTileBytes)
            {
                error = "JPEG 2000 tile span is outside the codestream";
                return false;
            }
            out.offset = begin;
            out.size = end - begin;
            return true;
        }

        IvpStatus Jpeg2000Adapter::DecodeLevelImage(uint32_t level,
            uint32_t target, uint64_t max_pixels,
            std::shared_ptr<const HtLevelImage>& out, std::string& error)
        {
            const LevelInfo& info = levels_[level];
            const uint64_t limit = max_pixels != 0 ? max_pixels
                                                   : kDefaultMaxTilePixels;
            // A whole reduced image is held here, so the budget is the level, not
            // the tile. Callers that cannot afford it must ask for a coarser
            // level (or a pretiled source) instead of getting a silent full decode.
            if (static_cast<uint64_t>(info.width) * info.height > limit)
            {
                error = "this level has to be decoded whole (" +
                    std::to_string(info.width) + "x" +
                    std::to_string(info.height) + ") but that exceeds the pixel "
                    "budget; request a coarser level or a pretiled source";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            {
                std::lock_guard<std::mutex> lock(ht_mutex_);
                if (ht_image_ != nullptr && ht_image_->level == level &&
                    ht_image_->format == target)
                {
                    out = ht_image_;
                    return IVP_STATUS_OK;
                }
            }

            // Nothing of this level is cached yet: read the codestream once and let
            // OpenJPH reconstruct the reduced image of this resolution level.
            if (header_.codestream_size == 0 ||
                header_.codestream_size > kMaxSingleImageBytes)
            {
                error = "codestream exceeds the single-image byte budget";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            std::vector<uint8_t> bytes;
            if (!file_->ReadVector(header_.codestream_offset,
                    header_.codestream_size, bytes, error))
                return IVP_STATUS_IO_ERROR;

            DecodeBlockRequest request;
            request.codec = info.compression;
            request.data = bytes.data();
            request.size = bytes.size();
            request.width = info.width;
            request.height = info.height;
            request.target_format = target;
            request.resolution_reduction = level;
            request.colour_space = header_.colour_space;
            request.alpha_component = header_.alpha_component;
            if (info.compression != IVP_LOAD_CODEC_HTJ2K)
            {
                // OpenJPH always decodes the whole codestream; OpenJPEG is asked
                // for every tile for the same reason: at this point a single tile
                // can be smaller than one sample.
                request.tile_index = kWholeImageTile;
            }
            DecodedTile decoded;
            const IvpStatus status =
                backends_->DecodePixels(request, decoded, error);
            if (status != IVP_STATUS_OK)
                return status;
            if (decoded.width != info.width || decoded.height != info.height)
            {
                error = "level " + std::to_string(level) +
                    " decoded to " + std::to_string(decoded.width) + "x" +
                    std::to_string(decoded.height) + ", declared " +
                    std::to_string(info.width) + "x" +
                    std::to_string(info.height);
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (decoded.format != target)
            {
                error = "backend returned an unexpected pixel format for the level";
                return IVP_STATUS_PLUGIN_ERROR;
            }

            auto image = std::make_shared<HtLevelImage>();
            image->level = level;
            image->width = decoded.width;
            image->height = decoded.height;
            image->format = decoded.format;
            image->stride = decoded.stride;
            image->pixels = std::move(decoded.pixels);
            image->source_bytes = decoded.source_bytes;
            image->decode_us = decoded.decode_us;
            {
                std::lock_guard<std::mutex> lock(ht_mutex_);
                ht_image_ = image;
            }
            out = std::move(image);
            return IVP_STATUS_OK;
        }

        bool Jpeg2000Adapter::TileExtent(uint32_t level, uint32_t tx, uint32_t ty,
            uint32_t& width, uint32_t& height, std::string& error) const
        {
            if (level >= levels_.size())
            {
                error = "level index out of range";
                return false;
            }
            const LevelInfo& info = levels_[level];
            if (tx >= info.tiles_x || ty >= info.tiles_y)
            {
                error = "tile coordinates are outside the JPEG 2000 tile grid";
                return false;
            }
            // Edge tiles are narrower than the nominal tile; everything else must
            // come back at exactly the declared size, or the packet index and the
            // codestream disagree.
            const bool edge_x =
                static_cast<uint64_t>(tx + 1) * info.tile_width > info.width;
            const bool edge_y =
                static_cast<uint64_t>(ty + 1) * info.tile_height > info.height;
            width = edge_x ? info.width - tx * info.tile_width : info.tile_width;
            height = edge_y ? info.height - ty * info.tile_height
                            : info.tile_height;
            return true;
        }

        IvpStatus Jpeg2000Adapter::DecodeRegion(uint32_t level, uint32_t tx,
            uint32_t ty, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
            uint32_t format, uint64_t max_pixels, DecodedTile& out,
            std::string& error)
        {
            uint32_t tile_w = 0;
            uint32_t tile_h = 0;
            if (!TileExtent(level, tx, ty, tile_w, tile_h, error))
                return IVP_STATUS_INVALID_ARGUMENT;
            if (width == 0 || height == 0 || x + width > tile_w ||
                y + height > tile_h)
            {
                error = "JPEG 2000 region is outside the tile it names";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            return DecodeWindow(level, tx, ty, x, y, width, height, format,
                max_pixels, out, error);
        }

        IvpStatus Jpeg2000Adapter::DecodeTile(uint32_t level, uint32_t tx,
            uint32_t ty, uint32_t format, uint64_t max_pixels, DecodedTile& out,
            std::string& error)
        {
            return DecodeWindow(level, tx, ty, 0, 0, 0, 0, format, max_pixels, out,
                error);
        }

        IvpStatus Jpeg2000Adapter::DecodeWindow(uint32_t level, uint32_t tx,
            uint32_t ty, uint32_t area_x, uint32_t area_y, uint32_t area_width,
            uint32_t area_height, uint32_t format, uint64_t max_pixels,
            DecodedTile& out, std::string& error)
        {
            if (level >= levels_.size())
            {
                error = "level index out of range";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const LevelInfo& info = levels_[level];
            uint32_t want_w = 0;
            uint32_t want_h = 0;
            if (!TileExtent(level, tx, ty, want_w, want_h, error))
                return IVP_STATUS_INVALID_ARGUMENT;
            const uint64_t limit = max_pixels != 0 ? max_pixels
                                                   : kDefaultMaxTilePixels;
            if (static_cast<uint64_t>(info.tile_width) * info.tile_height > limit)
            {
                error = "JPEG 2000 tile exceeds the decode pixel budget";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            const uint32_t target = format == IVP_FORMAT_UNKNOWN ? info.format
                                                                 : format;
            if (!IsSupportedOutputFormat(target))
            {
                error = "requested output format is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (backends_ == nullptr ||
                !backends_->CanDecodePixels(info.compression))
            {
                error = "JPEG 2000 decoding backend is not built in this "
                    "configuration";
                return IVP_STATUS_UNSUPPORTED;
            }

            // The window this call has to deliver: the whole tile, or the crop.
            const uint32_t out_x = area_width != 0 && area_height != 0 ? area_x : 0;
            const uint32_t out_y = area_width != 0 && area_height != 0 ? area_y : 0;
            const uint32_t out_w = area_width != 0 && area_height != 0 ? area_width
                                                                      : want_w;
            const uint32_t out_h = area_height != 0 && area_height != 0 ? area_height
                                                                       : want_h;

            if (info.compression == IVP_LOAD_CODEC_HTJ2K || want_w < 2 ||
                want_h < 2)
            {
                // OpenJPH decodes a whole codestream and cannot be told which tile
                // to produce, so the adapter decodes the reduced image of this
                // level once (cached) and crops the tile out of it (§13.3). The
                // coarsest levels of a tiled codestream need the same treatment:
                // there a tile shrinks below one sample and cannot be isolated.
                std::shared_ptr<const HtLevelImage> image;
                const IvpStatus status =
                    DecodeLevelImage(level, target, limit, image, error);
                if (status != IVP_STATUS_OK)
                    return status;
                const uint64_t x0 = static_cast<uint64_t>(tx) * info.tile_width +
                    out_x;
                const uint64_t y0 = static_cast<uint64_t>(ty) * info.tile_height +
                    out_y;
                if (x0 + out_w > image->width || y0 + out_h > image->height)
                {
                    error = "level image is smaller than the declared tile "
                        "grid";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                const uint32_t bytes_per_pixel = FormatBytesPerPixel(target);
                out.width = out_w;
                out.height = out_h;
                out.format = target;
                out.stride = out_w * bytes_per_pixel;
                out.pixels.assign(static_cast<size_t>(out.stride) * out_h, 0);
                for (uint32_t row = 0; row < out_h; ++row)
                {
                    const uint8_t* source = image->pixels.data() +
                        static_cast<size_t>(y0 + row) * image->stride +
                        static_cast<size_t>(x0) * bytes_per_pixel;
                    std::memcpy(out.pixels.data() +
                            static_cast<size_t>(row) * out.stride,
                        source, static_cast<size_t>(out.stride));
                }
                out.source_bytes = image->source_bytes;
                out.decode_us = image->decode_us;
                return IVP_STATUS_OK;
            }

            uint64_t begin = 0;
            uint64_t end = 0;
            const uint32_t tile = TileIndex(level, tx, ty);
            if (!TileSpan(tile, begin, end, error))
                return IVP_STATUS_PLUGIN_ERROR;
            const uint64_t header_bytes =
                header_.first_tile_part_offset - header_.codestream_offset;
            const uint64_t payload_bytes = end - begin;
            if (header_bytes + payload_bytes + 2 > kMaxTileBytes)
            {
                error = "JPEG 2000 tile exceeds the per-block byte budget";
                return IVP_STATUS_OUT_OF_MEMORY;
            }

            // A single tile is decoded by handing the backend a codestream made of
            // the original main header plus just this tile's SOT parts and an EOC.
            // That keeps the declared geometry and quantisation tables intact while
            // making the decoder produce one tile instead of the whole image.
            std::vector<uint8_t> bytes;
            bytes.resize(static_cast<size_t>(header_bytes + payload_bytes + 2));
            if (!file_->ReadAt(header_.codestream_offset, bytes.data(),
                    static_cast<size_t>(header_bytes), error))
                return IVP_STATUS_IO_ERROR;
            if (!file_->ReadAt(begin, bytes.data() + header_bytes,
                    static_cast<size_t>(payload_bytes), error))
                return IVP_STATUS_IO_ERROR;
            bytes[bytes.size() - 2] = 0xff;
            bytes[bytes.size() - 1] = 0xd9; // EOC

            DecodeBlockRequest request;
            request.codec = info.compression;
            request.data = bytes.data();
            request.size = bytes.size();
            request.width = info.tile_width;
            request.height = info.tile_height;
            request.target_format = target;
            request.resolution_reduction = level;
            request.tile_index = tile;
            request.colour_space = header_.colour_space;
            request.alpha_component = header_.alpha_component;
            request.area_x = static_cast<uint32_t>(
                static_cast<uint64_t>(tx) * header_.tile_width) + out_x;
            request.area_y = static_cast<uint32_t>(
                static_cast<uint64_t>(ty) * header_.tile_height) + out_y;
            request.area_width = out_w == want_w && out_h == want_h ? 0 : out_w;
            request.area_height = out_w == want_w && out_h == want_h ? 0 : out_h;
            request.palette = header_.palette_indexed && header_.palette.Present()
                ? &header_.palette
                : nullptr;
            DecodedTile decoded;
            const IvpStatus status =
                backends_->DecodePixels(request, decoded, error);
            if (status != IVP_STATUS_OK)
                return status;
            if (decoded.format != target)
            {
                error = "JPEG 2000 backend returned an unexpected pixel format";
                return IVP_STATUS_PLUGIN_ERROR;
            }

            if (decoded.width == out_w && decoded.height == out_h)
            {
                out = std::move(decoded);
                out.source_bytes = bytes.size();
                return IVP_STATUS_OK;
            }

            // The backend may return the whole tile even when a window was asked
            // for: cropping it here keeps the result right, at the cost of the
            // work the window was meant to save.
            if (decoded.width == want_w && decoded.height == want_h)
            {
                const uint32_t bytes_per_pixel = FormatBytesPerPixel(target);
                DecodedTile cropped;
                cropped.width = out_w;
                cropped.height = out_h;
                cropped.format = target;
                cropped.stride = out_w * bytes_per_pixel;
                cropped.pixels.assign(static_cast<size_t>(cropped.stride) * out_h,
                    0);
                for (uint32_t row = 0; row < out_h; ++row)
                {
                    const uint8_t* source = decoded.pixels.data() +
                        static_cast<size_t>(out_y + row) * decoded.stride +
                        static_cast<size_t>(out_x) * bytes_per_pixel;
                    std::memcpy(cropped.pixels.data() +
                            static_cast<size_t>(row) * cropped.stride,
                        source, static_cast<size_t>(cropped.stride));
                }
                cropped.source_bytes = bytes.size();
                cropped.decode_us = decoded.decode_us;
                out = std::move(cropped);
                return IVP_STATUS_OK;
            }

            error = "JPEG 2000 tile decoded to " +
                std::to_string(decoded.width) + "x" +
                std::to_string(decoded.height) + ", declared " +
                std::to_string(want_w) + "x" + std::to_string(want_h);
            return IVP_STATUS_PLUGIN_ERROR;
        }
    } // namespace

    bool Jpeg2000PaletteLookup(const Jpeg2000Palette& palette, uint32_t index,
        uint16_t rgba[4])
    {
        if (!palette.Present() || index >= palette.entries)
            return false;
        const size_t base = static_cast<size_t>(index) * palette.channels;
        for (uint32_t channel = 0; channel < 4; ++channel)
            rgba[channel] = 0xffffu;
        for (uint32_t channel = 0; channel < palette.channels; ++channel)
        {
            const uint32_t depth = palette.depths[channel];
            const uint32_t value = palette.values[base + channel];
            if (depth >= 16)
            {
                rgba[channel] = static_cast<uint16_t>(value);
                continue;
            }
            const uint64_t maximum = (1ull << depth) - 1ull;
            rgba[channel] = static_cast<uint16_t>(
                static_cast<uint64_t>(value) * 0xffffull / maximum);
        }
        if (palette.channels == 1)
        {
            // A one-channel table describes greys, not a red ramp.
            rgba[1] = rgba[0];
            rgba[2] = rgba[0];
        }
        return true;
    }

    IvpStatus LocateJpeg2000Payload(const uint8_t* data, size_t size,
        Jpeg2000Payload& out, std::string& error)
    {
        out = Jpeg2000Payload{};
        if (data == nullptr || size < 8)
        {
            error = "JPEG 2000 payload is too small to hold a codestream header";
            return IVP_STATUS_PLUGIN_ERROR;
        }

        uint64_t offset = 0;
        uint64_t length = 0;
        if (data[0] == 0xff && data[1] == kMarkerSoc)
        {
            offset = 0;
            length = size;
        }
        else
        {
            // Boxed payload: skip every box by its own length and stop at jp2c.
            // Only the lengths are trusted, and each one is checked against what
            // is left, so a corrupt box cannot steer the walk past the payload.
            ScanPayloadColour(data, 0, size, out.colour_space);
            uint64_t pos = 0;
            uint32_t boxes = 0;
            bool found = false;
            while (pos + 8 <= size)
            {
                if (++boxes > kMaxBoxes)
                {
                    error = "JPEG 2000 payload has too many boxes";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                const uint64_t lbox = Be32(data + pos);
                const uint8_t* type = data + pos + 4;
                uint64_t header = 8;
                uint64_t box_size = lbox;
                if (lbox == 1)
                {
                    if (pos + 16 > size)
                    {
                        error = "JPEG 2000 payload box header is truncated";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    box_size = 0;
                    for (size_t i = 0; i < 8; ++i)
                        box_size = (box_size << 8) | data[pos + 8 + i];
                    header = 16;
                }
                else if (lbox == 0)
                {
                    box_size = size - pos;
                }
                if (box_size < header || box_size > size - pos)
                {
                    error = "JPEG 2000 payload box length is outside the payload";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (type[0] == 'j' && type[1] == 'p' && type[2] == '2' &&
                    type[3] == 'c')
                {
                    offset = pos + header;
                    length = box_size - header;
                    found = true;
                    break;
                }
                pos += box_size;
            }
            if (!found)
            {
                error = "JPEG 2000 payload has no jp2c codestream box";
                return IVP_STATUS_UNSUPPORTED;
            }
        }

        if (length < 4)
        {
            error = "JPEG 2000 codestream is too small to hold SIZ";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        // SIZ is the first marker segment of a legal codestream, but scan a
        // bounded prefix rather than insisting on the exact byte position.
        const size_t scan = static_cast<size_t>(
            std::min<uint64_t>(length, 4096));
        size_t marker = std::string::npos;
        for (size_t i = 2; i + 4 < scan; ++i)
        {
            if (data[offset + i] == 0xff && data[offset + i + 1] == kMarkerSiz)
            {
                marker = i;
                break;
            }
        }
        if (marker == std::string::npos)
        {
            error = "JPEG 2000 codestream has no SIZ marker";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        // Rsiz(2), Xsiz/Ysiz/XOsiz/YOsiz as 4-byte fields right after Lsiz.
        const uint64_t fields = offset + marker + 4;
        if (fields + 18 > offset + length)
        {
            error = "JPEG 2000 SIZ segment is truncated";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        const uint8_t* p = data + fields;
        const uint32_t reference_x = Be32(p + 2);
        const uint32_t reference_y = Be32(p + 6);
        const uint32_t origin_x = Be32(p + 10);
        const uint32_t origin_y = Be32(p + 14);
        out.ht = (Be16(p) & 0x4000u) != 0;
        out.width = reference_x > origin_x ? reference_x - origin_x : 0;
        out.height = reference_y > origin_y ? reference_y - origin_y : 0;
        out.offset = offset;
        out.size = length;
        return IVP_STATUS_OK;
    }

    IvpStatus ParseJpeg2000Header(const std::shared_ptr<FileReader>& file,
        Jpeg2000Header& out, std::string& error)
    {
        if (file == nullptr)
        {
            error = "JPEG 2000 source is missing a file reader";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        out = Jpeg2000Header{};
        uint64_t first_sot = 0;
        if (file->Size() < 12)
        {
            error = "JPEG 2000 source is too small to hold a codestream header";
            return IVP_STATUS_UNSUPPORTED;
        }

        uint8_t head[12] = {};
        if (!ReadAt(file, 0, head, sizeof(head), error))
            return IVP_STATUS_IO_ERROR;
        static const uint8_t kJp2Signature[12] = { 0x00, 0x00, 0x00, 0x0c, 'j',
            'P', ' ', ' ', 0x0d, 0x0a, 0x87, 0x0a };
        if (std::memcmp(head, kJp2Signature, sizeof(kJp2Signature)) == 0)
        {
            out.boxed = true;
            const IvpStatus status = ParseJp2Boxes(file, out, error);
            if (status != IVP_STATUS_OK)
                return status;
        }
        else if (head[0] == 0xff && head[1] == kMarkerSoc)
        {
            out.codestream_offset = 0;
            out.codestream_size = file->Size();
        }
        else
        {
            error = "not a JPEG 2000 codestream or JP2 container";
            return IVP_STATUS_UNSUPPORTED;
        }

        IvpStatus status = ParseCodestreamHeader(file, out, first_sot, error);
        if (status != IVP_STATUS_OK)
            return status;
        status = BuildTileIndex(file, out, first_sot, error);
        if (status != IVP_STATUS_OK)
            return status;
        out.first_tile_part_offset = first_sot;
        return IVP_STATUS_OK;
    }

    IvpStatus CreateJpeg2000Adapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error)
    {
        if (file == nullptr)
        {
            error = "JPEG 2000 source is missing a file reader";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        Jpeg2000Header header;
        const IvpStatus status = ParseJpeg2000Header(file, header, error);
        if (status != IVP_STATUS_OK)
            return status;

        std::vector<LevelInfo> levels;
        for (uint32_t index = 0; index < header.resolution_count; ++index)
        {
            LevelInfo info;
            if (!BuildLevel(header, index, info))
                break; // levels below this one are empty
            levels.push_back(info);
        }
        if (levels.empty())
        {
            error = "JPEG 2000 image has no decodable resolution level";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        out = std::make_unique<Jpeg2000Adapter>(std::move(file), backends,
            std::move(header), std::move(levels));
        return IVP_STATUS_OK;
    }
} // namespace imageloader
