#include "format_tiff.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

#include "backend_select.h"
#include "decoder_backend.h"
#include "format_jpeg2000.h"
#include "imageloader/loader_contract.h"
#include "pixel_format.h"

namespace imageloader
{
    namespace
    {
        constexpr uint64_t kMaxTagBytes = 64ull * 1024ull * 1024ull;
        constexpr uint64_t kMaxIndexEntries = 64ull * 1024ull * 1024ull;
        constexpr uint64_t kMaxCompressedTileBytes = 512ull * 1024ull * 1024ull;
        constexpr uint32_t kMaxIfds = 4096;
        // A stripped TIFF has no pyramid, so one strip is the smallest unit the
        // file itself can decode. The in-memory levels built on top of it reuse
        // that unit: each coarse tile decodes whole source strips, which caps the
        // working set at one strip plus one output band.
        constexpr uint64_t kSyntheticStripBudget = 64ull * 1024ull * 1024ull;
        constexpr uint32_t kSyntheticMaxShift = 3;
        constexpr uint32_t kSyntheticMinDimension = 256;
        // SVS writes a short text header and OME-TIFF repeats the whole XML on
        // every page, so the description tag is read with its own ceiling.
        constexpr uint64_t kMaxDescriptionBytes = 1024ull * 1024ull;

        uint16_t Read16(const uint8_t* p, bool big_endian)
        {
            if (big_endian)
                return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
            return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
        }

        uint32_t Read32(const uint8_t* p, bool big_endian)
        {
            if (big_endian)
                return (static_cast<uint32_t>(p[0]) << 24) |
                    (static_cast<uint32_t>(p[1]) << 16) |
                    (static_cast<uint32_t>(p[2]) << 8) | p[3];
            return static_cast<uint32_t>(p[0]) |
                (static_cast<uint32_t>(p[1]) << 8) |
                (static_cast<uint32_t>(p[2]) << 16) |
                (static_cast<uint32_t>(p[3]) << 24);
        }

        uint64_t Read64(const uint8_t* p, bool big_endian)
        {
            if (big_endian)
            {
                return (static_cast<uint64_t>(Read32(p, true)) << 32) |
                    Read32(p + 4, true);
            }
            return static_cast<uint64_t>(Read32(p, false)) |
                (static_cast<uint64_t>(Read32(p + 4, false)) << 32);
        }

        void Write16(uint8_t* p, uint16_t v, bool big_endian)
        {
            if (big_endian)
            {
                p[0] = static_cast<uint8_t>(v >> 8);
                p[1] = static_cast<uint8_t>(v & 0xffu);
            }
            else
            {
                p[0] = static_cast<uint8_t>(v & 0xffu);
                p[1] = static_cast<uint8_t>(v >> 8);
            }
        }

        uint32_t TypeSize(uint16_t type)
        {
            switch (type)
            {
            case 1: case 2: case 6: case 7: return 1;
            case 3: case 8: return 2;
            case 4: case 9: case 11: case 13: return 4;
            case 5: case 10: case 12: case 16: case 17: case 18: return 8;
            default: return 0;
            }
        }

        bool Contains(const std::string& text, const char* needle)
        {
            return text.find(needle) != std::string::npos;
        }

        size_t SkipSpace(const std::string& text)
        {
            size_t i = 0;
            while (i < text.size() && (text[i] == ' ' || text[i] == '\t' ||
                                          text[i] == '\r' || text[i] == '\n'))
                ++i;
            return i;
        }

        bool StartsWithNoCase(const std::string& text, const char* prefix)
        {
            const size_t start = SkipSpace(text);
            size_t i = 0;
            while (prefix[i] != '\0')
            {
                if (start + i >= text.size())
                    return false;
                char a = text[start + i];
                char b = prefix[i];
                if (a >= 'A' && a <= 'Z')
                    a = static_cast<char>(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z')
                    b = static_cast<char>(b - 'A' + 'a');
                if (a != b)
                    return false;
                ++i;
            }
            return true;
        }

        bool IsUintType(uint16_t type)
        {
            return type == 1 || type == 3 || type == 4 || type == 13 ||
                type == 16 || type == 18;
        }

        struct TiffEntry
        {
            uint16_t tag = 0;
            uint16_t type = 0;
            uint64_t count = 0;
            uint8_t field[8] = {};
            uint32_t field_size = 4;
            bool big_endian = false;

            uint64_t ByteCount() const
            {
                const uint32_t element = TypeSize(type);
                if (element == 0 || count > UINT64_MAX / element)
                    return UINT64_MAX;
                return count * element;
            }
            bool IsInline() const { return ByteCount() <= field_size; }
            uint64_t ValueOffset() const
            {
                if (field_size == 8)
                    return Read64(field, big_endian);
                return Read32(field, big_endian);
            }
        };

        struct TiffLevel
        {
            LevelInfo info;
            uint32_t compression_tiff = 1;
            uint32_t photometric = 1;
            uint32_t samples = 1;
            uint32_t bits = 8;
            bool bits_uniform = true;
            bool bits_supported = true;
            uint32_t planar = 1;
            uint32_t predictor = 1;
            uint32_t fill_order = 1;
            uint32_t sample_format = 1;
            uint32_t rows_per_strip = 0;
            bool is_tiled = false;
            std::vector<uint16_t> extra_samples;
            std::vector<uint16_t> color_map;
            std::vector<uint8_t> jpeg_tables;
            // ImageDescription (tag 270): SVS writes its scanner header here and
            // OME-TIFF repeats the whole XML, so it is also how the pages of a
            // WSI file are told apart.
            std::string description;
            TiffEntry offsets_entry;
            TiffEntry counts_entry;
            bool has_counts = false;
            bool index_ready = false;
            std::vector<uint64_t> offsets;
            std::vector<uint64_t> counts;
            // Non-zero on levels the adapter builds in memory from source_level
            // (a power-of-two reduction). Such a level has no IFD, no tile
            // offsets and no byte counts, so it must never reach the index code.
            uint32_t synthetic_shift = 0;
            uint32_t source_level = 0;
            // Set when the directory came from a SubIFD, i.e. it is a reduced
            // level of the same page rather than another page of the file.
            bool from_sub_ifd = false;
        };

        class TiffAdapter : public FormatAdapter
        {
        public:
            TiffAdapter(std::shared_ptr<FileReader> file, bool big_tiff,
                bool big_endian, BackendSet* backends)
                : file_(std::move(file)), big_tiff_(big_tiff),
                  big_endian_(big_endian), backends_(backends)
            {
            }

            bool Parse(std::string& error);
            uint32_t Container() const override
            {
                return big_tiff_ ? IVP_LOAD_CONTAINER_BIGTIFF : IVP_LOAD_CONTAINER_TIFF;
            }
            uint32_t SourceFlags() const override { return source_flags_; }
            const char* FormatName() const override
            {
                return big_tiff_ ? "BigTIFF" : "TIFF";
            }
            uint32_t LevelCount() const override
            {
                return static_cast<uint32_t>(levels_.size());
            }
            const LevelInfo& Level(uint32_t index) const override
            {
                return levels_[index].info;
            }
            uint32_t PlaneCount(uint32_t level) const override
            {
                if (level >= levels_.size())
                    return 0;
                return levels_[level].planar == 2 ? levels_[level].samples : 1;
            }
            bool EnsureTileIndex(uint32_t level, std::string& error) override;
            bool GetTileLocation(uint32_t level, uint32_t plane, uint32_t tx,
                uint32_t ty, TileLocation& out, std::string& error) override;
            IvpStatus DecodeTile(uint32_t level, uint32_t tx, uint32_t ty,
                uint32_t format, uint64_t max_pixels, DecodedTile& out,
                std::string& error) override;
            uint64_t FileSize() const override { return file_->Size(); }

        private:
            // Callers hold index_mutex_; decoding itself stays outside the lock
            // so tiles can be decoded on several pool workers at once.
            bool EnsureTileIndexLocked(uint32_t level, std::string& error);

            bool ParseIfd(uint64_t offset, int depth, std::set<uint64_t>& visited,
                std::string& error);
            void AppendSyntheticLevels();
            void ClassifyPages();
            bool BuildLevel(const std::map<uint16_t, TiffEntry>& entries,
                TiffLevel& level, std::string& error);
            bool ReadUints(const TiffEntry& entry, std::vector<uint64_t>& out,
                std::string& error) const;
            bool ReadBytes(const TiffEntry& entry, std::vector<uint8_t>& out,
                std::string& error) const;
            static uint32_t MapFormat(const TiffLevel& level);
            IvpStatus DecodeJpegTile(TiffLevel& level, uint32_t level_index,
                uint32_t tx, uint32_t ty, uint32_t target_format,
                uint32_t actual_w, uint32_t actual_h, DecodedTile& out,
                std::string& error);
            IvpStatus DecodeJpeg2000Tile(TiffLevel& level, uint32_t level_index,
                uint32_t tx, uint32_t ty, uint32_t target_format,
                uint32_t actual_w, uint32_t actual_h, DecodedTile& out,
                std::string& error);
            IvpStatus DecodeRawPlane(TiffLevel& level, uint32_t level_index,
                uint32_t plane, uint32_t tx, uint32_t ty, uint32_t actual_w,
                uint32_t actual_h, std::vector<uint8_t>& raw,
                uint32_t& plane_w, uint32_t& plane_h, uint64_t& bytes_read,
                std::string& error);
            IvpStatus DecodeSyntheticTile(uint32_t level_index, uint32_t tx,
                uint32_t ty, uint32_t format, uint64_t max_pixels,
                DecodedTile& out, std::string& error);

            std::shared_ptr<FileReader> file_;
            bool big_tiff_ = false;
            bool big_endian_ = false;
            // Not owned: the Source outlives its adapter and owns the backend set.
            BackendSet* backends_ = nullptr;
            uint32_t source_flags_ = 0;
            std::vector<TiffLevel> levels_;
            uint32_t ifd_count_ = 0;
            // Directories reached through the IFD chain: SubIFDs are levels of one
            // page, chain entries are separate pages (SVS/OME-TIFF use both).
            uint32_t page_count_ = 0;
            mutable std::mutex index_mutex_;
        };

        bool TiffAdapter::ReadBytes(const TiffEntry& entry,
            std::vector<uint8_t>& out, std::string& error) const
        {
            const uint64_t total = entry.ByteCount();
            if (total == UINT64_MAX || total > kMaxTagBytes)
            {
                error = "TIFF tag is too large";
                return false;
            }
            if (total == 0)
            {
                out.clear();
                return true;
            }
            if (entry.IsInline())
            {
                out.assign(entry.field, entry.field + static_cast<size_t>(total));
                return true;
            }
            return file_->ReadVector(entry.ValueOffset(), total, out, error);
        }

        bool TiffAdapter::ReadUints(const TiffEntry& entry,
            std::vector<uint64_t>& out, std::string& error) const
        {
            if (!IsUintType(entry.type))
            {
                error = "TIFF tag has a non-integer type";
                return false;
            }
            const uint64_t total = entry.ByteCount();
            if (total == UINT64_MAX || total > kMaxTagBytes ||
                entry.count > kMaxIndexEntries)
            {
                error = "TIFF integer array is too large";
                return false;
            }
            if (entry.IsInline())
            {
                out.resize(static_cast<size_t>(entry.count));
                for (uint64_t i = 0; i < entry.count; ++i)
                {
                    const uint8_t* p = entry.field + i * TypeSize(entry.type);
                    switch (entry.type)
                    {
                    case 1: out[i] = p[0]; break;
                    case 3: out[i] = Read16(p, entry.big_endian); break;
                    case 4: case 13: out[i] = Read32(p, entry.big_endian); break;
                    default: out[i] = Read64(p, entry.big_endian); break;
                    }
                }
                return true;
            }
            std::vector<uint8_t> raw;
            if (!file_->ReadVector(entry.ValueOffset(), total, raw, error))
                return false;
            out.resize(static_cast<size_t>(entry.count));
            for (uint64_t i = 0; i < entry.count; ++i)
            {
                const uint8_t* p = raw.data() + i * TypeSize(entry.type);
                switch (entry.type)
                {
                case 1: out[i] = p[0]; break;
                case 3: out[i] = Read16(p, entry.big_endian); break;
                case 4: case 13: out[i] = Read32(p, entry.big_endian); break;
                default: out[i] = Read64(p, entry.big_endian); break;
                }
            }
            return true;
        }

        uint32_t TiffAdapter::MapFormat(const TiffLevel& level)
        {
            const bool sixteen = level.bits == 16;
            switch (level.photometric)
            {
            case 0:
            case 1:
                if (!level.bits_supported)
                    return IVP_FORMAT_UNKNOWN;
                return sixteen ? IVP_FORMAT_GRAY16 : IVP_FORMAT_GRAY8;
            case 2:
                if (!level.bits_supported)
                    return IVP_FORMAT_UNKNOWN;
                if (level.samples >= 4)
                    return sixteen ? IVP_FORMAT_RGBA16 : IVP_FORMAT_RGBA8;
                if (level.samples >= 3)
                    return sixteen ? IVP_FORMAT_RGB16 : IVP_FORMAT_RGB8;
                return IVP_FORMAT_UNKNOWN;
            case 3:
                return IVP_FORMAT_RGB8;
            case 5:
                return IVP_FORMAT_RGB8;
            case 6:
                return level.compression_tiff == 7 ? IVP_FORMAT_RGB8
                                                   : IVP_FORMAT_UNKNOWN;
            default:
                return IVP_FORMAT_UNKNOWN;
            }
        }

        bool TiffAdapter::BuildLevel(const std::map<uint16_t, TiffEntry>& entries,
            TiffLevel& level, std::string& error)
        {
            auto GetArray = [&](uint16_t tag, std::vector<uint64_t>& values) -> bool {
                auto it = entries.find(tag);
                if (it == entries.end())
                    return true;
                return ReadUints(it->second, values, error);
            };
            auto GetOne = [&](uint16_t tag, uint64_t& value, bool& present) -> bool {
                auto it = entries.find(tag);
                present = it != entries.end();
                if (!present)
                    return true;
                std::vector<uint64_t> values;
                if (!ReadUints(it->second, values, error))
                    return false;
                if (values.empty())
                {
                    error = "empty TIFF tag";
                    return false;
                }
                value = values[0];
                return true;
            };

            uint64_t width = 0;
            uint64_t height = 0;
            bool present = false;
            if (!GetOne(256, width, present))
                return false;
            if (!present)
                return false;
            if (!GetOne(257, height, present))
                return false;
            if (!present || width == 0 || height == 0 || width > UINT32_MAX ||
                height > UINT32_MAX)
            {
                error = "invalid TIFF image dimensions";
                return false;
            }

            uint64_t value = 0;
            if (!GetOne(254, value, present))
                return false;
            if (present && (value & 4u) != 0)
                return false;

            if (!GetOne(277, value, present))
                return false;
            level.samples = present ? static_cast<uint32_t>(value) : 1u;
            if (level.samples == 0 || level.samples > 16)
            {
                error = "invalid TIFF SamplesPerPixel";
                return false;
            }

            if (!GetOne(259, value, present))
                return false;
            level.compression_tiff = present ? static_cast<uint32_t>(value) : 1u;
            if (!GetOne(262, value, present))
                return false;
            level.photometric = present ? static_cast<uint32_t>(value) : 1u;
            if (level.photometric == 4)
                return false;
            if (!GetOne(284, value, present))
                return false;
            level.planar = present ? static_cast<uint32_t>(value) : 1u;
            if (level.planar != 1 && level.planar != 2)
            {
                error = "unsupported TIFF PlanarConfiguration";
                return false;
            }
            if (!GetOne(317, value, present))
                return false;
            level.predictor = present ? static_cast<uint32_t>(value) : 1u;
            if (!GetOne(266, value, present))
                return false;
            level.fill_order = present ? static_cast<uint32_t>(value) : 1u;
            if (!GetOne(339, value, present))
                return false;
            level.sample_format = present ? static_cast<uint32_t>(value) : 1u;

            std::vector<uint64_t> bits;
            if (!GetArray(258, bits))
                return false;
            if (bits.empty())
            {
                level.bits = 1;
                level.bits_supported = false;
                level.bits_uniform = true;
            }
            else
            {
                level.bits = static_cast<uint32_t>(bits[0]);
                level.bits_uniform = true;
                for (size_t i = 1; i < bits.size(); ++i)
                {
                    if (bits[i] != bits[0])
                        level.bits_uniform = false;
                }
                if (bits.size() == 1 && level.samples > 1)
                {
                    // A single BitsPerSample applies to every channel.
                }
                else if (bits.size() < level.samples)
                {
                    level.bits_uniform = false;
                }
                level.bits_supported = level.bits_uniform &&
                    (level.bits == 8 || level.bits == 16);
            }

            std::vector<uint64_t> extra;
            if (!GetArray(338, extra))
                return false;
            for (uint64_t e : extra)
                level.extra_samples.push_back(static_cast<uint16_t>(e));

            std::vector<uint64_t> color_map;
            if (!GetArray(320, color_map))
                return false;
            for (uint64_t c : color_map)
                level.color_map.push_back(static_cast<uint16_t>(c));

            auto jpeg_it = entries.find(347);
            if (jpeg_it != entries.end())
            {
                if (!ReadBytes(jpeg_it->second, level.jpeg_tables, error))
                    return false;
            }

            auto desc_it = entries.find(270);
            if (desc_it != entries.end() &&
                desc_it->second.ByteCount() <= kMaxDescriptionBytes)
            {
                std::vector<uint8_t> raw;
                if (!ReadBytes(desc_it->second, raw, error))
                    return false;
                level.description.assign(raw.begin(), raw.end());
                while (!level.description.empty() &&
                    (level.description.back() == '\0' ||
                        level.description.back() == '\r' ||
                        level.description.back() == '\n'))
                {
                    level.description.pop_back();
                }
            }

            uint64_t rows_per_strip = 0;
            if (!GetOne(278, rows_per_strip, present))
                return false;

            uint32_t tile_w = 0;
            uint32_t tile_h = 0;
            uint64_t tiles_x = 0;
            uint64_t tiles_y = 0;
            uint16_t offsets_tag = 0;
            uint16_t counts_tag = 0;

            auto tile_offsets_it = entries.find(324);
            if (tile_offsets_it != entries.end())
            {
                uint64_t tw = 0;
                uint64_t th = 0;
                if (!GetOne(322, tw, present) || !present ||
                    !GetOne(323, th, present) || !present || tw == 0 || th == 0 ||
                    tw > UINT32_MAX || th > UINT32_MAX)
                {
                    if (error.empty())
                        error = "invalid TIFF tile dimensions";
                    return false;
                }
                tile_w = static_cast<uint32_t>(tw);
                tile_h = static_cast<uint32_t>(th);
                tiles_x = (width + tile_w - 1) / tile_w;
                tiles_y = (height + tile_h - 1) / tile_h;
                level.is_tiled = true;
                offsets_tag = 324;
                counts_tag = 325;
                level.offsets_entry = tile_offsets_it->second;
            }
            else
            {
                auto strip_it = entries.find(273);
                if (strip_it == entries.end())
                    return false;
                tile_w = static_cast<uint32_t>(width);
                uint64_t rps = rows_per_strip == 0 ? height : rows_per_strip;
                if (rps > height)
                    rps = height;
                tile_h = static_cast<uint32_t>(rps);
                tiles_x = 1;
                tiles_y = (height + tile_h - 1) / tile_h;
                level.is_tiled = false;
                level.rows_per_strip = tile_h;
                offsets_tag = 273;
                counts_tag = 279;
                level.offsets_entry = strip_it->second;
            }

            if (tiles_x == 0 || tiles_y == 0 || tiles_x > UINT32_MAX ||
                tiles_y > UINT32_MAX || tiles_x > UINT32_MAX / tiles_y)
            {
                error = "TIFF tile grid is too large";
                return false;
            }
            const uint64_t planes = level.planar == 2 ? level.samples : 1u;
            const uint64_t blocks = tiles_x * tiles_y * planes;
            // Both the offset and byte-count tables are read with this bound, so
            // reject a grid that can never be indexed instead of reporting the
            // table as truncated later.
            if (blocks > kMaxIndexEntries)
            {
                error = "TIFF tile grid is too large";
                return false;
            }
            if (level.offsets_entry.count < blocks)
            {
                error = "TIFF tile offset table is truncated";
                return false;
            }
            auto counts_it = entries.find(counts_tag);
            if (counts_it != entries.end())
            {
                if (counts_it->second.count < blocks)
                {
                    error = "TIFF tile byte-count table is truncated";
                    return false;
                }
                level.counts_entry = counts_it->second;
                level.has_counts = true;
            }
            else if (level.compression_tiff != 1)
            {
                error = "TIFF tile byte counts are missing for a compressed image";
                return false;
            }

            level.info.width = static_cast<uint32_t>(width);
            level.info.height = static_cast<uint32_t>(height);
            level.info.tile_width = tile_w;
            level.info.tile_height = tile_h;
            level.info.tiles_x = static_cast<uint32_t>(tiles_x);
            level.info.tiles_y = static_cast<uint32_t>(tiles_y);
            level.info.compression = MapTiffCompression(level.compression_tiff);
            level.info.format = MapFormat(level);
            level.info.codec_profile = 0;
            level.info.flags = (level.compression_tiff == 7 &&
                                   level.bits == 8 && level.planar == 1)
                ? IVP_LOAD_LEVEL_HARDWARE_CANDIDATE
                : 0;
            return true;
        }

        bool TiffAdapter::ParseIfd(uint64_t first_offset, int depth,
            std::set<uint64_t>& visited, std::string& error)
        {
            uint64_t offset = first_offset;
            while (offset != 0)
            {
                if (ifd_count_ >= kMaxIfds)
                {
                    error = "too many TIFF directories";
                    return false;
                }
                if (!visited.insert(offset).second)
                    break;
                ++ifd_count_;
                if (offset >= file_->Size())
                {
                    error = "TIFF directory offset is past end of file";
                    return false;
                }
                const size_t count_size = big_tiff_ ? 8 : 2;
                const size_t entry_size = big_tiff_ ? 20 : 12;
                const size_t value_field_size = big_tiff_ ? 8 : 4;
                const size_t next_size = big_tiff_ ? 8 : 4;
                uint8_t count_buf[8] = {};
                if (!file_->ReadAt(offset, count_buf, count_size, error))
                    return false;
                const uint64_t count = big_tiff_
                    ? Read64(count_buf, big_endian_)
                    : Read16(count_buf, big_endian_);
                if (count > 4096)
                {
                    error = "TIFF directory has too many entries";
                    return false;
                }
                const uint64_t entries_offset = offset + count_size;
                if (count > (UINT64_MAX - entries_offset) / entry_size)
                {
                    error = "TIFF directory size overflows";
                    return false;
                }
                const uint64_t table_bytes = count * entry_size;
                const uint64_t next_offset_pos = entries_offset + table_bytes;
                if (next_offset_pos > file_->Size() ||
                    next_size > file_->Size() - next_offset_pos)
                {
                    error = "TIFF directory is truncated";
                    return false;
                }
                std::vector<uint8_t> table;
                if (!file_->ReadVector(entries_offset,
                        table_bytes + next_size, table, error))
                    return false;

                std::map<uint16_t, TiffEntry> entries;
                for (uint64_t i = 0; i < count; ++i)
                {
                    const uint8_t* p = table.data() + i * entry_size;
                    TiffEntry entry;
                    entry.tag = Read16(p, big_endian_);
                    entry.type = Read16(p + 2, big_endian_);
                    entry.count = big_tiff_ ? Read64(p + 4, big_endian_)
                                            : Read32(p + 4, big_endian_);
                    entry.field_size = static_cast<uint32_t>(value_field_size);
                    entry.big_endian = big_endian_;
                    const uint8_t* fp = p + (big_tiff_ ? 12 : 8);
                    std::memcpy(entry.field, fp, value_field_size);
                    entries.emplace(entry.tag, entry);
                }
                const uint8_t* next_ptr = table.data() + table_bytes;
                const uint64_t next_offset = big_tiff_
                    ? Read64(next_ptr, big_endian_)
                    : Read32(next_ptr, big_endian_);

                TiffLevel level;
                const bool usable = BuildLevel(entries, level, error);
                if (usable)
                {
                    level.from_sub_ifd = depth > 0;
                    levels_.push_back(std::move(level));
                }
                else if (!error.empty())
                {
                    // A malformed directory makes the whole index untrustworthy.
                    return false;
                }
                if (depth == 0)
                    ++page_count_;

                auto sub_it = entries.find(330);
                if (sub_it != entries.end() && depth < 8)
                {
                    std::vector<uint64_t> sub_offsets;
                    if (!ReadUints(sub_it->second, sub_offsets, error))
                        return false;
                    for (uint64_t sub : sub_offsets)
                    {
                        if (sub == 0)
                            continue;
                        if (!ParseIfd(sub, depth + 1, visited, error))
                            return false;
                    }
                }
                offset = next_offset;
            }
            return true;
        }

        bool TiffAdapter::Parse(std::string& error)
        {
            uint8_t header[16] = {};
            const size_t header_bytes = big_tiff_ ? 16 : 8;
            if (file_->Size() < header_bytes)
            {
                error = "TIFF header is truncated";
                return false;
            }
            if (!file_->ReadAt(0, header, header_bytes, error))
                return false;
            const uint64_t first = big_tiff_ ? Read64(header + 8, big_endian_)
                                             : Read32(header + 4, big_endian_);
            if (first == 0 || first >= file_->Size())
            {
                error = "TIFF first directory offset is invalid";
                return false;
            }
            std::set<uint64_t> visited;
            if (!ParseIfd(first, 0, visited, error))
                return false;
            if (levels_.empty())
            {
                if (error.empty())
                    error = "TIFF contains no readable image directories";
                return false;
            }
            ClassifyPages();
            if (page_count_ > 1)
                source_flags_ |= IVP_LOAD_SOURCE_MULTI_PAGE;
            std::stable_sort(levels_.begin(), levels_.end(),
                [](const TiffLevel& a, const TiffLevel& b) {
                    const uint64_t pa = static_cast<uint64_t>(a.info.width) * a.info.height;
                    const uint64_t pb = static_cast<uint64_t>(b.info.width) * b.info.height;
                    return pa > pb;
                });
            if (levels_.size() > 1)
            {
                source_flags_ |= IVP_LOAD_SOURCE_NATIVE_PYRAMID;
                for (size_t i = 1; i < levels_.size(); ++i)
                {
                    levels_[i].info.flags |= IVP_LOAD_LEVEL_NATIVE_PYRAMID;
                    levels_[i].info.flags &= ~IVP_LOAD_LEVEL_HARDWARE_CANDIDATE;
                }
            }
            else
            {
                AppendSyntheticLevels();
            }
            return true;
        }

        void TiffAdapter::ClassifyPages()
        {
            if (levels_.empty())
                return;
            bool svs = false;
            bool ome = false;
            for (const TiffLevel& level : levels_)
            {
                if (Contains(level.description, "Aperio") ||
                    Contains(level.description, "|AppMag"))
                {
                    svs = true;
                }
                if (Contains(level.description, "<OME ") ||
                    Contains(level.description, "<OME>"))
                {
                    ome = true;
                }
            }
            // A plain multi-page TIFF is a document scan: every page is a level
            // the host may want, so nothing is filtered without a WSI marker.
            if (!svs && !ome)
                return;

            size_t largest = 0;
            uint64_t largest_area = 0;
            for (size_t i = 0; i < levels_.size(); ++i)
            {
                const uint64_t area = static_cast<uint64_t>(levels_[i].info.width) *
                    levels_[i].info.height;
                if (area > largest_area)
                {
                    largest_area = area;
                    largest = i;
                }
            }

            std::set<std::pair<uint32_t, uint32_t>> seen_sizes;
            std::vector<TiffLevel> kept;
            kept.reserve(levels_.size());
            for (size_t i = 0; i < levels_.size(); ++i)
            {
                TiffLevel& level = levels_[i];
                if (i == largest)
                {
                    // The baseline image is never filtered away, whatever its
                    // description says.
                    seen_sizes.insert({level.info.width, level.info.height});
                    kept.push_back(std::move(level));
                    continue;
                }
                if (svs)
                {
                    // SVS adds a slide label and a macro shot as ordinary pages.
                    // Keeping them would hand the host a "coarsest level" whose
                    // content is a barcode label instead of tissue.
                    if (StartsWithNoCase(level.description, "label") ||
                        StartsWithNoCase(level.description, "macro") ||
                        StartsWithNoCase(level.description, "thumbnail"))
                    {
                        continue;
                    }
                }
                if (ome && !seen_sizes.insert({level.info.width, level.info.height})
                                .second)
                {
                    // OME-TIFF writes one IFD per plane, so a planed RGB level
                    // repeats at the same geometry. Channels cannot be merged
                    // through this contract yet, so the first plane wins.
                    continue;
                }
                kept.push_back(std::move(level));
            }
            levels_ = std::move(kept);
        }

        void TiffAdapter::AppendSyntheticLevels()
        {
            // Only the single-directory, strip-based case is worth bridging: a
            // tiled file already random-accesses at a small grain, a planar file
            // would need every plane recombined per level, and an unsupported
            // pixel format has no decodable source to average.
            // Copied by value: appending reallocates levels_ and would dangle a
            // reference into it while the loop still reads the base geometry.
            const TiffLevel base = levels_[0];
            if (base.is_tiled || base.rows_per_strip == 0 || base.planar == 2)
                return;
            if (base.info.tiles_x != 1)
                return;
            if (!IsSupportedOutputFormat(base.info.format))
                return;
            if (base.info.compression == IVP_LOAD_CODEC_UNKNOWN)
                return;
            const uint32_t bpp = FormatBytesPerPixel(base.info.format);
            if (bpp == 0)
                return;
            // Every coarse tile decodes at least one full source strip, so refuse
            // to build levels that could never be served inside the budget.
            if (static_cast<uint64_t>(base.info.width) * base.info.tile_height *
                    bpp > kSyntheticStripBudget)
                return;

            for (uint32_t shift = 1; shift <= kSyntheticMaxShift; ++shift)
            {
                const uint32_t factor = 1u << shift;
                const uint32_t width = (base.info.width + factor - 1) / factor;
                const uint32_t height = (base.info.height + factor - 1) / factor;
                if (width < kSyntheticMinDimension || height < kSyntheticMinDimension)
                    break;
                TiffLevel level;
                level.info.width = width;
                level.info.height = height;
                level.info.tile_width = width;
                level.info.tile_height = std::max(1u, base.info.tile_height / factor);
                level.info.tiles_x = 1;
                level.info.tiles_y =
                    (height + level.info.tile_height - 1) / level.info.tile_height;
                level.info.format = base.info.format;
                level.info.compression = base.info.compression;
                // Denormalised from the source: a reduced level is computed here,
                // so it is neither a file level nor a hardware candidate.
                level.info.flags = 0;
                level.compression_tiff = base.compression_tiff;
                level.photometric = base.photometric;
                level.samples = base.samples;
                level.bits = base.bits;
                level.bits_uniform = true;
                level.bits_supported = true;
                level.planar = 1;
                level.rows_per_strip = level.info.tile_height;
                level.index_ready = true;
                level.synthetic_shift = shift;
                level.source_level = 0;
                levels_.push_back(std::move(level));
            }
        }

        bool TiffAdapter::EnsureTileIndex(uint32_t level_index, std::string& error)
        {
            std::lock_guard<std::mutex> lock(index_mutex_);
            return EnsureTileIndexLocked(level_index, error);
        }

        bool TiffAdapter::EnsureTileIndexLocked(uint32_t level_index,
            std::string& error)
        {
            if (level_index >= levels_.size())
            {
                error = "level index out of range";
                return false;
            }
            TiffLevel& level = levels_[level_index];
            if (level.synthetic_shift != 0)
            {
                // Built in memory: there is nothing in the file to index.
                level.index_ready = true;
                return true;
            }
            if (level.index_ready)
                return true;
            const uint64_t blocks = static_cast<uint64_t>(level.info.tiles_x) *
                level.info.tiles_y * (level.planar == 2 ? level.samples : 1u);
            if (!ReadUints(level.offsets_entry, level.offsets, error))
                return false;
            if (level.offsets.size() < blocks)
            {
                error = "TIFF tile offset table is truncated";
                return false;
            }
            level.offsets.resize(static_cast<size_t>(blocks));
            if (level.has_counts)
            {
                if (!ReadUints(level.counts_entry, level.counts, error))
                    return false;
                if (level.counts.size() < blocks)
                {
                    error = "TIFF tile byte-count table is truncated";
                    return false;
                }
                level.counts.resize(static_cast<size_t>(blocks));
            }
            else
            {
                level.counts.resize(static_cast<size_t>(blocks));
                const uint32_t channels = level.planar == 2 ? 1u : level.samples;
                const uint64_t bps = level.bits / 8;
                for (uint32_t ty = 0; ty < level.info.tiles_y; ++ty)
                {
                    const uint32_t rows = level.is_tiled
                        ? level.info.tile_height
                        : std::min(level.info.tile_height,
                              level.info.height - ty * level.info.tile_height);
                    const uint64_t bytes = static_cast<uint64_t>(level.info.tile_width) *
                        rows * channels * bps;
                    for (uint32_t p = 0; p < (level.planar == 2 ? level.samples : 1u); ++p)
                    {
                        const size_t idx = static_cast<size_t>(
                            (static_cast<uint64_t>(p) * level.info.tiles_x *
                                level.info.tiles_y) +
                            static_cast<uint64_t>(ty) * level.info.tiles_x);
                        for (uint32_t tx = 0; tx < level.info.tiles_x; ++tx)
                            level.counts[idx + tx] = bytes;
                    }
                }
            }
            level.index_ready = true;
            return true;
        }

        bool TiffAdapter::GetTileLocation(uint32_t level_index, uint32_t plane,
            uint32_t tx, uint32_t ty, TileLocation& out, std::string& error)
        {
            std::lock_guard<std::mutex> lock(index_mutex_);
            if (level_index >= levels_.size())
            {
                error = "level index out of range";
                return false;
            }
            if (levels_[level_index].synthetic_shift != 0)
            {
                error = "synthetic TIFF level has no file location";
                return false;
            }
            if (!EnsureTileIndexLocked(level_index, error))
                return false;
            const TiffLevel& level = levels_[level_index];
            if (tx >= level.info.tiles_x || ty >= level.info.tiles_y)
            {
                error = "tile coordinate out of range";
                return false;
            }
            const uint32_t planes = level.planar == 2 ? level.samples : 1u;
            if (plane >= planes)
            {
                error = "plane index out of range";
                return false;
            }
            uint64_t idx = static_cast<uint64_t>(ty) * level.info.tiles_x + tx;
            if (level.planar == 2)
            {
                idx += static_cast<uint64_t>(plane) * level.info.tiles_x *
                    level.info.tiles_y;
            }
            out.offset = level.offsets[static_cast<size_t>(idx)];
            out.size = level.counts[static_cast<size_t>(idx)];
            return true;
        }

        void ApplyHorizontalPredictor(std::vector<uint8_t>& raw, uint32_t width,
            uint32_t height, uint32_t channels, uint32_t bytes_per_sample,
            bool big_endian)
        {
            const size_t row_bytes = static_cast<size_t>(width) * channels *
                bytes_per_sample;
            for (uint32_t y = 0; y < height; ++y)
            {
                uint8_t* row = raw.data() + static_cast<size_t>(y) * row_bytes;
                const size_t samples = static_cast<size_t>(width) * channels;
                if (bytes_per_sample == 1)
                {
                    for (size_t i = channels; i < samples; ++i)
                        row[i] = static_cast<uint8_t>(row[i] + row[i - channels]);
                }
                else
                {
                    for (size_t i = channels; i < samples; ++i)
                    {
                        const size_t off = i * 2u;
                        const size_t prev = (i - channels) * 2u;
                        const uint16_t v = static_cast<uint16_t>(
                            Read16(row + off, big_endian) +
                            Read16(row + prev, big_endian));
                        Write16(row + off, v, big_endian);
                    }
                }
            }
        }

        IvpStatus TiffAdapter::DecodeRawPlane(TiffLevel& level,
            uint32_t level_index, uint32_t plane, uint32_t tx, uint32_t ty,
            uint32_t actual_w, uint32_t actual_h, std::vector<uint8_t>& raw,
            uint32_t& plane_w, uint32_t& plane_h, uint64_t& bytes_read,
            std::string& error)
        {
            (void)level_index;
            TileLocation loc;
            if (!GetTileLocation(level_index, plane, tx, ty, loc, error))
                return IVP_STATUS_PLUGIN_ERROR;
            const uint32_t channels = level.planar == 2 ? 1u : level.samples;
            const uint32_t bps = level.bits / 8u;
            const uint32_t decode_w = level.is_tiled ? level.info.tile_width
                                                     : level.info.width;
            const uint32_t decode_h = level.is_tiled ? level.info.tile_height
                                                     : actual_h;
            const uint64_t full_bytes = static_cast<uint64_t>(decode_w) * decode_h *
                channels * bps;
            const uint64_t actual_bytes = static_cast<uint64_t>(actual_w) * actual_h *
                channels * bps;
            if (full_bytes > kMaxTileBytes || actual_bytes > kMaxTileBytes)
            {
                error = "tile is too large to decode";
                return IVP_STATUS_OUT_OF_MEMORY;
            }

            std::vector<uint8_t> compressed;
            if (loc.size == 0)
            {
                raw.assign(static_cast<size_t>(full_bytes), 0);
                plane_w = decode_w;
                plane_h = decode_h;
            }
            else
            {
                if (loc.size > kMaxCompressedTileBytes)
                {
                    error = "compressed tile is too large";
                    return IVP_STATUS_OUT_OF_MEMORY;
                }
                if (!file_->ReadVector(loc.offset, loc.size, compressed, error))
                    return IVP_STATUS_IO_ERROR;
                bytes_read += loc.size;
                const size_t min_expected = static_cast<size_t>(
                    std::min(full_bytes, actual_bytes));
                // The adapter located the block; decompression is the backend's
                // job, with §7.1 fallback to the CPU reference path inside.
                DecodeBlockRequest request;
                request.codec = level.info.compression;
                request.data = compressed.data();
                request.size = compressed.size();
                request.width = decode_w;
                request.height = decode_h;
                request.expected_limit = static_cast<size_t>(full_bytes);
                request.min_expected = min_expected;
                const IvpStatus st = backends_ != nullptr
                    ? backends_->DecodeBytes(request, raw, error)
                    : DecodeTiffBlock(level.compression_tiff, compressed.data(),
                        compressed.size(), static_cast<size_t>(full_bytes),
                        min_expected, raw, error);
                if (st != IVP_STATUS_OK)
                    return st;
                if (raw.size() != full_bytes && raw.size() != actual_bytes)
                {
                    error = "decoded tile byte count does not match geometry";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (raw.size() == full_bytes)
                {
                    plane_w = decode_w;
                    plane_h = decode_h;
                }
                else
                {
                    plane_w = actual_w;
                    plane_h = actual_h;
                }
            }

            if (level.fill_order != 1)
            {
                error = "unsupported TIFF FillOrder";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (level.sample_format != 1 && level.sample_format != 0)
            {
                error = "unsupported TIFF SampleFormat (only unsigned integers)";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (level.predictor == 2)
            {
                ApplyHorizontalPredictor(raw, plane_w, plane_h, channels, bps,
                    big_endian_);
            }
            else if (level.predictor != 1)
            {
                error = "unsupported TIFF Predictor " +
                    std::to_string(level.predictor);
                return IVP_STATUS_UNSUPPORTED;
            }
            return IVP_STATUS_OK;
        }

        IvpStatus TiffAdapter::DecodeJpegTile(TiffLevel& level,
            uint32_t level_index, uint32_t tx, uint32_t ty,
            uint32_t target_format, uint32_t actual_w, uint32_t actual_h,
            DecodedTile& out, std::string& error)
        {
            if (level.planar != 1)
            {
                error = "planar JPEG-compressed TIFF is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            TileLocation loc;
            if (!GetTileLocation(level_index, 0, tx, ty, loc, error))
                return IVP_STATUS_PLUGIN_ERROR;
            std::vector<uint8_t> compressed;
            if (loc.size == 0)
            {
                const uint32_t bpp = FormatBytesPerPixel(target_format);
                out.width = actual_w;
                out.height = actual_h;
                out.format = target_format;
                out.stride = actual_w * bpp;
                out.pixels.assign(static_cast<size_t>(out.stride) * actual_h, 0);
                return IVP_STATUS_OK;
            }
            if (loc.size > kMaxCompressedTileBytes)
            {
                error = "compressed tile is too large";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            if (!file_->ReadVector(loc.offset, loc.size, compressed, error))
                return IVP_STATUS_IO_ERROR;
            out.source_bytes += loc.size;

            if (backends_ == nullptr)
            {
                error = "decode backend set is missing";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            // JPEG tiles are the codec a hardware backend takes over, so the
            // adapter hands over the located block and stops caring how it is
            // decoded; BackendSet keeps the CPU reference path as the fallback.
            DecodeBlockRequest request;
            request.codec = IVP_LOAD_CODEC_JPEG;
            request.data = compressed.data();
            request.size = compressed.size();
            request.tables = level.jpeg_tables.empty() ? nullptr
                                                       : &level.jpeg_tables;
            request.width = actual_w;
            request.height = actual_h;
            request.target_format = target_format;
            DecodedTile decoded;
            const IvpStatus st = backends_->DecodePixels(request, decoded, error);
            if (st != IVP_STATUS_OK)
                return st;
            // Bytes already read with the block location must survive the swap.
            decoded.source_bytes += out.source_bytes;
            out = std::move(decoded);
            return IVP_STATUS_OK;
        }

        IvpStatus TiffAdapter::DecodeJpeg2000Tile(TiffLevel& level,
            uint32_t level_index, uint32_t tx, uint32_t ty,
            uint32_t target_format, uint32_t actual_w, uint32_t actual_h,
            DecodedTile& out, std::string& error)
        {
            if (level.planar != 1)
            {
                error = "planar JPEG 2000 TIFF is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            TileLocation loc;
            if (!GetTileLocation(level_index, 0, tx, ty, loc, error))
                return IVP_STATUS_PLUGIN_ERROR;
            std::vector<uint8_t> compressed;
            if (loc.size == 0)
            {
                const uint32_t bpp = FormatBytesPerPixel(target_format);
                out.width = actual_w;
                out.height = actual_h;
                out.format = target_format;
                out.stride = actual_w * bpp;
                out.pixels.assign(static_cast<size_t>(out.stride) * actual_h, 0);
                return IVP_STATUS_OK;
            }
            if (loc.size > kMaxCompressedTileBytes)
            {
                error = "compressed tile is too large";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            if (!file_->ReadVector(loc.offset, loc.size, compressed, error))
                return IVP_STATUS_IO_ERROR;
            out.source_bytes += loc.size;

            if (backends_ == nullptr)
            {
                error = "decode backend set is missing";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            // The tile payload is usually a whole JP2/JPH file: locate its
            // codestream instead of handing box headers to the decoder.
            Jpeg2000Payload payload;
            IvpStatus status = LocateJpeg2000Payload(compressed.data(),
                compressed.size(), payload, error);
            if (status != IVP_STATUS_OK)
                return status;
            if (payload.width != 0 && payload.height != 0 &&
                (payload.width != actual_w || payload.height != actual_h))
            {
                error = "JPEG 2000 tile codestream is " +
                    std::to_string(payload.width) + "x" +
                    std::to_string(payload.height) + ", declared " +
                    std::to_string(actual_w) + "x" + std::to_string(actual_h);
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const uint32_t codec = payload.ht ? IVP_LOAD_CODEC_HTJ2K
                                              : IVP_LOAD_CODEC_JPEG2000;
            if (!backends_->CanDecodePixels(codec))
            {
                error = payload.ht
                    ? "HTJ2K decoding backend is not built in this configuration"
                    : "JPEG 2000 decoding backend is not built in this configuration";
                return IVP_STATUS_UNSUPPORTED;
            }

            DecodeBlockRequest request;
            request.codec = codec;
            request.data = compressed.data() + payload.offset;
            request.size = static_cast<size_t>(payload.size);
            request.width = actual_w;
            request.height = actual_h;
            request.target_format = target_format;
            // Each TIFF tile is its own codestream with a single tile and no
            // resolution reduction; the container tiles are the random access unit.
            request.resolution_reduction = 0;
            request.tile_index = 0;
            // Aperio's 33003 is sYCC, and the compression tag is where that is
            // declared: the tile's own JP2 header usually carries no `colr`, and
            // decoding the samples as RGB would shift every colour. The tag alone
            // is not enough though — a file that still declares RGB photometric
            // keeps RGB samples — so the two have to agree before a transform is
            // applied.
            request.colour_space = level.compression_tiff == 33003 &&
                    level.photometric == 6
                ? kDecodeColourSycc
                : payload.colour_space;
            DecodedTile decoded;
            status = backends_->DecodePixels(request, decoded, error);
            if (status != IVP_STATUS_OK)
                return status;
            decoded.source_bytes += out.source_bytes;
            out = std::move(decoded);
            return IVP_STATUS_OK;
        }

        IvpStatus TiffAdapter::DecodeTile(uint32_t level_index, uint32_t tx,
            uint32_t ty, uint32_t format, uint64_t max_pixels, DecodedTile& out,
            std::string& error)
        {
            if (level_index >= levels_.size())
            {
                error = "level index out of range";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            TiffLevel& level = levels_[level_index];
            if (level.synthetic_shift != 0)
                return DecodeSyntheticTile(level_index, tx, ty, format,
                    max_pixels, out, error);
            if (tx >= level.info.tiles_x || ty >= level.info.tiles_y)
            {
                error = "tile coordinate out of range";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint32_t actual_w = std::min(level.info.tile_width,
                level.info.width - tx * level.info.tile_width);
            const uint32_t actual_h = std::min(level.info.tile_height,
                level.info.height - ty * level.info.tile_height);
            const uint64_t limit = max_pixels != 0 ? max_pixels
                                                   : kDefaultMaxTilePixels;
            if (static_cast<uint64_t>(actual_w) * actual_h > limit)
            {
                error = "tile exceeds max_tile_pixels";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint32_t expected_format = level.info.format;
            uint32_t target_format = format == IVP_FORMAT_UNKNOWN ? expected_format
                                                                  : format;
            if (target_format == IVP_FORMAT_UNKNOWN)
            {
                error = "TIFF level has no supported native pixel format";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (!IsSupportedOutputFormat(target_format))
            {
                error = "requested output format is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (level.info.compression == IVP_LOAD_CODEC_UNKNOWN)
            {
                error = "unsupported TIFF compression " +
                    std::to_string(level.compression_tiff);
                return IVP_STATUS_UNSUPPORTED;
            }
            if (!level.bits_supported)
            {
                error = "unsupported TIFF BitsPerSample (only uniform 8 or 16)";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (!IsSupportedOutputFormat(expected_format) &&
                level.info.compression != IVP_LOAD_CODEC_JPEG &&
                level.info.compression != IVP_LOAD_CODEC_JPEG2000)
            {
                error = "TIFF photometric interpretation is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }

            out = DecodedTile{};
            const auto start = std::chrono::steady_clock::now();
            IvpStatus status = IVP_STATUS_OK;
            if (level.info.compression == IVP_LOAD_CODEC_JPEG)
            {
                status = DecodeJpegTile(level, level_index, tx, ty,
                    target_format, actual_w, actual_h, out, error);
            }
            else if (level.info.compression == IVP_LOAD_CODEC_JPEG2000)
            {
                status = DecodeJpeg2000Tile(level, level_index, tx, ty,
                    target_format, actual_w, actual_h, out, error);
            }
            else
            {
                const uint32_t planes = level.planar == 2 ? level.samples : 1u;
                std::vector<std::vector<uint8_t>> raw_planes(planes);
                uint32_t plane_w = 0;
                uint32_t plane_h = 0;
                uint64_t bytes_read = 0;
                for (uint32_t p = 0; p < planes; ++p)
                {
                    uint32_t pw = 0;
                    uint32_t ph = 0;
                    status = DecodeRawPlane(level, level_index, p, tx, ty,
                        actual_w, actual_h, raw_planes[p], pw, ph, bytes_read,
                        error);
                    if (status != IVP_STATUS_OK)
                        break;
                    if (p == 0)
                    {
                        plane_w = pw;
                        plane_h = ph;
                    }
                    else if (pw != plane_w || ph != plane_h)
                    {
                        error = "planar TIFF tiles have mismatched geometry";
                        status = IVP_STATUS_PLUGIN_ERROR;
                        break;
                    }
                }
                if (status == IVP_STATUS_OK)
                {
                    const uint32_t bps = level.bits / 8u;
                    std::vector<uint8_t> raw;
                    if (planes > 1)
                    {
                        raw.resize(static_cast<size_t>(plane_w) * plane_h *
                            level.samples * bps);
                        for (uint32_t y = 0; y < plane_h; ++y)
                        {
                            for (uint32_t x = 0; x < plane_w; ++x)
                            {
                                const size_t pixel = static_cast<size_t>(y) * plane_w + x;
                                for (uint32_t p = 0; p < planes; ++p)
                                {
                                    const uint8_t* src = raw_planes[p].data() +
                                        pixel * bps;
                                    uint8_t* dst = raw.data() +
                                        (pixel * level.samples + p) * bps;
                                    std::memcpy(dst, src, bps);
                                }
                            }
                        }
                    }
                    else
                    {
                        raw = std::move(raw_planes[0]);
                    }

                    const uint32_t samples = level.samples;
                    const uint32_t bpp = FormatBytesPerPixel(target_format);
                    out.width = actual_w;
                    out.height = actual_h;
                    out.format = target_format;
                    out.stride = actual_w * bpp;
                    out.pixels.assign(static_cast<size_t>(out.stride) * actual_h, 0);
                    const uint32_t palette_count = level.bits <= 16
                        ? (1u << level.bits)
                        : 0u;
                    for (uint32_t y = 0; y < actual_h; ++y)
                    {
                        uint8_t* row = out.pixels.data() +
                            static_cast<size_t>(y) * out.stride;
                        for (uint32_t x = 0; x < actual_w; ++x)
                        {
                            auto sample_raw = [&](uint32_t c) -> uint32_t {
                                const size_t off = (static_cast<size_t>(y) * plane_w + x) *
                                    samples * bps + static_cast<size_t>(c) * bps;
                                if (off + bps > raw.size())
                                    return 0;
                                return bps == 1 ? raw[off]
                                                : Read16(raw.data() + off, big_endian_);
                            };
                            auto sample16 = [&](uint32_t c) -> uint16_t {
                                const uint32_t v = sample_raw(c);
                                return bps == 1
                                    ? static_cast<uint16_t>(v * 257u)
                                    : static_cast<uint16_t>(v);
                            };
                            Rgba16 p{};
                            switch (level.photometric)
                            {
                            case 0:
                            case 1:
                            {
                                uint16_t g = sample16(0);
                                if (level.photometric == 0)
                                    g = static_cast<uint16_t>(65535u - g);
                                const uint16_t a = samples >= 2 ? sample16(1) : 65535u;
                                p = {g, g, g, a};
                                break;
                            }
                            case 2:
                            {
                                p.r = sample16(0);
                                p.g = sample16(1);
                                p.b = sample16(2);
                                p.a = samples >= 4 ? sample16(3) : 65535u;
                                break;
                            }
                            case 3:
                            {
                                if (palette_count == 0 ||
                                    level.color_map.size() <
                                        static_cast<size_t>(palette_count) * 3u)
                                {
                                    error = "TIFF palette color map is missing or short";
                                    return IVP_STATUS_PLUGIN_ERROR;
                                }
                                const uint32_t idx = sample_raw(0);
                                if (idx >= palette_count)
                                {
                                    error = "TIFF palette index out of range";
                                    return IVP_STATUS_PLUGIN_ERROR;
                                }
                                p.r = level.color_map[idx];
                                p.g = level.color_map[palette_count + idx];
                                p.b = level.color_map[2u * palette_count + idx];
                                p.a = 65535u;
                                break;
                            }
                            case 5:
                            {
                                if (samples < 4)
                                {
                                    error = "CMYK TIFF needs four samples per pixel";
                                    return IVP_STATUS_PLUGIN_ERROR;
                                }
                                const uint32_t c = sample16(0);
                                const uint32_t m = sample16(1);
                                const uint32_t yy = sample16(2);
                                const uint32_t k = sample16(3);
                                p.r = static_cast<uint16_t>(
                                    (65535u - c) * (65535u - k) / 65535u);
                                p.g = static_cast<uint16_t>(
                                    (65535u - m) * (65535u - k) / 65535u);
                                p.b = static_cast<uint16_t>(
                                    (65535u - yy) * (65535u - k) / 65535u);
                                p.a = 65535u;
                                break;
                            }
                            default:
                                error = "TIFF photometric interpretation is not supported";
                                return IVP_STATUS_UNSUPPORTED;
                            }
                            WriteRgba16(target_format, row, x, p);
                        }
                    }
                    out.source_bytes = bytes_read;
                }
            }
            if (status == IVP_STATUS_OK)
            {
                const auto end = std::chrono::steady_clock::now();
                out.decode_us = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        end - start).count());
            }
            return status;
        }

        // A synthesised level is a power-of-two reduction of a level whose tiles
        // are strips. One coarse tile therefore maps onto a fixed band of source
        // strips, and the band is box-filtered while it streams, so only one
        // source strip and one output band are resident at a time.
        IvpStatus TiffAdapter::DecodeSyntheticTile(uint32_t level_index,
            uint32_t tx, uint32_t ty, uint32_t format, uint64_t max_pixels,
            DecodedTile& out, std::string& error)
        {
            const TiffLevel& level = levels_[level_index];
            if (level.source_level >= levels_.size())
            {
                error = "synthetic TIFF level has no source level";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const TiffLevel& source = levels_[level.source_level];
            if (source.synthetic_shift != 0)
            {
                error = "synthetic TIFF level points at another synthetic level";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const uint32_t factor = 1u << level.synthetic_shift;
            if (tx >= level.info.tiles_x || ty >= level.info.tiles_y)
            {
                error = "tile coordinate out of range";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint32_t actual_w = std::min(level.info.tile_width,
                level.info.width - tx * level.info.tile_width);
            const uint32_t actual_h = std::min(level.info.tile_height,
                level.info.height - ty * level.info.tile_height);
            const uint64_t limit = max_pixels != 0 ? max_pixels
                                                   : kDefaultMaxTilePixels;
            if (static_cast<uint64_t>(actual_w) * actual_h > limit)
            {
                error = "tile exceeds max_tile_pixels";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint32_t target_format = format == IVP_FORMAT_UNKNOWN
                ? level.info.format
                : format;
            if (!IsSupportedOutputFormat(target_format))
            {
                error = "requested output format is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            const LevelInfo& src = source.info;
            if (src.width == 0 || src.height == 0 || src.tile_height == 0)
            {
                error = "synthetic TIFF source level has no strips";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const uint32_t bpp = FormatBytesPerPixel(target_format);
            const uint32_t src_strip_h = src.tile_height;
            const uint64_t src_x0 = static_cast<uint64_t>(tx) *
                level.info.tile_width * factor;
            const uint32_t y0 = ty * level.info.tile_height * factor;
            if (y0 >= src.height)
            {
                error = "tile coordinate out of range";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint32_t y1 = std::min(src.height, y0 + actual_h * factor);

            // The right and bottom edges cover fewer source pixels, so the
            // divisor of the box filter is a per-column count times the number of
            // accumulated rows.
            std::vector<uint32_t> col_count(actual_w, 1);
            for (uint32_t ox = 0; ox < actual_w; ++ox)
            {
                const uint64_t cx = src_x0 + static_cast<uint64_t>(ox) * factor;
                if (cx < src.width)
                {
                    col_count[ox] = static_cast<uint32_t>(
                        std::min<uint64_t>(factor, src.width - cx));
                }
            }

            out = DecodedTile{};
            out.width = actual_w;
            out.height = actual_h;
            out.format = target_format;
            out.stride = actual_w * bpp;
            out.pixels.assign(static_cast<size_t>(out.stride) * actual_h, 0);

            std::vector<uint64_t> accum(static_cast<size_t>(actual_w) * 4u, 0);
            uint32_t accum_rows = 0;
            uint32_t out_row = 0;
            uint64_t bytes_read = 0;
            const auto start = std::chrono::steady_clock::now();
            const uint32_t first_strip = y0 / src_strip_h;
            const uint32_t last_strip = (y1 + src_strip_h - 1) / src_strip_h;
            for (uint32_t strip_index = first_strip;
                strip_index < last_strip && out_row < actual_h; ++strip_index)
            {
                DecodedTile strip;
                std::string strip_error;
                // Recursion is one level deep by construction: source_level is
                // always a file directory, never a synthesised one.
                const IvpStatus status = DecodeTile(level.source_level, 0,
                    strip_index, src.format, 0, strip, strip_error);
                if (status != IVP_STATUS_OK)
                {
                    error = strip_error.empty()
                        ? "synthetic TIFF source strip failed"
                        : strip_error;
                    return status;
                }
                bytes_read += strip.source_bytes;
                const uint32_t strip_y0 = strip_index * src_strip_h;
                const uint32_t row_begin = std::max(y0, strip_y0);
                const uint32_t row_end = std::min(y1, strip_y0 + strip.height);
                for (uint32_t y = row_begin; y < row_end; ++y)
                {
                    const uint32_t in_strip = y - strip_y0;
                    for (uint32_t ox = 0; ox < actual_w; ++ox)
                    {
                        const uint64_t cx = src_x0 +
                            static_cast<uint64_t>(ox) * factor;
                        if (cx >= src.width)
                            break;
                        uint64_t* a = accum.data() + static_cast<size_t>(ox) * 4u;
                        for (uint32_t k = 0; k < col_count[ox]; ++k)
                        {
                            Rgba16 pixel{};
                            if (!ReadRgba16(strip,
                                    static_cast<uint32_t>(cx) + k, in_strip,
                                    pixel))
                            {
                                error = "synthetic TIFF source strip is short";
                                return IVP_STATUS_PLUGIN_ERROR;
                            }
                            a[0] += pixel.r;
                            a[1] += pixel.g;
                            a[2] += pixel.b;
                            a[3] += pixel.a;
                        }
                    }
                    // Flush on a completed block, or on the last source row when
                    // the level height is not a whole multiple of the reduction.
                    if (++accum_rows == factor || y + 1 == y1)
                    {
                        uint8_t* row = out.pixels.data() +
                            static_cast<size_t>(out_row) * out.stride;
                        for (uint32_t ox = 0; ox < actual_w; ++ox)
                        {
                            const uint64_t n =
                                static_cast<uint64_t>(col_count[ox]) * accum_rows;
                            const uint64_t half = n / 2;
                            const uint64_t* a =
                                accum.data() + static_cast<size_t>(ox) * 4u;
                            Rgba16 pixel{};
                            pixel.r = static_cast<uint16_t>((a[0] + half) / n);
                            pixel.g = static_cast<uint16_t>((a[1] + half) / n);
                            pixel.b = static_cast<uint16_t>((a[2] + half) / n);
                            pixel.a = static_cast<uint16_t>((a[3] + half) / n);
                            WriteRgba16(target_format, row, ox, pixel);
                        }
                        std::fill(accum.begin(), accum.end(), uint64_t{0});
                        accum_rows = 0;
                        ++out_row;
                        if (out_row == actual_h)
                            break;
                    }
                }
            }
            if (out_row != actual_h)
            {
                error = "synthetic TIFF level geometry is inconsistent";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const auto end = std::chrono::steady_clock::now();
            out.decode_us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    end - start).count());
            out.source_bytes = bytes_read;
            return IVP_STATUS_OK;
        }
    } // namespace

    IvpStatus CreateTiffAdapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error)
    {
        uint8_t header[4] = {};
        if (file->Size() < 4 || !file->ReadAt(0, header, 4, error))
        {
            error = "TIFF header is truncated";
            return IVP_STATUS_IO_ERROR;
        }
        bool big_endian = false;
        if (header[0] == 'I' && header[1] == 'I')
            big_endian = false;
        else if (header[0] == 'M' && header[1] == 'M')
            big_endian = true;
        else
        {
            error = "not a TIFF file";
            return IVP_STATUS_UNSUPPORTED;
        }
        const uint16_t version = Read16(header + 2, big_endian);
        bool big_tiff = false;
        if (version == 42)
            big_tiff = false;
        else if (version == 43)
            big_tiff = true;
        else
        {
            error = "unsupported TIFF version";
            return IVP_STATUS_UNSUPPORTED;
        }
        if (big_tiff)
        {
            uint8_t big_header[16] = {};
            if (file->Size() < 16 || !file->ReadAt(0, big_header, 16, error))
            {
                error = "BigTIFF header is truncated";
                return IVP_STATUS_IO_ERROR;
            }
            const uint16_t offset_size = Read16(big_header + 4, big_endian);
            const uint16_t zero = Read16(big_header + 6, big_endian);
            if (offset_size != 8 || zero != 0)
            {
                error = "unsupported BigTIFF offset size";
                return IVP_STATUS_UNSUPPORTED;
            }
        }
        auto adapter = std::make_unique<TiffAdapter>(file, big_tiff, big_endian,
            backends);
        if (!adapter->Parse(error))
            return IVP_STATUS_PLUGIN_ERROR;
        out = std::move(adapter);
        return IVP_STATUS_OK;
    }
} // namespace imageloader
