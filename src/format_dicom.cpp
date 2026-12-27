#include "format_dicom.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "backend_select.h"
#include "decoder_backend.h"
#include "format_jpeg2000.h"
#include "imageloader/loader_contract.h"
#include "pixel_format.h"

namespace imageloader
{
    namespace
    {
        // Part 10 puts a 128-byte preamble in front of the dataset, and the
        // dataset behind it is a flat element stream: parsing costs O(elements)
        // and never touches pixel data, so OPEN stays cheap on a multi-gigabyte
        // slide. Every declared length is checked against the file size before it
        // is used as a jump, which is what turns a malformed header into a
        // reported error instead of a wild read.
        constexpr uint64_t kPreambleBytes = 128;
        constexpr uint8_t kMagic[4] = { 'D', 'I', 'C', 'M' };
        constexpr uint64_t kUndefinedLength = 0xffffffffull;
        // Values read outright (Rows, Columns, UIDs, the photometric name) are a
        // few bytes; anything bigger is skipped by length and never allocated.
        constexpr uint64_t kMaxValueBytes = 4096;
        constexpr uint32_t kMaxElements = 1u << 18;
        constexpr uint32_t kMaxFrames = 1u << 18;
        constexpr uint32_t kMaxSequenceItems = 1u << 18;
        constexpr uint32_t kMaxSequenceDepth = 4;
        constexpr uint64_t kMaxFrameBytes = 512ull * 1024ull * 1024ull;

        constexpr uint16_t kItemGroup = 0xfffe;
        constexpr uint16_t kItemStart = 0xe000;
        constexpr uint16_t kSequenceEnd = 0xe0dd;

        uint16_t ReadU16(const uint8_t* p)
        {
            return static_cast<uint16_t>(p[0]) |
                static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8);
        }

        uint32_t ReadU32(const uint8_t* p)
        {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                (static_cast<uint32_t>(p[2]) << 16) |
                (static_cast<uint32_t>(p[3]) << 24);
        }

        // DICOM stores samples little endian, packed per pixel. An 8-bit sample is
        // widened into the 16-bit space WriteRgba16 works in; a 16-bit sample is
        // already left-justified there, which is the range a viewer expects, so it
        // is passed through instead of being rescaled by BitsStored.
        uint32_t ReadFlatSample(const uint8_t* row, size_t index,
            uint32_t bytes_per_sample)
        {
            if (bytes_per_sample == 1)
                return static_cast<uint32_t>(row[index]) * 257u;
            return static_cast<uint32_t>(row[index]) |
                (static_cast<uint32_t>(row[index + 1]) << 8);
        }

        uint32_t ReadSample(const uint8_t* row, uint32_t x, uint32_t channel,
            uint32_t samples, uint32_t bytes_per_sample)
        {
            return ReadFlatSample(row,
                (static_cast<size_t>(x) * samples + channel) * bytes_per_sample,
                bytes_per_sample);
        }

        // Samples a pixel row actually stores. YBR_FULL_422 keeps one Cb/Cr pair
        // per two horizontally adjacent pixels (Y1 Y2 Cb Cr), which is two
        // samples per pixel even though SamplesPerPixel still reports three.
        uint32_t StorageSamples(const std::string& photometric_text,
            uint32_t samples)
        {
            return photometric_text == "YBR_FULL_422" ? 2u : samples;
        }

        // Full-range BT.601, the matrix JPEG and DICOM YCbCr share. Samples are
        // already widened into 16-bit by ReadSample, so one integer form covers
        // both depths once the centre matches the source (128*257 for 8-bit,
        // 32768 for 16-bit); the 257 factor is folded into the coefficients by
        // taking the chroma difference from the widened centre.
        Rgba16 YbrToRgb(uint32_t y, uint32_t cb, uint32_t cr, int32_t center)
        {
            const int64_t cb_delta = static_cast<int64_t>(cb) - center;
            const int64_t cr_delta = static_cast<int64_t>(cr) - center;
            const int64_t red = static_cast<int64_t>(y) +
                (1402 * cr_delta) / 1000;
            const int64_t green = static_cast<int64_t>(y) -
                (344 * cb_delta + 714 * cr_delta) / 1000;
            const int64_t blue = static_cast<int64_t>(y) +
                (1772 * cb_delta) / 1000;
            Rgba16 pixel;
            pixel.r = static_cast<uint16_t>(std::clamp<int64_t>(red, 0, 0xffff));
            pixel.g = static_cast<uint16_t>(std::clamp<int64_t>(green, 0, 0xffff));
            pixel.b = static_cast<uint16_t>(std::clamp<int64_t>(blue, 0, 0xffff));
            return pixel;
        }

        // VRs whose explicit header carries two reserved bytes and then a 32-bit
        // length. Everything else keeps the length in the two bytes after the VR.
        bool UsesLongLength(const char* vr)
        {
            static const char* kLongVr[] = { "OB", "OD", "OF", "OL", "OV", "OW",
                "SQ", "UC", "UN", "UR", "UT" };
            for (const char* candidate : kLongVr)
            {
                if (vr[0] == candidate[0] && vr[1] == candidate[1])
                    return true;
            }
            return false;
        }

        struct ElementHeader
        {
            uint16_t group = 0;
            uint16_t element = 0;
            char vr[3] = { ' ', ' ', '\0' };
            uint64_t length = 0;
            bool undefined = false;
            // First byte of the value, or of the first item when undefined.
            uint64_t value_offset = 0;
            // First byte after a defined-length value.
            uint64_t next_offset = 0;
        };

        bool ReadHeader(const std::shared_ptr<FileReader>& file, uint64_t offset,
            uint64_t file_size, bool implicit_vr, ElementHeader& out,
            std::string& error)
        {
            if (offset + 8 > file_size)
            {
                error = "DICOM element header runs past the end of the file";
                return false;
            }
            uint8_t raw[12] = {};
            const uint64_t want = offset + 12 <= file_size ? 12u : 8u;
            if (!file->ReadAt(offset, raw, static_cast<size_t>(want), error))
                return false;
            out.group = ReadU16(raw);
            out.element = ReadU16(raw + 2);
            out.vr[0] = ' ';
            out.vr[1] = ' ';
            if (out.group == kItemGroup)
            {
                // Item and delimitation tags never carry a VR: four bytes follow.
                out.length = ReadU32(raw + 4);
                out.value_offset = offset + 8;
                out.undefined = out.length == kUndefinedLength;
                out.next_offset = out.value_offset + out.length;
                return true;
            }
            if (implicit_vr)
            {
                out.length = ReadU32(raw + 4);
                out.value_offset = offset + 8;
            }
            else
            {
                out.vr[0] = static_cast<char>(raw[4]);
                out.vr[1] = static_cast<char>(raw[5]);
                if (UsesLongLength(out.vr))
                {
                    if (offset + 12 > file_size)
                    {
                        error = "DICOM long-form element header runs past the "
                                "end of the file";
                        return false;
                    }
                    out.length = ReadU32(raw + 8);
                    out.value_offset = offset + 12;
                }
                else
                {
                    out.length = ReadU16(raw + 6);
                    out.value_offset = offset + 8;
                }
            }
            out.undefined = out.length == kUndefinedLength;
            out.next_offset = out.value_offset + out.length;
            if (!out.undefined && out.next_offset > file_size)
            {
                error = "DICOM element length runs past the end of the file";
                return false;
            }
            return true;
        }

        bool ReadValue(const std::shared_ptr<FileReader>& file,
            const ElementHeader& header, std::vector<uint8_t>& out,
            std::string& error)
        {
            if (header.undefined || header.length > kMaxValueBytes)
            {
                error = "DICOM element value is too large to read";
                return false;
            }
            out.assign(static_cast<size_t>(header.length), 0);
            if (header.length == 0)
                return true;
            return file->ReadAt(header.value_offset, out.data(),
                static_cast<size_t>(header.length), error);
        }

        std::string TrimText(const std::vector<uint8_t>& bytes)
        {
            std::string text(bytes.begin(), bytes.end());
            while (!text.empty() && (text.back() == '\0' || text.back() == ' ' ||
                text.back() == '\r' || text.back() == '\n'))
            {
                text.pop_back();
            }
            return text;
        }

        // Skips a value: a defined length is a jump, an undefined length is an
        // item chain closed by a sequence delimitation item. Undefined-length
        // items are refused rather than guessed at: a whole-slide writer always
        // knows how long its fragments are, so meeting one means a broken file.
        bool SkipValue(const std::shared_ptr<FileReader>& file, uint64_t file_size,
            const ElementHeader& header, uint64_t& pos, bool implicit_vr,
            std::string& error)
        {
            if (!header.undefined)
            {
                pos = header.next_offset;
                return true;
            }
            pos = header.value_offset;
            uint32_t items = 0;
            while (true)
            {
                ElementHeader item;
                if (!ReadHeader(file, pos, file_size, implicit_vr, item, error))
                    return false;
                if (item.group != kItemGroup)
                {
                    error = "DICOM undefined-length value is not a sequence of items";
                    return false;
                }
                if (item.element == kSequenceEnd)
                {
                    pos = item.next_offset;
                    return true;
                }
                if (item.element != kItemStart)
                {
                    error = "DICOM undefined-length value has an unexpected item tag";
                    return false;
                }
                if (item.undefined)
                {
                    error = "undefined-length DICOM items are not supported";
                    return false;
                }
                if (++items > kMaxSequenceItems)
                {
                    error = "DICOM sequence has too many items";
                    return false;
                }
                pos = item.next_offset;
            }
        }

        enum class Photometric
        {
            kGreyscale,
            kRgb,
            // YCbCr with one chroma pair per pixel.
            kYbr,
            // YCbCr 4:2:2: one chroma pair per two horizontally adjacent pixels,
            // stored as Y1 Y2 Cb Cr.
            kYbr422,
        };

        struct TransferSyntax
        {
            bool implicit_vr = false;
            bool encapsulated = false;
            uint32_t codec = IVP_LOAD_CODEC_TIFF_NONE;
            const char* name = "";
        };

        // The transfer syntax is the whole decoding contract of a DICOM file: it
        // says how elements are encoded and how the frames are compressed. A
        // syntax this plugin cannot decode is refused at OPEN with the UID in the
        // message, because a half-parsed slide would decode to garbage pixels.
        bool ResolveTransferSyntax(const std::string& uid, TransferSyntax& out,
            std::string& error)
        {
            out = TransferSyntax();
            if (uid == "1.2.840.10008.1.2")
            {
                out.implicit_vr = true;
                out.name = "implicit VR little endian";
                return true;
            }
            if (uid == "1.2.840.10008.1.2.1")
            {
                out.name = "explicit VR little endian";
                return true;
            }
            if (uid == "1.2.840.10008.1.2.4.50")
            {
                out.encapsulated = true;
                out.codec = IVP_LOAD_CODEC_JPEG;
                out.name = "JPEG baseline";
                return true;
            }
            if (uid == "1.2.840.10008.1.2.4.90" || uid == "1.2.840.10008.1.2.4.91")
            {
                out.encapsulated = true;
                out.codec = IVP_LOAD_CODEC_JPEG2000;
                out.name = "JPEG 2000";
                return true;
            }
            if (uid == "1.2.840.10008.1.2.4.201" ||
                uid == "1.2.840.10008.1.2.4.202" ||
                uid == "1.2.840.10008.1.2.4.203")
            {
                out.encapsulated = true;
                out.codec = IVP_LOAD_CODEC_HTJ2K;
                out.name = "HTJ2K";
                return true;
            }
            error = "DICOM transfer syntax ";
            error += uid.empty() ? "(missing)" : uid;
            error += " is not supported";
            if (uid == "1.2.840.10008.1.2.2")
                error += ": explicit VR big endian is not implemented";
            else if (uid == "1.2.840.10008.1.2.1.99")
                error += ": deflated datasets are not implemented";
            else if (uid == "1.2.840.10008.1.2.5")
                error += ": RLE lossless is not implemented";
            else if (uid == "1.2.840.10008.1.2.4.51" ||
                uid == "1.2.840.10008.1.2.4.57" ||
                uid == "1.2.840.10008.1.2.4.70")
                error += ": JPEG lossless and extended processes have no decoder";
            else if (uid == "1.2.840.10008.1.2.4.80" ||
                uid == "1.2.840.10008.1.2.4.81")
                error += ": JPEG-LS has no decoder";
            else if (uid == "1.2.840.10008.1.2.4.92")
                error += ": multi-component JPEG 2000 has no decoder";
            return false;
        }

        struct FramePosition
        {
            uint32_t column = 0;
            uint32_t row = 0;
            bool have_column = false;
            bool have_row = false;
        };

        // Walks one item's element stream looking for the plane position tags,
        // descending into sequences because Plane Position (Slide) is a sequence
        // inside the per-frame functional group item. `pos` is left where the walk
        // stopped: after the delimitation item of an undefined-length sequence, or
        // at the caller's limit.
        bool ScanPositionStream(const std::shared_ptr<FileReader>& file,
            uint64_t file_size, uint64_t& pos, uint64_t limit, bool implicit_vr,
            uint32_t depth, FramePosition& out, std::string& error)
        {
            while (pos + 8 <= limit)
            {
                ElementHeader header;
                if (!ReadHeader(file, pos, file_size, implicit_vr, header, error))
                    return false;
                if (header.group == kItemGroup)
                {
                    if (header.element == kSequenceEnd)
                    {
                        pos = header.next_offset;
                        return true;
                    }
                    if (header.element != kItemStart)
                    {
                        error = "DICOM sequence has an unexpected item tag";
                        return false;
                    }
                    if (header.undefined)
                    {
                        error = "undefined-length DICOM items are not supported";
                        return false;
                    }
                    uint64_t inner = header.value_offset;
                    if (!ScanPositionStream(file, file_size, inner,
                            header.next_offset, implicit_vr, depth, out, error))
                    {
                        return false;
                    }
                    pos = header.next_offset;
                    continue;
                }
                const bool is_column = header.group == 0x0048 &&
                    header.element == 0x021e;
                const bool is_row = header.group == 0x0048 && header.element == 0x021f;
                if (is_column || is_row)
                {
                    if (header.undefined || header.length < 4)
                    {
                        error = "DICOM plane position tag has a malformed length";
                        return false;
                    }
                    uint8_t raw[4] = {};
                    if (!file->ReadAt(header.value_offset, raw, 4, error))
                        return false;
                    const uint32_t value = ReadU32(raw);
                    if (is_column)
                    {
                        out.column = value;
                        out.have_column = true;
                    }
                    else
                    {
                        out.row = value;
                        out.have_row = true;
                    }
                    pos = header.next_offset;
                    continue;
                }
                if (!header.undefined)
                {
                    pos = header.next_offset;
                    continue;
                }
                if (depth + 1 > kMaxSequenceDepth)
                {
                    error = "DICOM sequence nesting is too deep";
                    return false;
                }
                pos = header.value_offset;
                if (!ScanPositionStream(file, file_size, pos, limit, implicit_vr,
                        depth + 1, out, error))
                {
                    return false;
                }
            }
            return true;
        }

        // Item order in Per-Frame Functional Groups Sequence is frame order, which
        // is the only reliable way to pair a TILED_SPARSE frame with its tile: the
        // positions themselves are scattered across the matrix.
        bool ParsePerFramePositions(const std::shared_ptr<FileReader>& file,
            uint64_t file_size, uint64_t& pos, uint64_t limit, bool implicit_vr,
            std::vector<FramePosition>& out, std::string& error)
        {
            uint32_t items = 0;
            while (true)
            {
                ElementHeader item;
                if (!ReadHeader(file, pos, file_size, implicit_vr, item, error))
                    return false;
                if (item.group != kItemGroup)
                {
                    error = "per-frame functional group sequence is not a sequence";
                    return false;
                }
                if (item.element == kSequenceEnd)
                {
                    pos = item.next_offset;
                    return true;
                }
                if (item.element != kItemStart || item.undefined)
                {
                    error = "per-frame functional group item is malformed";
                    return false;
                }
                if (++items > kMaxSequenceItems)
                {
                    error = "per-frame functional group sequence is too long";
                    return false;
                }
                if (item.next_offset > limit)
                {
                    error = "per-frame functional group sequence overruns its element";
                    return false;
                }
                FramePosition position;
                uint64_t inner = item.value_offset;
                if (!ScanPositionStream(file, file_size, inner, item.next_offset,
                        implicit_vr, 1, position, error))
                {
                    return false;
                }
                out.push_back(position);
                pos = item.next_offset;
            }
        }

        class DicomAdapter : public FormatAdapter
        {
        public:
            DicomAdapter(std::shared_ptr<FileReader> file, BackendSet* backends)
                : file_(std::move(file)), backends_(backends)
            {
            }

            IvpStatus Parse(std::string& error);

            uint32_t Container() const override
            {
                return IVP_LOAD_CONTAINER_UNKNOWN;
            }
            // One file is one pyramid level, and its frames are tiles, so neither
            // NATIVE_PYRAMID nor MULTI_PAGE applies: the coarser levels of a slide
            // are separate files, not extra pages of this one.
            uint32_t SourceFlags() const override { return 0; }
            const char* FormatName() const override { return "DICOM"; }
            uint32_t LevelCount() const override { return 1; }
            const LevelInfo& Level(uint32_t index) const override
            {
                (void)index;
                return level_;
            }
            bool IsSingleBlock() const override { return false; }
            uint32_t PlaneCount(uint32_t level) const override
            {
                (void)level;
                return 1;
            }
            bool EnsureTileIndex(uint32_t level, std::string& error) override
            {
                if (level != 0)
                {
                    error = "level index out of range";
                    return false;
                }
                return true;
            }
            bool GetTileLocation(uint32_t level, uint32_t plane, uint32_t tx,
                uint32_t ty, TileLocation& out, std::string& error) override;
            IvpStatus DecodeTile(uint32_t level, uint32_t tx, uint32_t ty,
                uint32_t format, uint64_t max_pixels, DecodedTile& out,
                std::string& error) override;
            uint64_t FileSize() const override { return file_->Size(); }

        private:
            IvpStatus ReadMeta(std::string& transfer_uid, uint64_t& dataset_offset,
                std::string& error);
            IvpStatus ReadDataset(uint64_t offset, std::string& error);
            IvpStatus ReadFragments(std::string& error);
            IvpStatus BuildTiles(std::string& error);
            IvpStatus DecodeNativeFrame(const std::vector<uint8_t>& payload,
                uint32_t width, uint32_t height, uint32_t format, DecodedTile& out,
                std::string& error);
            IvpStatus DecodeEncapsulatedFrame(const std::vector<uint8_t>& payload,
                uint32_t width, uint32_t height, uint32_t format, DecodedTile& out,
                std::string& error);

            std::shared_ptr<FileReader> file_;
            BackendSet* backends_ = nullptr;
            TransferSyntax syntax_;
            LevelInfo level_;
            // One entry per tile of the grid; size 0 means the slide has no data
            // there (a TILED_SPARSE hole) and the tile decodes to black.
            std::vector<TileLocation> tiles_;
            // One entry per frame, in frame order, before the tile mapping.
            std::vector<TileLocation> frames_;
            // Per-frame plane positions, present only on TILED_SPARSE slides.
            std::vector<FramePosition> positions_;
            uint32_t rows_ = 0;
            uint32_t columns_ = 0;
            uint32_t total_columns_ = 0;
            uint32_t total_rows_ = 0;
            uint32_t frames_count_ = 1;
            uint32_t samples_ = 1;
            uint32_t bits_allocated_ = 8;
            uint32_t bits_stored_ = 8;
            uint32_t pixel_representation_ = 0;
            uint32_t planar_ = 0;
            Photometric photometric_ = Photometric::kGreyscale;
            std::string photometric_text_;
            std::string organization_;
            uint64_t pixel_offset_ = 0;
            uint64_t pixel_length_ = 0;
            bool pixel_undefined_ = false;
            bool sparse_ = false;
        };

        IvpStatus DicomAdapter::ReadMeta(std::string& transfer_uid,
            uint64_t& dataset_offset, std::string& error)
        {
            const uint64_t file_size = file_->Size();
            // File Meta Information is always explicit VR little endian, whatever
            // the dataset uses, so the transfer syntax can be read before it is
            // known.
            uint64_t pos = kPreambleBytes + 4;
            uint32_t elements = 0;
            while (pos + 8 <= file_size)
            {
                ElementHeader header;
                if (!ReadHeader(file_, pos, file_size, false, header, error))
                    return IVP_STATUS_PLUGIN_ERROR;
                if (header.group != 0x0002)
                    break;
                if (++elements > kMaxElements)
                {
                    error = "DICOM file meta information has too many elements";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (header.element == 0x0010)
                {
                    std::vector<uint8_t> value;
                    if (!ReadValue(file_, header, value, error))
                        return IVP_STATUS_PLUGIN_ERROR;
                    transfer_uid = TrimText(value);
                    pos = header.next_offset;
                    continue;
                }
                if (!SkipValue(file_, file_size, header, pos, false, error))
                    return IVP_STATUS_PLUGIN_ERROR;
            }
            dataset_offset = pos;
            if (transfer_uid.empty())
            {
                error = "DICOM file meta information has no transfer syntax";
                return IVP_STATUS_UNSUPPORTED;
            }
            return IVP_STATUS_OK;
        }

        IvpStatus DicomAdapter::ReadFragments(std::string& error)
        {
            const uint64_t file_size = file_->Size();
            uint64_t pos = pixel_offset_;
            uint32_t items = 0;
            bool first = true;
            while (true)
            {
                ElementHeader item;
                if (!ReadHeader(file_, pos, file_size, syntax_.implicit_vr, item,
                        error))
                {
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (item.group != kItemGroup)
                {
                    error = "encapsulated DICOM pixel data is not an item chain";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (item.element == kSequenceEnd)
                    return IVP_STATUS_OK;
                if (item.element != kItemStart || item.undefined)
                {
                    error = "encapsulated DICOM pixel data has a malformed item";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (++items > kMaxSequenceItems)
                {
                    error = "encapsulated DICOM pixel data has too many fragments";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (first)
                {
                    // Basic Offset Table: frame order below is authoritative, so
                    // the table is not needed and may legitimately be empty.
                    first = false;
                }
                else if (item.length != 0)
                {
                    frames_.push_back(TileLocation{ item.value_offset, item.length });
                }
                pos = item.next_offset;
            }
        }

        IvpStatus DicomAdapter::ReadDataset(uint64_t offset, std::string& error)
        {
            const uint64_t file_size = file_->Size();
            const bool implicit = syntax_.implicit_vr;
            uint64_t pos = offset;
            uint32_t elements = 0;
            while (pos + 8 <= file_size)
            {
                ElementHeader header;
                if (!ReadHeader(file_, pos, file_size, implicit, header, error))
                    return IVP_STATUS_PLUGIN_ERROR;
                if (++elements > kMaxElements)
                {
                    error = "DICOM dataset has too many elements";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                const uint16_t group = header.group;
                const uint16_t element = header.element;
                if (group == 0x7fe0 && element == 0x0010)
                {
                    // Pixel Data comes last in a conforming slide dataset, and it
                    // is the one element this parser must not skip: record where
                    // it starts and stop.
                    pixel_offset_ = header.value_offset;
                    pixel_length_ = header.length;
                    pixel_undefined_ = header.undefined;
                    if (header.undefined)
                        return ReadFragments(error);
                    return IVP_STATUS_OK;
                }
                if (group == 0x5200 && element == 0x9230)
                {
                    const uint64_t limit = header.undefined ? file_size
                                                           : header.next_offset;
                    uint64_t walk = header.value_offset;
                    if (!ParsePerFramePositions(file_, file_size, walk, limit,
                            implicit, positions_, error))
                    {
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    pos = header.undefined ? walk : header.next_offset;
                    continue;
                }
                const bool interesting = group == 0x0028 || group == 0x0048 ||
                    group == 0x0020;
                bool handled = false;
                if (interesting && !header.undefined &&
                    header.length <= kMaxValueBytes)
                {
                    std::vector<uint8_t> value;
                    if (!ReadValue(file_, header, value, error))
                        return IVP_STATUS_PLUGIN_ERROR;
                    handled = true;
                    if (group == 0x0028 && element == 0x0002)
                        samples_ = value.size() >= 2 ? ReadU16(value.data()) : 0;
                    else if (group == 0x0028 && element == 0x0004)
                        photometric_text_ = TrimText(value);
                    else if (group == 0x0028 && element == 0x0006)
                        planar_ = value.size() >= 2 ? ReadU16(value.data()) : 0;
                    else if (group == 0x0028 && element == 0x0008)
                    {
                        const std::string text = TrimText(value);
                        frames_count_ = text.empty()
                            ? 0
                            : static_cast<uint32_t>(
                                  std::strtoul(text.c_str(), nullptr, 10));
                    }
                    else if (group == 0x0028 && element == 0x0010)
                        rows_ = value.size() >= 2 ? ReadU16(value.data()) : 0;
                    else if (group == 0x0028 && element == 0x0011)
                        columns_ = value.size() >= 2 ? ReadU16(value.data()) : 0;
                    else if (group == 0x0028 && element == 0x0100)
                        bits_allocated_ = value.size() >= 2
                            ? ReadU16(value.data())
                            : 0;
                    else if (group == 0x0028 && element == 0x0101)
                        bits_stored_ = value.size() >= 2 ? ReadU16(value.data()) : 0;
                    else if (group == 0x0028 && element == 0x0103)
                        pixel_representation_ = value.size() >= 2
                            ? ReadU16(value.data())
                            : 0;
                    else if (group == 0x0048 && element == 0x0006)
                        total_columns_ = value.size() >= 4
                            ? ReadU32(value.data())
                            : 0;
                    else if (group == 0x0048 && element == 0x0007)
                        total_rows_ = value.size() >= 4 ? ReadU32(value.data()) : 0;
                    else if (group == 0x0020 && element == 0x9311)
                        organization_ = TrimText(value);
                    else
                        handled = false;
                }
                if (handled)
                {
                    pos = header.next_offset;
                    continue;
                }
                if (!SkipValue(file_, file_size, header, pos, implicit, error))
                    return IVP_STATUS_PLUGIN_ERROR;
            }
            error = "DICOM dataset has no pixel data";
            return IVP_STATUS_PLUGIN_ERROR;
        }

        IvpStatus DicomAdapter::BuildTiles(std::string& error)
        {
            const uint64_t file_size = file_->Size();
            const uint64_t tile_count =
                static_cast<uint64_t>(level_.tiles_x) * level_.tiles_y;
            if (tile_count == 0 || tile_count > kMaxFrames)
            {
                error = "DICOM tile grid is empty or larger than the frame limit";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            if (frames_count_ == 0)
                frames_count_ = 1;
            // TILED_SPARSE covers a subset of the grid on purpose (unscanned tiles
            // are holes), so the frame/tile relationship and the plane count only
            // have to hold for a fully tiled dataset.
            if (!sparse_)
            {
                if (frames_count_ < tile_count)
                {
                    error = "DICOM declares " + std::to_string(frames_count_) +
                        " frames for " + std::to_string(tile_count) +
                        " tiles of the total pixel matrix";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                // Several focal planes repeat the whole grid. The contract has no
                // plane selector, so the first plane is what a viewport shows.
                const uint64_t planes = frames_count_ / tile_count;
                if (planes * tile_count != frames_count_)
                {
                    error = "DICOM frame count is not a multiple of its tile grid";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
            }

            if (!pixel_undefined_)
            {
                const uint64_t bytes_per_sample = bits_allocated_ / 8u;
                const uint64_t frame_bytes = static_cast<uint64_t>(rows_) *
                    columns_ * StorageSamples(photometric_text_, samples_) *
                    bytes_per_sample;
                if (frame_bytes == 0 || frame_bytes > kMaxFrameBytes)
                {
                    error = "DICOM frame size is out of range";
                    return IVP_STATUS_OUT_OF_MEMORY;
                }
                if (pixel_length_ != 0 && pixel_length_ < frame_bytes * frames_count_)
                {
                    error = "DICOM pixel data is shorter than its frames declare";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (pixel_offset_ + frame_bytes * frames_count_ > file_size)
                {
                    error = "DICOM pixel data runs past the end of the file";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                frames_.assign(frames_count_, TileLocation{});
                for (uint32_t frame = 0; frame < frames_count_; ++frame)
                {
                    frames_[frame].offset = pixel_offset_ + frame * frame_bytes;
                    frames_[frame].size = frame_bytes;
                }
            }
            else if (frames_.size() < frames_count_)
            {
                error = "encapsulated DICOM pixel data has " +
                    std::to_string(frames_.size()) + " fragments for " +
                    std::to_string(frames_count_) + " frames";
                return IVP_STATUS_UNSUPPORTED;
            }

            tiles_.assign(static_cast<size_t>(tile_count), TileLocation{});
            if (sparse_)
            {
                if (positions_.size() < frames_count_)
                {
                    error = "TILED_SPARSE slide is missing per-frame plane positions";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                for (uint32_t frame = 0; frame < frames_count_; ++frame)
                {
                    const FramePosition& position = positions_[frame];
                    if (!position.have_column || !position.have_row)
                    {
                        error = "TILED_SPARSE frame has no plane position";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    if (columns_ == 0 || rows_ == 0 ||
                        position.column % columns_ != 0 ||
                        position.row % rows_ != 0)
                    {
                        error = "TILED_SPARSE frame is not aligned to the tile grid";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    const uint32_t tx = position.column / columns_;
                    const uint32_t ty = position.row / rows_;
                    if (tx >= level_.tiles_x || ty >= level_.tiles_y)
                    {
                        error = "TILED_SPARSE frame lies outside the total pixel matrix";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    if (frame >= tile_count)
                        break; // Coarser planes repeat the grid; the first wins.
                    TileLocation& slot = tiles_[static_cast<size_t>(ty) *
                            level_.tiles_x + tx];
                    if (slot.size == 0)
                        slot = frames_[frame];
                }
            }
            else
            {
                for (uint64_t frame = 0; frame < tile_count; ++frame)
                    tiles_[static_cast<size_t>(frame)] = frames_[frame];
            }
            return IVP_STATUS_OK;
        }

        IvpStatus DicomAdapter::Parse(std::string& error)
        {
            const uint64_t file_size = file_->Size();
            if (file_size < kPreambleBytes + 8)
            {
                error = "DICOM file is too small to hold a Part 10 preamble";
                return IVP_STATUS_UNSUPPORTED;
            }
            uint8_t magic[4] = {};
            if (!file_->ReadAt(kPreambleBytes, magic, 4, error))
                return IVP_STATUS_IO_ERROR;
            if (std::memcmp(magic, kMagic, 4) != 0)
            {
                error = "DICOM file has no DICM marker at offset 128";
                return IVP_STATUS_UNSUPPORTED;
            }
            std::string transfer_uid;
            uint64_t dataset_offset = 0;
            IvpStatus status = ReadMeta(transfer_uid, dataset_offset, error);
            if (status != IVP_STATUS_OK)
                return status;
            if (!ResolveTransferSyntax(transfer_uid, syntax_, error))
                return IVP_STATUS_UNSUPPORTED;
            status = ReadDataset(dataset_offset, error);
            if (status != IVP_STATUS_OK)
                return status;

            if (rows_ == 0 || columns_ == 0)
            {
                error = "DICOM Rows/Columns are missing";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (samples_ == 0)
                samples_ = 1;
            if (samples_ < 1 || samples_ > 3)
            {
                error = "DICOM SamplesPerPixel " + std::to_string(samples_) +
                    " is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (bits_allocated_ != 8 && bits_allocated_ != 16)
            {
                error = "DICOM BitsAllocated " + std::to_string(bits_allocated_) +
                    " is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (planar_ != 0)
            {
                error = "DICOM planar configuration 1 is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (photometric_text_ == "MONOCHROME2")
            {
                photometric_ = Photometric::kGreyscale;
            }
            else if (photometric_text_ == "RGB")
            {
                photometric_ = Photometric::kRgb;
            }
            else if (photometric_text_ == "YBR_FULL" ||
                photometric_text_ == "YBR_FULL_422")
            {
                // Uncompressed YCbCr is turned into RGB while a tile decodes, so
                // both the interleaved 4:4:4 and the 4:2:2 layout are read here
                // rather than rejected.
                if (samples_ != 3)
                {
                    error = "DICOM " + photometric_text_ +
                        " needs SamplesPerPixel 3, found " +
                        std::to_string(samples_);
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (photometric_text_ == "YBR_FULL_422")
                {
                    if (!syntax_.encapsulated && columns_ % 2u != 0)
                    {
                        // The chroma pair spans two adjacent columns, so an odd
                        // tile width cannot be read off a row boundary.
                        error = "uncompressed YBR_FULL_422 needs an even Columns "
                            "value";
                        return IVP_STATUS_UNSUPPORTED;
                    }
                    photometric_ = Photometric::kYbr422;
                }
                else
                {
                    photometric_ = Photometric::kYbr;
                }
            }
            else if (photometric_text_ == "YBR_RCT" ||
                photometric_text_ == "YBR_ICT")
            {
                // These name a codestream's own colour transform, which the JPEG
                // 2000 backend already applies; the values carry no meaning for
                // an uncompressed frame.
                if (!syntax_.encapsulated)
                {
                    error = "uncompressed DICOM photometric interpretation " +
                        photometric_text_ + " is not supported";
                    return IVP_STATUS_UNSUPPORTED;
                }
                photometric_ = Photometric::kYbr;
            }
            else
            {
                error = "DICOM photometric interpretation " +
                    (photometric_text_.empty() ? std::string("(missing)")
                                               : photometric_text_) +
                    " is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (bits_stored_ == 0 || bits_stored_ > bits_allocated_)
                bits_stored_ = bits_allocated_;
            if (total_columns_ == 0)
                total_columns_ = columns_;
            if (total_rows_ == 0)
                total_rows_ = rows_;
            sparse_ = organization_ == "TILED_SPARSE";

            level_.width = total_columns_;
            level_.height = total_rows_;
            level_.tile_width = columns_;
            level_.tile_height = rows_;
            level_.tiles_x = static_cast<uint32_t>(
                (static_cast<uint64_t>(total_columns_) + columns_ - 1) / columns_);
            level_.tiles_y = static_cast<uint32_t>(
                (static_cast<uint64_t>(total_rows_) + rows_ - 1) / rows_);
            level_.format = bits_allocated_ == 16 ? IVP_FORMAT_RGBA16
                                                  : IVP_FORMAT_RGBA8;
            level_.compression = syntax_.codec;
            level_.codec_profile = 0;
            level_.flags = 0;

            if (syntax_.encapsulated && backends_ != nullptr &&
                !backends_->CanDecodePixels(syntax_.codec))
            {
                // Refuse at OPEN rather than at the first viewport: a slide whose
                // codec has no decoder would otherwise look like a usable source.
                error = std::string("no ") + syntax_.name +
                    " decoder is built in this configuration";
                return IVP_STATUS_UNSUPPORTED;
            }
            return BuildTiles(error);
        }

        bool DicomAdapter::GetTileLocation(uint32_t level, uint32_t plane,
            uint32_t tx, uint32_t ty, TileLocation& out, std::string& error)
        {
            (void)plane;
            if (level != 0)
            {
                error = "level index out of range";
                return false;
            }
            if (tx >= level_.tiles_x || ty >= level_.tiles_y)
            {
                error = "tile coordinate out of range";
                return false;
            }
            out = tiles_[static_cast<size_t>(ty) * level_.tiles_x + tx];
            return true;
        }

        IvpStatus DicomAdapter::DecodeNativeFrame(
            const std::vector<uint8_t>& payload, uint32_t width, uint32_t height,
            uint32_t format, DecodedTile& out, std::string& error)
        {
            const uint32_t bytes_per_sample = bits_allocated_ / 8u;
            const uint32_t storage_samples = StorageSamples(photometric_text_,
                samples_);
            const uint64_t frame_bytes = static_cast<uint64_t>(rows_) * columns_ *
                storage_samples * bytes_per_sample;
            if (payload.size() < frame_bytes)
            {
                error = "DICOM frame is shorter than Rows x Columns declare";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const uint32_t bpp = FormatBytesPerPixel(format);
            out.width = width;
            out.height = height;
            out.format = format;
            out.stride = width * bpp;
            out.pixels.assign(static_cast<size_t>(out.stride) * height, 0);
            out.source_bytes = payload.size();
            const size_t source_row_bytes = static_cast<size_t>(columns_) *
                storage_samples * bytes_per_sample;
            // ReadSample leaves an 8-bit sample widened by 257, so the YCbCr
            // centre has to sit at the same scale for the conversion to land
            // back on the right 16-bit value.
            const int32_t ybr_center = bytes_per_sample == 1 ? 128 * 257 : 32768;
            for (uint32_t y = 0; y < height; ++y)
            {
                const uint8_t* src = payload.data() + y * source_row_bytes;
                uint8_t* dst = out.pixels.data() +
                    static_cast<size_t>(y) * out.stride;
                for (uint32_t x = 0; x < width; ++x)
                {
                    Rgba16 pixel;
                    if (photometric_ == Photometric::kGreyscale)
                    {
                        const uint32_t v = ReadSample(src, x, 0, samples_,
                            bytes_per_sample);
                        pixel.r = static_cast<uint16_t>(v);
                        pixel.g = pixel.r;
                        pixel.b = pixel.r;
                    }
                    else if (photometric_ == Photometric::kYbr422)
                    {
                        // Y1 Y2 Cb Cr per pixel pair, so both pixels of a pair
                        // share the two chroma samples that follow their luma.
                        const size_t base = static_cast<size_t>(x / 2) * 4;
                        pixel = YbrToRgb(
                            ReadFlatSample(src, base + (x & 1u), bytes_per_sample),
                            ReadFlatSample(src, base + 2, bytes_per_sample),
                            ReadFlatSample(src, base + 3, bytes_per_sample),
                            ybr_center);
                    }
                    else if (photometric_ == Photometric::kYbr)
                    {
                        pixel = YbrToRgb(
                            ReadSample(src, x, 0, storage_samples, bytes_per_sample),
                            ReadSample(src, x, 1, storage_samples, bytes_per_sample),
                            ReadSample(src, x, 2, storage_samples, bytes_per_sample),
                            ybr_center);
                    }
                    else
                    {
                        pixel.r = static_cast<uint16_t>(
                            ReadSample(src, x, 0, samples_, bytes_per_sample));
                        pixel.g = static_cast<uint16_t>(
                            ReadSample(src, x, 1, samples_, bytes_per_sample));
                        pixel.b = static_cast<uint16_t>(
                            ReadSample(src, x, 2, samples_, bytes_per_sample));
                    }
                    pixel.a = 0xffffu;
                    WriteRgba16(format, dst, x, pixel);
                }
            }
            return IVP_STATUS_OK;
        }

        IvpStatus DicomAdapter::DecodeEncapsulatedFrame(
            const std::vector<uint8_t>& payload, uint32_t width, uint32_t height,
            uint32_t format, DecodedTile& out, std::string& error)
        {
            if (backends_ == nullptr)
            {
                error = "decode backend set is missing";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const uint8_t* data = payload.data();
            size_t size = payload.size();
            uint32_t codec = syntax_.codec;
            if (codec == IVP_LOAD_CODEC_JPEG2000 || codec == IVP_LOAD_CODEC_HTJ2K)
            {
                // A DICOM fragment usually holds a whole JP2/JPH file, so the box
                // headers have to be peeled before a codestream decoder sees it.
                Jpeg2000Payload j2k;
                const IvpStatus located = LocateJpeg2000Payload(data, size, j2k,
                    error);
                if (located != IVP_STATUS_OK)
                    return located;
                if (j2k.width != 0 && j2k.height != 0 &&
                    (j2k.width != columns_ || j2k.height != rows_))
                {
                    error = "JPEG 2000 frame codestream is " +
                        std::to_string(j2k.width) + "x" +
                        std::to_string(j2k.height) + ", declared " +
                        std::to_string(columns_) + "x" +
                        std::to_string(rows_);
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                data += j2k.offset;
                size = static_cast<size_t>(j2k.size);
                codec = j2k.ht ? IVP_LOAD_CODEC_HTJ2K : IVP_LOAD_CODEC_JPEG2000;
                if (!backends_->CanDecodePixels(codec))
                {
                    error = codec == IVP_LOAD_CODEC_HTJ2K
                        ? "HTJ2K decoding backend is not built in this configuration"
                        : "JPEG 2000 decoding backend is not built in this configuration";
                    return IVP_STATUS_UNSUPPORTED;
                }
            }

            DecodeBlockRequest request;
            request.codec = codec;
            request.data = data;
            request.size = size;
            request.width = columns_;
            request.height = rows_;
            request.target_format = format;
            // A DICOM frame is one whole image: no resolution reduction and no
            // tile selection. A frame may still be a multi-tile codestream, so the
            // whole-image sentinel is the correct request (a single TIFF tile, by
            // contrast, is exactly one codestream tile). YBR_RCT/ICT are codestream
            // transforms, so the decoded result is already RGB and no container
            // colour declaration is needed.
            request.resolution_reduction = 0;
            request.tile_index = kWholeImageTile;
            request.colour_space = kDecodeColourUnspecified;
            DecodedTile decoded;
            const IvpStatus status = backends_->DecodePixels(request, decoded,
                error);
            if (status != IVP_STATUS_OK)
                return status;
            if (decoded.width < width || decoded.height < height)
            {
                error = "decoded DICOM frame is smaller than its tile";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            decoded.source_bytes = payload.size();
            if (decoded.width == width && decoded.height == height)
            {
                out = std::move(decoded);
                return IVP_STATUS_OK;
            }
            // Edge tiles of a matrix that is not a whole number of frames wide:
            // keep the top-left window the contract asked for.
            const uint32_t bpp = FormatBytesPerPixel(decoded.format);
            const uint32_t src_stride = decoded.stride;
            out.width = width;
            out.height = height;
            out.format = decoded.format;
            out.stride = width * bpp;
            out.pixels.assign(static_cast<size_t>(out.stride) * height, 0);
            for (uint32_t y = 0; y < height; ++y)
            {
                std::memcpy(out.pixels.data() + static_cast<size_t>(y) * out.stride,
                    decoded.pixels.data() + static_cast<size_t>(y) * src_stride,
                    out.stride);
            }
            out.source_bytes = decoded.source_bytes;
            return IVP_STATUS_OK;
        }

        IvpStatus DicomAdapter::DecodeTile(uint32_t level, uint32_t tx,
            uint32_t ty, uint32_t format, uint64_t max_pixels, DecodedTile& out,
            std::string& error)
        {
            if (level != 0)
            {
                error = "level index out of range";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            if (tx >= level_.tiles_x || ty >= level_.tiles_y)
            {
                error = "tile coordinate out of range";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint32_t width = std::min<uint32_t>(columns_,
                level_.width - tx * columns_);
            const uint32_t height = std::min<uint32_t>(rows_,
                level_.height - ty * rows_);
            const uint64_t limit = max_pixels != 0 ? max_pixels
                                                   : kDefaultMaxTilePixels;
            if (static_cast<uint64_t>(width) * height > limit)
            {
                error = "tile exceeds max_tile_pixels";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint32_t target = format == IVP_FORMAT_UNKNOWN ? level_.format
                                                                 : format;
            if (!IsSupportedOutputFormat(target))
            {
                error = "requested output format is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            const TileLocation& location = tiles_[static_cast<size_t>(ty) *
                    level_.tiles_x + tx];
            if (location.size == 0)
            {
                // TILED_SPARSE leaves holes where nothing was scanned. Returning
                // black keeps the viewport intact; failing the tile would make the
                // rest of the slide look broken.
                const uint32_t bpp = FormatBytesPerPixel(target);
                out.width = width;
                out.height = height;
                out.format = target;
                out.stride = width * bpp;
                out.pixels.assign(static_cast<size_t>(out.stride) * height, 0);
                return IVP_STATUS_OK;
            }
            if (location.size > kMaxFrameBytes)
            {
                error = "DICOM frame is larger than the frame byte limit";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            std::vector<uint8_t> payload;
            if (!file_->ReadVector(location.offset, location.size, payload, error))
                return IVP_STATUS_IO_ERROR;
            if (syntax_.encapsulated)
            {
                return DecodeEncapsulatedFrame(payload, width, height, target, out,
                    error);
            }
            return DecodeNativeFrame(payload, width, height, target, out, error);
        }
    } // namespace

    IvpStatus CreateDicomAdapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error)
    {
        if (file == nullptr)
        {
            error = "DICOM source is missing a file reader";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        if (backends == nullptr)
        {
            error = "DICOM source is missing the decode backend set";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        auto adapter = std::make_unique<DicomAdapter>(file, backends);
        const IvpStatus status = adapter->Parse(error);
        if (status != IVP_STATUS_OK)
            return status;
        out = std::move(adapter);
        return IVP_STATUS_OK;
    }
} // namespace imageloader
