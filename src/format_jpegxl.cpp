#include "format_jpegxl.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "bit_reader_lsb.h"
#include "decoder_backend.h"
#include "imageloader/loader_contract.h"
#include "pixel_format.h"

namespace imageloader
{
    namespace
    {
        // ISO/IEC 18181-2 signature box: size 12, type `JXL `, and the four
        // fixed content bytes that make an accidental match implausible.
        constexpr uint8_t kContainerSignature[12] = {
            0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'L', ' ',
            0x0D, 0x0A, 0x87, 0x0A};
        // A codestream opens with this two-byte marker (18181-1 annex: SOC).
        constexpr uint8_t kCodestreamSignature[2] = {0xFF, 0x0A};
        // Even a WSI-sized .jxl keeps its codestream in a handful of partial
        // boxes; the cap only exists so a hostile file cannot spin the walk.
        constexpr uint32_t kMaxBoxes = 4096;
        // The SizeHeader sits in the first few bytes of the codestream. Reading a
        // bounded prefix keeps PROBE away from the bulk of the file.
        constexpr size_t kMaxHeaderBytes = 4096;
        // Contract ceiling on a single level's width/height (design §9).
        constexpr uint32_t kMaxDimension = 1u << 30;
        // JPEG XL's DC step keeps one sample per 8x8 block, so the 1/8 level is
        // the only reduced resolution a codestream can produce without decoding
        // the AC groups (§13.4).
        constexpr uint32_t kDcFootprint = 8;

        constexpr uint32_t MakeType(char a, char b, char c, char d)
        {
            return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
                (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
                (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8) |
                static_cast<uint32_t>(static_cast<uint8_t>(d));
        }

        constexpr uint32_t kTypeSignature = MakeType('J', 'X', 'L', ' ');
        constexpr uint32_t kTypeLevel = MakeType('j', 'x', 'l', 'l');
        constexpr uint32_t kTypeCodestream = MakeType('j', 'x', 'l', 'c');
        constexpr uint32_t kTypePartial = MakeType('j', 'x', 'l', 'p');

        uint32_t ReadBe32(const uint8_t* p)
        {
            return (static_cast<uint32_t>(p[0]) << 24) |
                (static_cast<uint32_t>(p[1]) << 16) |
                (static_cast<uint32_t>(p[2]) << 8) |
                static_cast<uint32_t>(p[3]);
        }

        uint64_t ReadBe64(const uint8_t* p)
        {
            return (static_cast<uint64_t>(ReadBe32(p)) << 32) |
                static_cast<uint64_t>(ReadBe32(p + 4));
        }

        std::string DescribeType(uint32_t type)
        {
            std::string text(4, ' ');
            for (int i = 0; i < 4; ++i)
            {
                const uint8_t c = static_cast<uint8_t>((type >> (24 - 8 * i)) & 0xFF);
                text[static_cast<size_t>(i)] =
                    (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '?';
            }
            return text;
        }

        struct PartialBox
        {
            uint32_t index = 0;
            bool last = false;
            uint64_t offset = 0;
            uint64_t size = 0;
        };

        // One box header: 8 bytes, promoted to 16 by `largesize` when size32 == 1,
        // and running to EOF when size32 == 0. Every length is checked against the
        // remaining file before it is used, so a lying box fails the walk instead
        // of producing an out-of-range range (design §9).
        bool ReadBoxHeader(FileReader& file, uint64_t offset, uint32_t& type,
            uint64_t& payload_offset, uint64_t& payload_size, uint64_t& next_offset,
            std::string& error)
        {
            const uint64_t file_size = file.Size();
            if (offset > file_size || file_size - offset < 8)
            {
                error = "JPEG XL box header is truncated at offset " +
                    std::to_string(offset);
                return false;
            }
            uint8_t header[8];
            if (!file.ReadAt(offset, header, 8, error))
                return false;
            const uint32_t size32 = ReadBe32(header);
            type = ReadBe32(header + 4);
            uint64_t header_bytes = 8;
            uint64_t size = size32;
            if (size32 == 1)
            {
                if (file_size - offset < 16)
                {
                    error = "JPEG XL box largesize is truncated at offset " +
                        std::to_string(offset);
                    return false;
                }
                uint8_t large[8];
                if (!file.ReadAt(offset + 8, large, 8, error))
                    return false;
                size = ReadBe64(large);
                header_bytes = 16;
            }
            else if (size32 == 0)
            {
                // The last box may declare "to end of file".
                size = file_size - offset;
            }
            if (size < header_bytes)
            {
                error = "JPEG XL box " + DescribeType(type) +
                    " declares a length shorter than its header";
                return false;
            }
            payload_offset = offset + header_bytes;
            payload_size = size - header_bytes;
            if (payload_size > file_size - payload_offset)
            {
                error = "JPEG XL box " + DescribeType(type) +
                    " runs past the end of the file";
                return false;
            }
            next_offset = payload_offset + payload_size;
            return true;
        }

        // SizeHeader's U32 elements pick a bit width with a two-bit selector and
        // store the value biased by one (`U32(BitsOffset(n,1), ...)` in 18181-1).
        // Reading only the first distribution would misparse every image wider
        // than 512.
        uint32_t ReadSizeValue(LsbBitReader& bits)
        {
            const uint32_t selector = bits.ReadBits(2);
            static const int kWidths[4] = {9, 13, 18, 30};
            const uint32_t value = bits.ReadBits(kWidths[selector & 3u]);
            return value + 1u;
        }

        // SizeHeader (18181-1 A.4): the only header field PROBE needs, because
        // geometry alone decides the level table and the tile grid. The `small`
        // form stores multiples of eight; the general form stores the size itself.
        //
        // The codestream is LSB-first: the bit read first is the least
        // significant bit of the value, so this must not be the MSB-first reader
        // the HEVC/AV1 parsers share. Parsing `FF 0A 05 08 ...` (what libjxl
        // writes for a 40x24 lossless image) the other way round happens to
        // succeed and yields 121x81 with ratio 3:2 — a wrong geometry, not an
        // error.
        IvpStatus ParseSizeHeader(const std::vector<uint8_t>& prefix,
            uint32_t& width, uint32_t& height, std::string& error)
        {
            if (prefix.size() < 2 ||
                std::memcmp(prefix.data(), kCodestreamSignature, 2) != 0)
            {
                error = "JPEG XL codestream does not start with its signature";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            LsbBitReader bits(prefix.data() + 2, prefix.size() - 2);
            const bool small = bits.ReadFlag();
            uint64_t height_value = 0;
            if (small)
            {
                height_value = (static_cast<uint64_t>(bits.ReadBits(5)) + 1u) * 8u;
            }
            else
            {
                height_value = ReadSizeValue(bits);
            }
            const uint32_t ratio = bits.ReadBits(3);
            if (!bits.Valid())
            {
                error = "JPEG XL SizeHeader is truncated";
                return IVP_STATUS_PLUGIN_ERROR;
            }

            uint64_t width_value = 0;
            if (ratio == 0)
            {
                width_value = small
                    ? (static_cast<uint64_t>(bits.ReadBits(5)) + 1u) * 8u
                    : ReadSizeValue(bits);
                if (!bits.Valid())
                {
                    error = "JPEG XL SizeHeader is truncated";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
            }
            else
            {
                // Width is implied by the declared aspect ratio; the table and the
                // floor-of-product rule are 18181-1's (and libjxl's
                // FixedAspectRatios).
                static const uint32_t kRatioNum[8] = {0, 1, 12, 4, 3, 16, 5, 2};
                static const uint32_t kRatioDen[8] = {0, 1, 10, 3, 2, 9, 4, 1};
                width_value = height_value * kRatioNum[ratio] / kRatioDen[ratio];
            }

            if (width_value == 0 || height_value == 0)
            {
                error = "JPEG XL SizeHeader declares an empty image";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (width_value > kMaxDimension || height_value > kMaxDimension)
            {
                error = "JPEG XL declares an unsupported image size";
                return IVP_STATUS_UNSUPPORTED;
            }
            width = static_cast<uint32_t>(width_value);
            height = static_cast<uint32_t>(height_value);
            return IVP_STATUS_OK;
        }

        // Fills `prefix` with the head of the codestream, walking the boxes only
        // as far as needed: a jxlc/jxlp container starts its codestream after the
        // ftyp/jxll/jxlc headers, not at byte 0.
        bool ReadCodestreamPrefix(FileReader& file,
            const std::vector<JxlCodestreamRange>& ranges, std::vector<uint8_t>& prefix,
            std::string& error)
        {
            prefix.clear();
            prefix.reserve(kMaxHeaderBytes);
            for (const JxlCodestreamRange& range : ranges)
            {
                if (prefix.size() >= kMaxHeaderBytes)
                    break;
                const size_t want = static_cast<size_t>(std::min<uint64_t>(
                    range.size, kMaxHeaderBytes - prefix.size()));
                if (want == 0)
                    continue;
                std::vector<uint8_t> chunk;
                if (!file.ReadVector(range.offset, want, chunk, error))
                    return false;
                prefix.insert(prefix.end(), chunk.begin(), chunk.end());
            }
            return true;
        }
    } // namespace

    IvpStatus ProbeJpegXl(FileReader& file, const uint8_t* head, size_t head_size,
        JpegXlInfo& out, std::string& error)
    {
        JpegXlInfo info;
        std::vector<PartialBox> partials;
        bool have_single = false;

        const bool container = head_size >= 12 &&
            std::memcmp(head, kContainerSignature, 12) == 0;
        if (container)
        {
            info.container = true;
            uint64_t offset = 12;
            uint32_t boxes = 0;
            while (offset < file.Size())
            {
                if (++boxes > kMaxBoxes)
                {
                    error = "JPEG XL container declares too many boxes";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                uint32_t type = 0;
                uint64_t payload_offset = 0;
                uint64_t payload_size = 0;
                uint64_t next_offset = 0;
                if (!ReadBoxHeader(file, offset, type, payload_offset,
                        payload_size, next_offset, error))
                {
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (type == kTypeLevel)
                {
                    if (payload_size != 1)
                    {
                        error = "JPEG XL level box must hold exactly one byte";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    uint8_t level = 0;
                    if (!file.ReadAt(payload_offset, &level, 1, error))
                        return IVP_STATUS_IO_ERROR;
                    if (level != 5 && level != 10)
                    {
                        error = "JPEG XL level box declares level " +
                            std::to_string(static_cast<unsigned>(level));
                        return IVP_STATUS_UNSUPPORTED;
                    }
                    info.level = level;
                }
                else if (type == kTypeCodestream)
                {
                    if (have_single || !partials.empty())
                    {
                        error = "JPEG XL container mixes jxlc with another "
                                "codestream box";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    if (payload_size == 0)
                    {
                        error = "JPEG XL jxlc box is empty";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    have_single = true;
                    info.codestream.push_back({payload_offset, payload_size});
                }
                else if (type == kTypePartial)
                {
                    if (have_single || info.codestream.size() > 1)
                    {
                        error = "JPEG XL container mixes jxlp with another "
                                "codestream box";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    if (payload_size < 4)
                    {
                        error = "JPEG XL partial codestream box is too short for "
                                "its index";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    uint8_t raw[4];
                    if (!file.ReadAt(payload_offset, raw, 4, error))
                        return IVP_STATUS_IO_ERROR;
                    const uint32_t packed = ReadBe32(raw);
                    PartialBox part;
                    part.index = packed & 0x7FFFFFFFu;
                    part.last = (packed & 0x80000000u) != 0;
                    part.offset = payload_offset + 4;
                    part.size = payload_size - 4;
                    partials.push_back(part);
                }
                offset = next_offset;
            }

            if (!partials.empty())
            {
                std::sort(partials.begin(), partials.end(),
                    [](const PartialBox& a, const PartialBox& b)
                    { return a.index < b.index; });
                uint32_t last_flagged = 0;
                for (size_t i = 0; i < partials.size(); ++i)
                {
                    if (partials[i].index != i)
                    {
                        error = "JPEG XL partial codestream indexes are not "
                                "contiguous from zero";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    if (partials[i].last)
                        ++last_flagged;
                }
                if (last_flagged != 1 || !partials.back().last)
                {
                    error = "JPEG XL partial codestreams do not mark exactly one "
                            "final box";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                info.codestream.clear();
                for (const PartialBox& part : partials)
                {
                    if (part.size != 0)
                        info.codestream.push_back({part.offset, part.size});
                }
            }
            if (info.codestream.empty())
            {
                error = "JPEG XL container has no codestream box";
                return IVP_STATUS_UNSUPPORTED;
            }
        }
        else if (head_size >= 2 &&
            std::memcmp(head, kCodestreamSignature, 2) == 0)
        {
            info.codestream.push_back({0, file.Size()});
        }
        else
        {
            error = "no JPEG XL container signature or codestream marker";
            return IVP_STATUS_UNSUPPORTED;
        }

        for (const JxlCodestreamRange& range : info.codestream)
            info.codestream_bytes += range.size;

        std::vector<uint8_t> prefix;
        if (!ReadCodestreamPrefix(file, info.codestream, prefix, error))
            return IVP_STATUS_IO_ERROR;
        const IvpStatus status =
            ParseSizeHeader(prefix, info.width, info.height, error);
        if (status != IVP_STATUS_OK)
            return status;
        if (info.width == 0 || info.height == 0)
        {
            error = "JPEG XL SizeHeader declares an empty image";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        out = std::move(info);
        return IVP_STATUS_OK;
    }

    namespace
    {
        class JpegXlAdapter : public FormatAdapter
        {
        public:
            JpegXlAdapter(std::shared_ptr<FileReader> file, BackendSet* backends,
                const JpegXlInfo& info)
                : file_(std::move(file)), backends_(backends),
                codestream_(info.codestream), codestream_bytes_(info.codestream_bytes)
            {
                // Level 0 is the codestream's own geometry. The bit depth lives in
                // the codestream's ImageMetadata, which is not parsed yet; 8-bit is
                // the default form and the backend confirms the real one when it
                // yields pixels.
                LevelInfo full;
                full.width = info.width;
                full.height = info.height;
                full.tile_width = 0;
                full.tile_height = 0;
                full.tiles_x = 0;
                full.tiles_y = 0;
                full.format = IVP_FORMAT_RGBA8;
                full.compression = IVP_LOAD_CODEC_JPEG_XL;
                full.codec_profile = 0;
                full.flags = IVP_LOAD_LEVEL_NO_RANDOM_ACCESS;
                levels_.push_back(full);

                // Level 1 is the DC step: every 8x8 block keeps one sample, so the
                // codestream already carries this resolution and reaching it never
                // entropy-decodes the AC groups (§13.4). Not a preview frame — the
                // codestream's own `PreviewHeader` is a separate, optional image —
                // but it is the level a zoomed-out viewport should ask for.
                if (info.width >= kDcFootprint && info.height >= kDcFootprint)
                {
                    LevelInfo dc = full;
                    dc.width = (info.width + kDcFootprint - 1) / kDcFootprint;
                    dc.height = (info.height + kDcFootprint - 1) / kDcFootprint;
                    dc.flags |= IVP_LOAD_LEVEL_RESOLUTION_LEVELS;
                    levels_.front().flags |= IVP_LOAD_LEVEL_RESOLUTION_LEVELS;
                    levels_.push_back(dc);
                }
            }

            uint32_t Container() const override
            {
                return IVP_LOAD_CONTAINER_JPEGXL;
            }
            uint32_t SourceFlags() const override
            {
                return IVP_LOAD_SOURCE_SINGLE_BLOCK |
                    IVP_LOAD_SOURCE_NO_RANDOM_ACCESS;
            }
            const char* FormatName() const override { return "JPEG XL"; }
            uint32_t LevelCount() const override
            {
                return static_cast<uint32_t>(levels_.size());
            }
            const LevelInfo& Level(uint32_t index) const override
            {
                return levels_[index];
            }
            bool IsSingleBlock() const override { return true; }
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
                return true;
            }
            bool GetTileLocation(uint32_t level, uint32_t plane, uint32_t tx,
                uint32_t ty, TileLocation& out, std::string& error) override
            {
                (void)plane;
                if (level >= levels_.size() || tx != 0 || ty != 0)
                {
                    error = "single-block image only has tile (0, 0)";
                    return false;
                }
                out.offset = 0;
                out.size = file_->Size();
                return true;
            }
            IvpStatus DecodeTile(uint32_t level, uint32_t tx, uint32_t ty,
                uint32_t format, uint64_t max_pixels, DecodedTile& out,
                std::string& error) override;
            uint64_t FileSize() const override { return file_->Size(); }

        private:
            std::shared_ptr<FileReader> file_;
            BackendSet* backends_ = nullptr;
            std::vector<JxlCodestreamRange> codestream_;
            uint64_t codestream_bytes_ = 0;
            std::vector<LevelInfo> levels_;
        };

        IvpStatus JpegXlAdapter::DecodeTile(uint32_t level, uint32_t tx,
            uint32_t ty, uint32_t format, uint64_t max_pixels, DecodedTile& out,
            std::string& error)
        {
            if (level >= levels_.size() || tx != 0 || ty != 0)
            {
                error = "single-block image only has tile (0, 0)";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const LevelInfo& target_level = levels_[level];
            const uint64_t limit = max_pixels != 0 ? max_pixels
                                                   : kDefaultMaxTilePixels;
            // libjxl fills a full-resolution raster even for the DC step, so both
            // levels are bounded by the codestream's own pixel count: the DC level
            // saves decode work, never the buffer.
            if (static_cast<uint64_t>(levels_.front().width) *
                    levels_.front().height > limit)
            {
                error = "JPEG XL image exceeds the full-decode pixel budget";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            if (backends_ == nullptr ||
                !backends_->CanDecodePixels(IVP_LOAD_CODEC_JPEG_XL))
            {
                error = "JPEG XL decoder is not built in this configuration";
                return IVP_STATUS_UNSUPPORTED;
            }
            const uint32_t target =
                format == IVP_FORMAT_UNKNOWN ? target_level.format : format;
            if (!IsSupportedOutputFormat(target))
            {
                error = "requested output format is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (codestream_bytes_ > kMaxSingleImageBytes)
            {
                error = "JPEG XL codestream is too large to decode in one piece";
                return IVP_STATUS_OUT_OF_MEMORY;
            }

            // jxlp containers split the codestream into boxes; the decoder wants
            // the concatenation, so the pieces are joined here rather than
            // teaching the backend about container layout.
            std::vector<uint8_t> bytes;
            bytes.reserve(static_cast<size_t>(codestream_bytes_));
            for (const JxlCodestreamRange& range : codestream_)
            {
                std::vector<uint8_t> chunk;
                if (!file_->ReadVector(range.offset, range.size, chunk, error))
                    return IVP_STATUS_IO_ERROR;
                bytes.insert(bytes.end(), chunk.begin(), chunk.end());
            }

            DecodeBlockRequest request;
            request.codec = IVP_LOAD_CODEC_JPEG_XL;
            request.data = bytes.data();
            request.size = bytes.size();
            request.width = target_level.width;
            request.height = target_level.height;
            request.target_format = target;
            request.resolution_reduction =
                level == 0 ? 0 : kJpegXlDcReduction;
            DecodedTile decoded;
            const IvpStatus status =
                backends_->DecodePixels(request, decoded, error);
            if (status != IVP_STATUS_OK)
                return status;
            if (decoded.width != target_level.width ||
                decoded.height != target_level.height ||
                decoded.format != target)
            {
                error = "decoded JPEG XL geometry or format disagrees with its "
                        "SizeHeader";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            out = std::move(decoded);
            out.source_bytes = bytes.size();
            return IVP_STATUS_OK;
        }
    } // namespace

    IvpStatus CreateJpegXlAdapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error)
    {
        if (file == nullptr)
        {
            error = "JPEG XL source is missing a file reader";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        const uint64_t probe_size = std::min<uint64_t>(file->Size(), 4096);
        std::vector<uint8_t> head;
        if (!file->ReadVector(0, probe_size, head, error))
            return IVP_STATUS_IO_ERROR;
        JpegXlInfo info;
        const IvpStatus status =
            ProbeJpegXl(*file, head.data(), head.size(), info, error);
        if (status != IVP_STATUS_OK)
            return status;
        // No backend check here: PROBE must still report geometry when the
        // decoder is missing, exactly like JPEG 2000. DecodeTile answers
        // UNSUPPORTED in that case instead of faking pixels.
        out = std::make_unique<JpegXlAdapter>(file, backends, info);
        return IVP_STATUS_OK;
    }
} // namespace imageloader
