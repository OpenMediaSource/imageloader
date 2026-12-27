#include "format_isobmff.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "backend_select.h"
#include "bit_reader.h"
#include "decoder_backend.h"
#include "file_reader.h"
#include "hevc_headers.h"
#include "imageloader/loader_contract.h"
#include "pixel_format.h"

namespace imageloader
{
    namespace
    {
        constexpr uint64_t kMaxMetaBoxBytes = 16ull * 1024ull * 1024ull;
        constexpr uint64_t kMaxLeafBoxBytes = 8ull * 1024ull * 1024ull;
        constexpr uint64_t kMaxConfigBytes = 1ull * 1024ull * 1024ull;
        constexpr uint64_t kMaxGridPayloadBytes = 4ull * 1024ull * 1024ull;
        constexpr uint32_t kMaxBoxDepth = 8;
        constexpr uint32_t kMaxBoxes = 8192;
        constexpr uint32_t kMaxItems = 4096;
        constexpr uint32_t kMaxExtents = 1024;
        constexpr uint32_t kMaxProperties = 1024;
        constexpr uint32_t kMaxGridCells = 65536;
        constexpr uint32_t kMaxDimension = 65536;
        constexpr uint32_t kMaxReferences = 65536;
        constexpr size_t kMaxStringBytes = 4096;

        struct Box
        {
            uint32_t type = 0;
            uint64_t offset = 0;
            uint64_t size = 0;
            uint64_t payload_offset = 0;
            uint64_t payload_size = 0;
        };

        struct Extent
        {
            uint64_t offset = 0;
            uint64_t length = 0;
        };

        struct ItemRecord
        {
            uint32_t id = 0;
            std::string type;
            std::string name;
            bool protected_item = false;
            bool has_iloc = false;
            uint8_t construction_method = 0;
            uint64_t base_offset = 0;
            std::vector<Extent> extents;
        };

        struct Property
        {
            uint32_t type = 0;
            uint64_t payload_offset = 0;
            uint64_t payload_size = 0;
        };

        struct ItemProps
        {
            bool has_ispe = false;
            uint32_t width = 0;
            uint32_t height = 0;
            bool has_pixi = false;
            uint32_t pixi_channels = 0;
            uint32_t pixi_max_bits = 0;
            bool has_transform = false;
            bool has_auxc = false;
            bool aux_alpha = false;
            bool has_colr = false;
        };

        struct HevcConfig
        {
            uint32_t length_size = 4;
            std::vector<std::vector<uint8_t>> parameter_sets;
            uint32_t width = 0;
            uint32_t height = 0;
            uint32_t bit_depth = 8;
        };

        struct Av1Config
        {
            uint32_t profile = 0;
            uint32_t level = 0;
            uint32_t tier = 0;
            uint32_t bit_depth = 8;
            bool monochrome = false;
            bool subsampling_x = false;
            bool subsampling_y = false;
            std::vector<uint8_t> config_obus;
        };

        struct ImageItem
        {
            uint32_t item_id = 0;
            uint32_t codec = IVP_LOAD_CODEC_UNKNOWN;
            std::string type;
            uint32_t width = 0;
            uint32_t height = 0;
            uint32_t bit_depth = 8;
            uint32_t format = IVP_FORMAT_RGBA8;
            std::vector<Extent> extents;
            uint64_t total_bytes = 0;
            bool has_transform = false;
            HevcConfig hevc;
            Av1Config av1;
        };

        struct GridInfo
        {
            uint32_t rows = 0;
            uint32_t cols = 0;
            uint32_t cell_w = 0;
            uint32_t cell_h = 0;
            uint32_t out_w = 0;
            uint32_t out_h = 0;
        };

        struct IlocEntry
        {
            uint8_t construction_method = 0;
            uint64_t base_offset = 0;
            std::vector<Extent> extents;
        };

        struct ParsedFile
        {
            uint32_t container = IVP_LOAD_CONTAINER_UNKNOWN;
            bool is_avif = false;
            bool has_ftyp = false;
            bool has_meta = false;
            bool has_pitm = false;
            bool has_idat = false;
            bool has_protection = false;
            bool has_moov = false;
            uint32_t primary_id = 0;
            uint64_t idat_offset = 0;
            uint64_t idat_size = 0;
            std::vector<ItemRecord> items;
            std::unordered_map<uint32_t, size_t> item_index;
            // iloc and iinf are independent children of meta and may appear in
            // either order; resolve them only after the whole file is parsed.
            std::unordered_map<uint32_t, IlocEntry> iloc_entries;
            std::vector<Property> properties;
            std::unordered_map<uint32_t, std::vector<uint32_t>> item_properties;
            std::unordered_map<uint32_t, std::vector<uint32_t>> dimg;
            std::unordered_map<uint32_t, std::vector<uint32_t>> auxl;
            // thmb goes the other way round: the thumbnail item refers to the
            // master image it belongs to, so the map is thumbnail -> masters.
            std::unordered_map<uint32_t, std::vector<uint32_t>> thmb;
        };

        uint16_t Read16(const uint8_t* p)
        {
            return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) |
                p[1]);
        }

        uint32_t Read32(const uint8_t* p)
        {
            return (static_cast<uint32_t>(p[0]) << 24) |
                (static_cast<uint32_t>(p[1]) << 16) |
                (static_cast<uint32_t>(p[2]) << 8) |
                static_cast<uint32_t>(p[3]);
        }

        uint64_t Read64(const uint8_t* p)
        {
            return (static_cast<uint64_t>(Read32(p)) << 32) |
                static_cast<uint64_t>(Read32(p + 4));
        }

        bool AddOverflow(uint64_t a, uint64_t b, uint64_t& out)
        {
            if (a > std::numeric_limits<uint64_t>::max() - b)
                return false;
            out = a + b;
            return true;
        }

        std::string FourCC(uint32_t type)
        {
            std::string out(4, '\0');
            out[0] = static_cast<char>((type >> 24) & 0xff);
            out[1] = static_cast<char>((type >> 16) & 0xff);
            out[2] = static_cast<char>((type >> 8) & 0xff);
            out[3] = static_cast<char>(type & 0xff);
            return out;
        }

        bool TypeIs(uint32_t type, const char* text)
        {
            return text != nullptr && text[0] == static_cast<char>((type >> 24) & 0xff) &&
                text[1] == static_cast<char>((type >> 16) & 0xff) &&
                text[2] == static_cast<char>((type >> 8) & 0xff) &&
                text[3] == static_cast<char>(type & 0xff);
        }

        bool TypeEquals(const std::string& type, const char* text)
        {
            return type.size() == 4 && std::memcmp(type.data(), text, 4) == 0;
        }

        std::string TypeName(const std::string& type)
        {
            if (type.size() != 4)
                return "<invalid>";
            return type;
        }

        class ByteCursor
        {
        public:
            ByteCursor(const uint8_t* data, size_t size)
                : data_(data), size_(size)
            {
            }

            bool Valid() const { return ok_; }
            size_t Remaining() const
            {
                return pos_ <= size_ ? size_ - pos_ : 0;
            }

            bool ReadU8(uint8_t& out)
            {
                if (!ok_ || Remaining() < 1)
                {
                    ok_ = false;
                    return false;
                }
                out = data_[pos_++];
                return true;
            }

            bool ReadU16(uint16_t& out)
            {
                if (!ok_ || Remaining() < 2)
                {
                    ok_ = false;
                    return false;
                }
                out = Read16(data_ + pos_);
                pos_ += 2;
                return true;
            }

            bool ReadU32(uint32_t& out)
            {
                if (!ok_ || Remaining() < 4)
                {
                    ok_ = false;
                    return false;
                }
                out = Read32(data_ + pos_);
                pos_ += 4;
                return true;
            }

            bool ReadU64(uint64_t& out)
            {
                if (!ok_ || Remaining() < 8)
                {
                    ok_ = false;
                    return false;
                }
                out = Read64(data_ + pos_);
                pos_ += 8;
                return true;
            }

            bool ReadTyped(uint32_t bytes, uint64_t& out)
            {
                if (bytes == 0)
                {
                    out = 0;
                    return true;
                }
                if (bytes == 2)
                {
                    uint16_t v = 0;
                    if (!ReadU16(v))
                        return false;
                    out = v;
                    return true;
                }
                if (bytes == 4)
                {
                    uint32_t v = 0;
                    if (!ReadU32(v))
                        return false;
                    out = v;
                    return true;
                }
                if (bytes == 8)
                    return ReadU64(out);
                ok_ = false;
                return false;
            }

            bool ReadBytes(size_t count, const uint8_t*& out)
            {
                if (!ok_ || count > Remaining())
                {
                    ok_ = false;
                    return false;
                }
                out = data_ + pos_;
                pos_ += count;
                return true;
            }

            bool Skip(size_t count)
            {
                const uint8_t* ignored = nullptr;
                return ReadBytes(count, ignored);
            }

            bool ReadCString(std::string& out)
            {
                if (!ok_)
                    return false;
                size_t start = pos_;
                while (pos_ < size_)
                {
                    if (data_[pos_] == 0)
                    {
                        if (pos_ - start > kMaxStringBytes)
                        {
                            ok_ = false;
                            return false;
                        }
                        out.assign(reinterpret_cast<const char*>(data_ + start),
                            pos_ - start);
                        ++pos_;
                        return true;
                    }
                    ++pos_;
                }
                ok_ = false;
                return false;
            }

            void Fail() { ok_ = false; }
            size_t Position() const { return pos_; }
            const uint8_t* Current() const
            {
                return pos_ <= size_ ? data_ + pos_ : data_ + size_;
            }

        private:
            const uint8_t* data_ = nullptr;
            size_t size_ = 0;
            size_t pos_ = 0;
            bool ok_ = true;
        };

        bool ForEachChildBox(FileReader& file, uint64_t start, uint64_t end,
            uint32_t depth, uint32_t& count,
            const std::function<bool(const Box&)>& callback, std::string& error);

        bool ReadBoxPayload(FileReader& file, const Box& box, uint64_t max_bytes,
            std::vector<uint8_t>& out, std::string& error)
        {
            if (box.payload_size > max_bytes)
            {
                error = "ISOBMFF box " + FourCC(box.type) + " is too large";
                return false;
            }
            out.clear();
            if (box.payload_size == 0)
                return true;
            if (!file.ReadVector(box.payload_offset, box.payload_size, out,
                    error))
            {
                return false;
            }
            return true;
        }

        bool ForEachChildBox(FileReader& file, uint64_t start, uint64_t end,
            uint32_t depth, uint32_t& count,
            const std::function<bool(const Box&)>& callback, std::string& error)
        {
            if (depth > kMaxBoxDepth)
            {
                error = "ISOBMFF box nesting is too deep";
                return false;
            }
            if (start > end || end > file.Size())
            {
                error = "ISOBMFF box range is outside the file";
                return false;
            }
            uint64_t pos = start;
            while (pos < end)
            {
                if (++count > kMaxBoxes)
                {
                    error = "ISOBMFF contains too many boxes";
                    return false;
                }
                if (end - pos < 8)
                {
                    error = "truncated ISOBMFF box header";
                    return false;
                }
                uint8_t header[16] = {};
                if (!file.ReadAt(pos, header, 8, error))
                    return false;
                const uint32_t size32 = Read32(header);
                uint32_t type = Read32(header + 4);
                uint64_t size = size32;
                uint64_t header_size = 8;
                if (size32 == 1)
                {
                    if (end - pos < 16)
                    {
                        error = "truncated ISOBMFF extended box header";
                        return false;
                    }
                    if (!file.ReadAt(pos, header, 16, error))
                        return false;
                    size = Read64(header + 8);
                    header_size = 16;
                }
                else if (size32 == 0)
                {
                    size = end - pos;
                }
                if (size < header_size || size > end - pos)
                {
                    error = "invalid size for ISOBMFF box " + FourCC(type);
                    return false;
                }
                Box box;
                box.type = type;
                box.offset = pos;
                box.size = size;
                box.payload_offset = pos + header_size;
                box.payload_size = size - header_size;
                if (!callback(box))
                    return false;
                pos += size;
            }
            return true;
        }

        bool ReadLeafPayload(FileReader& file, const Box& box, uint64_t max_bytes,
            std::vector<uint8_t>& out, std::string& error)
        {
            return ReadBoxPayload(file, box, max_bytes, out, error);
        }

        bool ParseFtyp(FileReader& file, const Box& box, ParsedFile& parsed,
            std::string& error)
        {
            std::vector<uint8_t> payload;
            if (!ReadBoxPayload(file, box, 65536, payload, error))
                return false;
            ByteCursor cursor(payload.data(), payload.size());
            const uint8_t* major = nullptr;
            if (!cursor.ReadBytes(4, major))
            {
                error = "ftyp box is truncated";
                return false;
            }
            uint32_t minor = 0;
            if (!cursor.ReadU32(minor))
            {
                error = "ftyp box is truncated";
                return false;
            }
            (void)minor;
            std::vector<std::string> brands;
            brands.emplace_back(reinterpret_cast<const char*>(major), 4);
            while (cursor.Remaining() >= 4)
            {
                const uint8_t* brand = nullptr;
                if (!cursor.ReadBytes(4, brand))
                    break;
                brands.emplace_back(reinterpret_cast<const char*>(brand), 4);
                if (brands.size() > 1024)
                {
                    error = "ftyp box lists too many brands";
                    return false;
                }
            }
            if (cursor.Remaining() != 0)
            {
                error = "ftyp compatible brands are not 4-byte aligned";
                return false;
            }

            auto is_sequence = [](const std::string& brand) {
                return brand == "avis" || brand == "msf1" ||
                    brand == "hevc" || brand == "hevx";
            };
            const std::string& major_brand = brands.front();
            for (const std::string& brand : brands)
            {
                if (is_sequence(brand))
                {
                    error = "ISOBMFF image sequences are not supported";
                    return false;
                }
            }
            bool avif = false;
            bool heif = false;
            for (const std::string& brand : brands)
            {
                if (brand == "avif")
                    avif = true;
                else if (brand == "heic" || brand == "heix" || brand == "mif1")
                    heif = true;
            }
            if (major_brand == "avif")
                avif = true;
            else if (major_brand == "heic" || major_brand == "heix")
                heif = true;
            else if (major_brand == "mif1" && !avif)
                heif = true;
            if (!avif && !heif)
            {
                error = "unsupported ftyp brand " + major_brand +
                    " (not AVIF or HEIF)";
                return false;
            }
            // AVIF is the more specific brand; a file that advertises it is
            // reported as AVIF even when mif1 is also listed.
            parsed.is_avif = avif;
            parsed.container = avif ? IVP_LOAD_CONTAINER_AVIF
                                    : IVP_LOAD_CONTAINER_HEIF;
            parsed.has_ftyp = true;
            return true;
        }

        bool ParseHdlr(FileReader& file, const Box& box, std::string& error)
        {
            std::vector<uint8_t> payload;
            if (!ReadBoxPayload(file, box, 4096, payload, error))
                return false;
            if (payload.size() < 12)
            {
                error = "hdlr box is truncated";
                return false;
            }
            if (std::memcmp(payload.data() + 8, "pict", 4) != 0)
            {
                error = "unsupported hdlr handler (expected pict)";
                return false;
            }
            return true;
        }

        bool ParsePitm(FileReader& file, const Box& box, ParsedFile& parsed,
            std::string& error)
        {
            std::vector<uint8_t> payload;
            if (!ReadBoxPayload(file, box, 16, payload, error))
                return false;
            if (payload.size() < 6)
            {
                error = "pitm box is truncated";
                return false;
            }
            const uint8_t version = payload[0];
            ByteCursor cursor(payload.data() + 4, payload.size() - 4);
            if (version == 0)
            {
                uint16_t id = 0;
                if (!cursor.ReadU16(id))
                {
                    error = "pitm box is truncated";
                    return false;
                }
                parsed.primary_id = id;
            }
            else if (version == 1)
            {
                uint32_t id = 0;
                if (!cursor.ReadU32(id))
                {
                    error = "pitm box is truncated";
                    return false;
                }
                parsed.primary_id = id;
            }
            else
            {
                error = "unsupported pitm version";
                return false;
            }
            parsed.has_pitm = true;
            return true;
        }

        bool ParseInfe(FileReader& file, const Box& box, ParsedFile& parsed,
            std::string& error)
        {
            std::vector<uint8_t> payload;
            if (!ReadBoxPayload(file, box, 65536, payload, error))
                return false;
            if (payload.size() < 12)
            {
                error = "infe box is truncated";
                return false;
            }
            const uint8_t version = payload[0];
            if (version != 2 && version != 3)
            {
                error = "unsupported infe version";
                return false;
            }
            ByteCursor cursor(payload.data() + 4, payload.size() - 4);
            uint32_t id = 0;
            if (version == 2)
            {
                uint16_t id16 = 0;
                if (!cursor.ReadU16(id16))
                {
                    error = "infe box is truncated";
                    return false;
                }
                id = id16;
            }
            else if (!cursor.ReadU32(id))
            {
                error = "infe box is truncated";
                return false;
            }
            uint16_t protection = 0;
            const uint8_t* type = nullptr;
            if (!cursor.ReadU16(protection) || !cursor.ReadBytes(4, type))
            {
                error = "infe box is truncated";
                return false;
            }
            std::string name;
            if (!cursor.ReadCString(name))
            {
                error = "infe item_name is truncated";
                return false;
            }
            if (parsed.item_index.find(id) != parsed.item_index.end())
            {
                error = "duplicate item ID " + std::to_string(id) +
                    " in iinf";
                return false;
            }
            if (parsed.items.size() >= kMaxItems)
            {
                error = "too many items in iinf";
                return false;
            }
            ItemRecord item;
            item.id = id;
            item.type.assign(reinterpret_cast<const char*>(type), 4);
            item.name = std::move(name);
            item.protected_item = protection != 0;
            parsed.item_index.emplace(id, parsed.items.size());
            parsed.items.push_back(std::move(item));
            return true;
        }

        bool ParseIinf(FileReader& file, const Box& box, ParsedFile& parsed,
            std::string& error)
        {
            std::vector<uint8_t> payload;
            if (!ReadBoxPayload(file, box, kMaxLeafBoxBytes, payload, error))
                return false;
            if (payload.size() < 6)
            {
                error = "iinf box is truncated";
                return false;
            }
            const uint8_t version = payload[0];
            if (version > 1)
            {
                error = "unsupported iinf version";
                return false;
            }
            ByteCursor cursor(payload.data() + 4, payload.size() - 4);
            uint32_t count = 0;
            if (version == 0)
            {
                uint16_t count16 = 0;
                if (!cursor.ReadU16(count16))
                {
                    error = "iinf box is truncated";
                    return false;
                }
                count = count16;
            }
            else
            {
                if (!cursor.ReadU32(count))
                {
                    error = "iinf box is truncated";
                    return false;
                }
            }
            if (count > kMaxItems)
            {
                error = "iinf declares too many items";
                return false;
            }
            const size_t header_pos = cursor.Position();
            uint64_t base = box.payload_offset + 4 + header_pos;
            const uint64_t end = box.payload_offset + box.payload_size;
            const size_t items_before = parsed.items.size();
            uint32_t boxes = 0;
            bool ok = ForEachChildBox(file, base, end, 3, boxes,
                [&](const Box& child) {
                    if (TypeIs(child.type, "infe"))
                        return ParseInfe(file, child, parsed, error);
                    return true;
                },
                error);
            if (!ok)
                return false;
            if (parsed.items.size() - items_before != count)
            {
                error = "iinf box infe count disagrees with its declaration";
                return false;
            }
            return true;
        }

        bool ParseIloc(FileReader& file, const Box& box, ParsedFile& parsed,
            std::string& error)
        {
            std::vector<uint8_t> payload;
            if (!ReadBoxPayload(file, box, kMaxLeafBoxBytes, payload, error))
                return false;
            if (payload.size() < 8)
            {
                error = "iloc box is truncated";
                return false;
            }
            const uint8_t version = payload[0];
            if (version > 2)
            {
                error = "unsupported iloc version";
                return false;
            }
            ByteCursor cursor(payload.data() + 4, payload.size() - 4);
            uint8_t size1 = 0;
            uint8_t size2 = 0;
            if (!cursor.ReadU8(size1) || !cursor.ReadU8(size2))
            {
                error = "iloc box is truncated";
                return false;
            }
            const uint32_t offset_size = (size1 >> 4) & 0x0f;
            const uint32_t length_size = size1 & 0x0f;
            const uint32_t base_offset_size = (size2 >> 4) & 0x0f;
            const uint32_t index_size =
                version == 2 ? (size2 & 0x0f) : 0;
            if ((offset_size != 0 && offset_size != 4 && offset_size != 8) ||
                (length_size != 0 && length_size != 4 && length_size != 8) ||
                (base_offset_size != 0 && base_offset_size != 4 &&
                    base_offset_size != 8) ||
                (index_size != 0 && index_size != 4 && index_size != 8))
            {
                error = "iloc uses an invalid field size";
                return false;
            }
            uint32_t item_count = 0;
            if (version == 2)
            {
                if (!cursor.ReadU32(item_count))
                {
                    error = "iloc box is truncated";
                    return false;
                }
            }
            else
            {
                uint16_t count16 = 0;
                if (!cursor.ReadU16(count16))
                {
                    error = "iloc box is truncated";
                    return false;
                }
                item_count = count16;
            }
            if (item_count > kMaxItems)
            {
                error = "iloc declares too many items";
                return false;
            }
            for (uint32_t i = 0; i < item_count; ++i)
            {
                uint32_t id = 0;
                if (version == 2)
                {
                    if (!cursor.ReadU32(id))
                    {
                        error = "iloc box is truncated";
                        return false;
                    }
                }
                else
                {
                    uint16_t id16 = 0;
                    if (!cursor.ReadU16(id16))
                    {
                        error = "iloc box is truncated";
                        return false;
                    }
                    id = id16;
                }
                uint8_t method = 0;
                if (version == 1 || version == 2)
                {
                    uint16_t method16 = 0;
                    if (!cursor.ReadU16(method16))
                    {
                        error = "iloc box is truncated";
                        return false;
                    }
                    if ((method16 & 0xfff0u) != 0)
                    {
                        error = "iloc construction_method reserved bits are set";
                        return false;
                    }
                    method = static_cast<uint8_t>(method16 & 0x0f);
                }
                uint16_t data_reference = 0;
                if (!cursor.ReadU16(data_reference))
                {
                    error = "iloc box is truncated";
                    return false;
                }
                if (data_reference != 0)
                {
                    error = "iloc external data references are not supported";
                    return false;
                }
                if (method > 1)
                {
                    error = "iloc construction_method " +
                        std::to_string(method) + " is not supported";
                    return false;
                }
                uint64_t base_offset = 0;
                if (!cursor.ReadTyped(base_offset_size, base_offset))
                {
                    error = "iloc base_offset is truncated";
                    return false;
                }
                uint16_t extent_count = 0;
                if (!cursor.ReadU16(extent_count))
                {
                    error = "iloc box is truncated";
                    return false;
                }
                if (extent_count > kMaxExtents)
                {
                    error = "iloc item has too many extents";
                    return false;
                }
                std::vector<Extent> extents;
                extents.reserve(extent_count);
                for (uint32_t e = 0; e < extent_count; ++e)
                {
                    if (index_size != 0)
                    {
                        uint64_t ignored_index = 0;
                        if (!cursor.ReadTyped(index_size, ignored_index))
                        {
                            error = "iloc extent_index is truncated";
                            return false;
                        }
                    }
                    uint64_t offset = 0;
                    uint64_t length = 0;
                    if (!cursor.ReadTyped(offset_size, offset) ||
                        !cursor.ReadTyped(length_size, length))
                    {
                        error = "iloc extent is truncated";
                        return false;
                    }
                    extents.push_back(Extent{offset, length});
                }
                if (id == 0)
                {
                    error = "iloc has a zero item ID";
                    return false;
                }
                IlocEntry entry;
                entry.construction_method = method;
                entry.base_offset = base_offset;
                entry.extents = std::move(extents);
                if (!parsed.iloc_entries.emplace(id, std::move(entry)).second)
                {
                    error = "duplicate iloc entry for item " +
                        std::to_string(id);
                    return false;
                }
            }
            return true;
        }

        bool ParseIref(FileReader& file, const Box& box, ParsedFile& parsed,
            std::string& error)
        {
            std::vector<uint8_t> payload;
            if (!ReadBoxPayload(file, box, kMaxLeafBoxBytes, payload, error))
                return false;
            if (payload.size() < 8)
            {
                error = "iref box is truncated";
                return false;
            }
            const uint8_t version = payload[0];
            if (version > 1)
            {
                error = "unsupported iref version";
                return false;
            }
            const size_t id_size = version == 0 ? 2 : 4;
            const uint64_t start = box.payload_offset + 4;
            const uint64_t end = box.payload_offset + box.payload_size;
            uint32_t boxes = 0;
            uint32_t refs = 0;
            return ForEachChildBox(file, start, end, 3, boxes,
                [&](const Box& child) {
                    const bool dimg = TypeIs(child.type, "dimg");
                    const bool auxl = TypeIs(child.type, "auxl");
                    const bool thmb = TypeIs(child.type, "thmb");
                    if (!dimg && !auxl && !thmb)
                        return true;
                    if (child.payload_size > kMaxLeafBoxBytes)
                    {
                        error = "iref reference box is too large";
                        return false;
                    }
                    std::vector<uint8_t> data;
                    if (!file.ReadVector(child.payload_offset,
                            child.payload_size, data, error))
                    {
                        return false;
                    }
                    ByteCursor cursor(data.data(), data.size());
                    uint32_t from_id = 0;
                    if (id_size == 2)
                    {
                        uint16_t v = 0;
                        if (!cursor.ReadU16(v))
                        {
                            error = "iref reference box is truncated";
                            return false;
                        }
                        from_id = v;
                    }
                    else
                    {
                        if (!cursor.ReadU32(from_id))
                        {
                            error = "iref reference box is truncated";
                            return false;
                        }
                    }
                    uint16_t count = 0;
                    if (!cursor.ReadU16(count))
                    {
                        error = "iref reference box is truncated";
                        return false;
                    }
                    if (refs + count > kMaxReferences)
                    {
                        error = "iref declares too many references";
                        return false;
                    }
                    refs += count;
                    std::vector<uint32_t> tos;
                    tos.reserve(count);
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        uint32_t to_id = 0;
                        if (id_size == 2)
                        {
                            uint16_t v = 0;
                            if (!cursor.ReadU16(v))
                            {
                                error = "iref reference box is truncated";
                                return false;
                            }
                            to_id = v;
                        }
                        else if (!cursor.ReadU32(to_id))
                        {
                            error = "iref reference box is truncated";
                            return false;
                        }
                        tos.push_back(to_id);
                    }
                    if (dimg)
                        parsed.dimg[from_id] = std::move(tos);
                    else if (auxl)
                        parsed.auxl[from_id] = std::move(tos);
                    else
                        parsed.thmb[from_id] = std::move(tos);
                    return true;
                },
                error);
        }

        bool ParseIpco(FileReader& file, const Box& box, ParsedFile& parsed,
            std::string& error)
        {
            const uint64_t start = box.payload_offset;
            const uint64_t end = box.payload_offset + box.payload_size;
            uint32_t boxes = 0;
            return ForEachChildBox(file, start, end, 3, boxes,
                [&](const Box& child) {
                    if (parsed.properties.size() >= kMaxProperties)
                    {
                        error = "ipco contains too many properties";
                        return false;
                    }
                    Property property;
                    property.type = child.type;
                    property.payload_offset = child.payload_offset;
                    property.payload_size = child.payload_size;
                    parsed.properties.push_back(property);
                    return true;
                },
                error);
        }

        bool ParseIpma(FileReader& file, const Box& box, ParsedFile& parsed,
            std::string& error)
        {
            std::vector<uint8_t> payload;
            if (!ReadBoxPayload(file, box, kMaxLeafBoxBytes, payload, error))
                return false;
            if (payload.size() < 8)
            {
                error = "ipma box is truncated";
                return false;
            }
            const uint8_t version = payload[0];
            const uint32_t flags = (static_cast<uint32_t>(payload[1]) << 16) |
                (static_cast<uint32_t>(payload[2]) << 8) |
                static_cast<uint32_t>(payload[3]);
            if (version > 1)
            {
                error = "unsupported ipma version";
                return false;
            }
            ByteCursor cursor(payload.data() + 4, payload.size() - 4);
            uint32_t entry_count = 0;
            if (!cursor.ReadU32(entry_count))
            {
                error = "ipma box is truncated";
                return false;
            }
            if (entry_count > kMaxItems)
            {
                error = "ipma declares too many entries";
                return false;
            }
            for (uint32_t i = 0; i < entry_count; ++i)
            {
                uint32_t item_id = 0;
                if (version == 0)
                {
                    uint16_t id16 = 0;
                    if (!cursor.ReadU16(id16))
                    {
                        error = "ipma box is truncated";
                        return false;
                    }
                    item_id = id16;
                }
                else if (!cursor.ReadU32(item_id))
                {
                    error = "ipma box is truncated";
                    return false;
                }
                uint8_t count = 0;
                if (!cursor.ReadU8(count))
                {
                    error = "ipma box is truncated";
                    return false;
                }
                auto& list = parsed.item_properties[item_id];
                for (uint32_t j = 0; j < count; ++j)
                {
                    uint8_t association = 0;
                    if (!cursor.ReadU8(association))
                    {
                        error = "ipma box is truncated";
                        return false;
                    }
                    const bool essential = (association & 0x80u) != 0;
                    const bool large_index = (flags & 1u) != 0;
                    uint32_t index = 0;
                    if (large_index)
                    {
                        uint8_t hi = 0;
                        if (!cursor.ReadU8(hi))
                        {
                            error = "ipma box is truncated";
                            return false;
                        }
                        index = (static_cast<uint32_t>(association & 0x7f) << 8) |
                            hi;
                    }
                    else
                    {
                        index = association & 0x7fu;
                    }
                    if (index == 0 || index > parsed.properties.size())
                    {
                        error = "ipma references missing property " +
                            std::to_string(index);
                        return false;
                    }
                    if (essential)
                    {
                        const uint32_t type =
                            parsed.properties[index - 1].type;
                        const bool known = TypeIs(type, "ispe") ||
                            TypeIs(type, "pixi") || TypeIs(type, "hvcC") ||
                            TypeIs(type, "av1C") || TypeIs(type, "auxC") ||
                            TypeIs(type, "clap") || TypeIs(type, "irot") ||
                            TypeIs(type, "imir") || TypeIs(type, "colr");
                        if (!known)
                        {
                            error = "unsupported essential property " +
                                FourCC(type);
                            return false;
                        }
                    }
                    list.push_back(index);
                }
            }
            return true;
        }

        bool ParseIprp(FileReader& file, const Box& box, ParsedFile& parsed,
            std::string& error)
        {
            const uint64_t start = box.payload_offset;
            const uint64_t end = box.payload_offset + box.payload_size;
            uint32_t boxes = 0;
            bool ok = ForEachChildBox(file, start, end, 3, boxes,
                [&](const Box& child) {
                    if (TypeIs(child.type, "ipco"))
                        return ParseIpco(file, child, parsed, error);
                    return true;
                },
                error);
            if (!ok)
                return false;
            boxes = 0;
            return ForEachChildBox(file, start, end, 3, boxes,
                [&](const Box& child) {
                    if (TypeIs(child.type, "ipma"))
                        return ParseIpma(file, child, parsed, error);
                    return true;
                },
                error);
        }

        bool ParseMeta(FileReader& file, const Box& box, ParsedFile& parsed,
            std::string& error)
        {
            if (box.payload_size < 4)
            {
                error = "meta box is truncated";
                return false;
            }
            const uint64_t start = box.payload_offset + 4;
            const uint64_t end = box.payload_offset + box.payload_size;
            uint32_t boxes = 0;
            bool ok = ForEachChildBox(file, start, end, 2, boxes,
                [&](const Box& child) {
                    if (TypeIs(child.type, "iinf"))
                        return ParseIinf(file, child, parsed, error);
                    if (TypeIs(child.type, "iloc"))
                        return ParseIloc(file, child, parsed, error);
                    if (TypeIs(child.type, "iref"))
                        return ParseIref(file, child, parsed, error);
                    if (TypeIs(child.type, "iprp"))
                        return ParseIprp(file, child, parsed, error);
                    if (TypeIs(child.type, "pitm"))
                        return ParsePitm(file, child, parsed, error);
                    if (TypeIs(child.type, "hdlr"))
                        return ParseHdlr(file, child, error);
                    if (TypeIs(child.type, "idat"))
                    {
                        if (parsed.has_idat)
                        {
                            error = "multiple idat boxes are not supported";
                            return false;
                        }
                        parsed.has_idat = true;
                        parsed.idat_offset = child.payload_offset;
                        parsed.idat_size = child.payload_size;
                        return true;
                    }
                    if (TypeIs(child.type, "ipro"))
                    {
                        parsed.has_protection = true;
                        return true;
                    }
                    if (TypeIs(child.type, "dinf") || TypeIs(child.type, "xml ") ||
                        TypeIs(child.type, "free") || TypeIs(child.type, "skip"))
                        return true;
                    return true;
                },
                error);
            if (!ok)
                return false;
            parsed.has_meta = true;
            return true;
        }

        bool ParseTopLevel(FileReader& file, ParsedFile& parsed,
            std::string& error)
        {
            if (file.Size() < 8)
            {
                error = "ISOBMFF file is too small";
                return false;
            }
            uint32_t boxes = 0;
            return ForEachChildBox(file, 0, file.Size(), 0, boxes,
                [&](const Box& box) {
                    if (TypeIs(box.type, "ftyp"))
                    {
                        if (parsed.has_ftyp)
                        {
                            error = "multiple ftyp boxes";
                            return false;
                        }
                        return ParseFtyp(file, box, parsed, error);
                    }
                    if (TypeIs(box.type, "meta"))
                    {
                        if (parsed.has_meta)
                        {
                            error = "multiple meta boxes";
                            return false;
                        }
                        return ParseMeta(file, box, parsed, error);
                    }
                    if (TypeIs(box.type, "moov"))
                    {
                        parsed.has_moov = true;
                        return true;
                    }
                    if (TypeIs(box.type, "mdat") || TypeIs(box.type, "free") ||
                        TypeIs(box.type, "skip") || TypeIs(box.type, "wide"))
                        return true;
                    if (TypeIs(box.type, "uuid"))
                        return true;
                    // Unknown top-level boxes are skipped; their size has
                    // already been checked against the file bounds.
                    return true;
                },
                error);
        }

        bool ApplyIlocEntries(ParsedFile& parsed, std::string& error)
        {
            for (auto& entry : parsed.iloc_entries)
            {
                auto found = parsed.item_index.find(entry.first);
                if (found == parsed.item_index.end())
                {
                    error = "iloc references unknown item " +
                        std::to_string(entry.first);
                    return false;
                }
                ItemRecord& item = parsed.items[found->second];
                item.has_iloc = true;
                item.construction_method = entry.second.construction_method;
                item.base_offset = entry.second.base_offset;
                item.extents = std::move(entry.second.extents);
            }
            return true;
        }

        bool LooksUnsupported(const std::string& error)
        {
            return error.find("unsupported") != std::string::npos ||
                error.find("not supported") != std::string::npos ||
                error.find("not built") != std::string::npos;
        }

        bool ReadProperty(FileReader& file, const Property& property,
            uint64_t max_bytes, std::vector<uint8_t>& out, std::string& error)
        {
            Box box;
            box.type = property.type;
            box.payload_offset = property.payload_offset;
            box.payload_size = property.payload_size;
            return ReadBoxPayload(file, box, max_bytes, out, error);
        }

        bool ParseHvcC(const std::vector<uint8_t>& payload, HevcConfig& config,
            std::string& error)
        {
            if (payload.size() < 23)
            {
                error = "hvcC box is truncated";
                return false;
            }
            if (payload[0] != 1)
            {
                error = "unsupported hvcC configuration version";
                return false;
            }
            if ((payload[13] & 0xf0) != 0xf0 || (payload[15] & 0xfc) != 0xfc ||
                (payload[16] & 0xfc) != 0xfc || (payload[17] & 0xf8) != 0xf8 ||
                (payload[18] & 0xf8) != 0xf8)
            {
                error = "hvcC reserved bits are malformed";
                return false;
            }
            const uint32_t length_size_minus_one = payload[21] & 0x03u;
            if (length_size_minus_one == 2)
            {
                error = "hvcC lengthSizeMinusOne 2 is reserved";
                return false;
            }
            config.length_size = length_size_minus_one == 0
                ? 1
                : (length_size_minus_one == 1 ? 2 : 4);
            const uint32_t num_arrays = payload[22];
            if (num_arrays > 64)
            {
                error = "hvcC declares too many arrays";
                return false;
            }
            uint64_t pos = 23;
            uint32_t total_nals = 0;
            bool have_sps = false;
            bool have_pps = false;
            bool have_vps = false;
            for (uint32_t a = 0; a < num_arrays; ++a)
            {
                if (payload.size() - pos < 3)
                {
                    error = "hvcC array header is truncated";
                    return false;
                }
                const uint8_t nal_type = payload[pos] & 0x3fu;
                const uint32_t count = Read16(payload.data() + pos + 1);
                pos += 3;
                (void)nal_type;
                if (count > 1024)
                {
                    error = "hvcC array declares too many NAL units";
                    return false;
                }
                for (uint32_t n = 0; n < count; ++n)
                {
                    if (++total_nals > 1024)
                    {
                        error = "hvcC contains too many NAL units";
                        return false;
                    }
                    if (payload.size() - pos < 2)
                    {
                        error = "hvcC NAL length is truncated";
                        return false;
                    }
                    const uint32_t nal_size = Read16(payload.data() + pos);
                    pos += 2;
                    if (nal_size < 2 || nal_size > payload.size() - pos ||
                        nal_size > kMaxConfigBytes)
                    {
                        error = "hvcC NAL unit has an invalid size";
                        return false;
                    }
                    std::vector<uint8_t> nal(payload.begin() + pos,
                        payload.begin() + pos + nal_size);
                    pos += nal_size;
                    const uint8_t type = (nal[0] >> 1) & 0x3fu;
                    if (type == 32)
                        have_vps = true;
                    else if (type == 33)
                    {
                        HevcSequenceParams sps;
                        std::string parse_error;
                        if (!ParseHevcSpsNal(nal.data(), nal.size(), sps,
                                parse_error))
                        {
                            error = "hvcC SPS is malformed: " + parse_error;
                            return false;
                        }
                        if (sps.display_width == 0 || sps.display_height == 0 ||
                            sps.bit_depth_luma < 8 || sps.bit_depth_luma > 16 ||
                            sps.bit_depth_chroma < 8 ||
                            sps.bit_depth_chroma > 16)
                        {
                            error = "hvcC SPS has invalid dimensions or depth";
                            return false;
                        }
                        config.width = sps.display_width;
                        config.height = sps.display_height;
                        config.bit_depth = std::max(sps.bit_depth_luma,
                            sps.bit_depth_chroma);
                        have_sps = true;
                    }
                    else if (type == 34)
                        have_pps = true;
                    config.parameter_sets.push_back(std::move(nal));
                }
            }
            if (pos != payload.size())
            {
                error = "hvcC has trailing bytes";
                return false;
            }
            if (!have_sps || !have_pps)
            {
                error = "hvcC is missing SPS or PPS";
                return false;
            }
            if (!have_vps)
            {
                error = "hvcC is missing VPS";
                return false;
            }
            return true;
        }

        bool ParseAv1C(const std::vector<uint8_t>& payload, Av1Config& config,
            std::string& error)
        {
            if (payload.size() < 4)
            {
                error = "av1C box is truncated";
                return false;
            }
            if ((payload[0] & 0x80u) == 0 || (payload[0] & 0x7fu) != 1)
            {
                error = "av1C marker or version is invalid";
                return false;
            }
            const uint8_t profile = (payload[1] >> 5) & 0x07u;
            if (profile > 2)
            {
                error = "av1C profile is invalid";
                return false;
            }
            const bool high_bitdepth = (payload[2] & 0x40u) != 0;
            const bool twelve_bit = (payload[2] & 0x20u) != 0;
            if (twelve_bit && !high_bitdepth)
            {
                error = "av1C twelve_bit is set without high_bitdepth";
                return false;
            }
            if (profile != 2 && twelve_bit)
            {
                error = "av1C twelve_bit is only valid for profile 2";
                return false;
            }
            if ((payload[3] & 0xe0u) != 0)
            {
                error = "av1C reserved bits are malformed";
                return false;
            }
            config.profile = profile;
            config.level = payload[1] & 0x1fu;
            config.tier = (payload[2] >> 7) & 1u;
            config.monochrome = (payload[2] & 0x10u) != 0;
            config.subsampling_x = (payload[2] & 0x08u) != 0;
            config.subsampling_y = (payload[2] & 0x04u) != 0;
            config.bit_depth = !high_bitdepth ? 8u : (twelve_bit ? 12u : 10u);
            config.config_obus.assign(payload.begin() + 4, payload.end());
            return true;
        }

        bool ApplyProperties(FileReader& file, const ParsedFile& parsed,
            const ItemRecord& item, ItemProps& props, std::string& error)
        {
            auto found = parsed.item_properties.find(item.id);
            if (found == parsed.item_properties.end())
                return true;
            for (uint32_t index : found->second)
            {
                if (index == 0 || index > parsed.properties.size())
                {
                    error = "item " + std::to_string(item.id) +
                        " references missing property";
                    return false;
                }
                const Property& property = parsed.properties[index - 1];
                if (TypeIs(property.type, "ispe"))
                {
                    std::vector<uint8_t> payload;
                    if (!ReadProperty(file, property, 64, payload, error))
                        return false;
                    if (payload.size() != 12 || payload[0] != 0 ||
                        payload[1] != 0 || payload[2] != 0 || payload[3] != 0)
                    {
                        error = "ispe property is malformed";
                        return false;
                    }
                    const uint32_t width = Read32(payload.data() + 4);
                    const uint32_t height = Read32(payload.data() + 8);
                    if (width == 0 || height == 0 || width > kMaxDimension ||
                        height > kMaxDimension)
                    {
                        error = "ispe dimensions are invalid";
                        return false;
                    }
                    if (props.has_ispe &&
                        (props.width != width || props.height != height))
                    {
                        error = "item has conflicting ispe properties";
                        return false;
                    }
                    props.has_ispe = true;
                    props.width = width;
                    props.height = height;
                }
                else if (TypeIs(property.type, "pixi"))
                {
                    std::vector<uint8_t> payload;
                    if (!ReadProperty(file, property, 256, payload, error))
                        return false;
                    if (payload.size() < 5 || (payload[0] & 0xfeu) != 0)
                    {
                        error = "pixi property is malformed";
                        return false;
                    }
                    const uint32_t channels = payload[4];
                    if (channels == 0 || channels > 16 ||
                        payload.size() < 5 + channels)
                    {
                        error = "pixi channel count is invalid";
                        return false;
                    }
                    uint32_t max_bits = 0;
                    for (uint32_t c = 0; c < channels; ++c)
                    {
                        const uint32_t bits = payload[5 + c];
                        if (bits == 0 || bits > 16)
                        {
                            error = "pixi channel depth is invalid";
                            return false;
                        }
                        max_bits = std::max(max_bits, bits);
                    }
                    if (props.has_pixi &&
                        (props.pixi_channels != channels ||
                            props.pixi_max_bits != max_bits))
                    {
                        error = "item has conflicting pixi properties";
                        return false;
                    }
                    props.has_pixi = true;
                    props.pixi_channels = channels;
                    props.pixi_max_bits = max_bits;
                }
                else if (TypeIs(property.type, "clap") ||
                    TypeIs(property.type, "irot") ||
                    TypeIs(property.type, "imir"))
                {
                    props.has_transform = true;
                }
                else if (TypeIs(property.type, "auxC"))
                {
                    std::vector<uint8_t> payload;
                    if (!ReadProperty(file, property, 4096, payload, error))
                        return false;
                    if (payload.size() < 5)
                    {
                        error = "auxC property is malformed";
                        return false;
                    }
                    ByteCursor cursor(payload.data() + 4, payload.size() - 4);
                    std::string aux_type;
                    if (!cursor.ReadCString(aux_type))
                    {
                        error = "auxC type string is truncated";
                        return false;
                    }
                    std::string lower;
                    lower.reserve(aux_type.size());
                    for (char ch : aux_type)
                        lower.push_back(static_cast<char>(
                            std::tolower(static_cast<unsigned char>(ch))));
                    props.has_auxc = true;
                    props.aux_alpha = lower.find("alpha") != std::string::npos;
                }
                else if (TypeIs(property.type, "colr"))
                {
                    std::vector<uint8_t> payload;
                    if (!ReadProperty(file, property, 65536, payload, error))
                        return false;
                    if (payload.size() < 4)
                    {
                        error = "colr property is malformed";
                        return false;
                    }
                    if (TypeIs(Read32(payload.data()), "nclx") &&
                        payload.size() < 11)
                    {
                        error = "colr nclx property is truncated";
                        return false;
                    }
                    props.has_colr = true;
                }
                else if (TypeIs(property.type, "hvcC") ||
                    TypeIs(property.type, "av1C"))
                {
                    // Parsed by ResolveImageItem; nothing to cache here.
                }
            }
            return true;
        }

        bool ReadItemBytesRaw(FileReader& file, const ParsedFile& parsed,
            const ItemRecord& item, uint64_t max_bytes,
            std::vector<uint8_t>& out, std::string& error)
        {
            if (!item.has_iloc || item.extents.empty())
            {
                error = "item " + std::to_string(item.id) +
                    " has no iloc extents";
                return false;
            }
            uint64_t total = 0;
            for (const Extent& extent : item.extents)
            {
                if (extent.length == 0)
                {
                    error = "item " + std::to_string(item.id) +
                        " has a zero-length extent";
                    return false;
                }
                uint64_t relative = 0;
                if (!AddOverflow(item.base_offset, extent.offset, relative))
                {
                    error = "item " + std::to_string(item.id) +
                        " extent offset overflows";
                    return false;
                }
                uint64_t absolute = 0;
                if (item.construction_method == 1)
                {
                    if (!parsed.has_idat ||
                        !AddOverflow(parsed.idat_offset, relative, absolute) ||
                        absolute > parsed.idat_offset + parsed.idat_size ||
                        extent.length >
                            parsed.idat_offset + parsed.idat_size - absolute)
                    {
                        error = "item " + std::to_string(item.id) +
                            " extent is outside idat";
                        return false;
                    }
                }
                else
                {
                    if (!AddOverflow(0, relative, absolute) ||
                        absolute > file.Size() ||
                        extent.length > file.Size() - absolute)
                    {
                        error = "item " + std::to_string(item.id) +
                            " extent is outside the file";
                        return false;
                    }
                }
                uint64_t next = 0;
                if (!AddOverflow(total, extent.length, next))
                {
                    error = "item " + std::to_string(item.id) +
                        " extent length overflows";
                    return false;
                }
                total = next;
                if (total > max_bytes)
                {
                    error = "item " + std::to_string(item.id) +
                        " is too large to decode";
                    return false;
                }
            }
            out.clear();
            out.reserve(static_cast<size_t>(total));
            for (const Extent& extent : item.extents)
            {
                uint64_t relative = item.base_offset + extent.offset;
                uint64_t absolute = item.construction_method == 1
                    ? parsed.idat_offset + relative
                    : relative;
                std::vector<uint8_t> part;
                if (!file.ReadVector(absolute, extent.length, part, error))
                    return false;
                out.insert(out.end(), part.begin(), part.end());
            }
            return true;
        }

        bool ResolveExtents(FileReader& file, const ParsedFile& parsed,
            const ItemRecord& record, std::vector<Extent>& out,
            uint64_t& total, std::string& error)
        {
            if (!record.has_iloc || record.extents.empty())
            {
                error = "item " + std::to_string(record.id) +
                    " has no iloc extents";
                return false;
            }
            uint64_t sum = 0;
            out.clear();
            out.reserve(record.extents.size());
            for (const Extent& extent : record.extents)
            {
                if (extent.length == 0)
                {
                    error = "item " + std::to_string(record.id) +
                        " has a zero-length extent";
                    return false;
                }
                uint64_t relative = 0;
                if (!AddOverflow(record.base_offset, extent.offset, relative))
                {
                    error = "item " + std::to_string(record.id) +
                        " extent offset overflows";
                    return false;
                }
                uint64_t absolute = 0;
                if (record.construction_method == 1)
                {
                    if (!parsed.has_idat ||
                        !AddOverflow(parsed.idat_offset, relative, absolute) ||
                        absolute > parsed.idat_offset + parsed.idat_size ||
                        extent.length >
                            parsed.idat_offset + parsed.idat_size - absolute)
                    {
                        error = "item " + std::to_string(record.id) +
                            " extent is outside idat";
                        return false;
                    }
                }
                else
                {
                    absolute = relative;
                    if (absolute > file.Size() ||
                        extent.length > file.Size() - absolute)
                    {
                        error = "item " + std::to_string(record.id) +
                            " extent is outside the file";
                        return false;
                    }
                }
                uint64_t next = 0;
                if (!AddOverflow(sum, extent.length, next) ||
                    next > kMaxSingleImageBytes)
                {
                    error = "item " + std::to_string(record.id) +
                        " exceeds the single-image byte budget";
                    return false;
                }
                sum = next;
                out.push_back(Extent{absolute, extent.length});
            }
            total = sum;
            return true;
        }

        bool ReadGridPayload(FileReader& file, const ParsedFile& parsed,
            const ItemRecord& record, std::vector<uint8_t>& payload,
            std::string& error)
        {
            if (!record.has_iloc || record.extents.empty())
            {
                error = "grid item " + std::to_string(record.id) +
                    " has no payload";
                return false;
            }
            uint64_t total = 0;
            for (const Extent& extent : record.extents)
            {
                uint64_t next = 0;
                if (!AddOverflow(total, extent.length, next) ||
                    next > kMaxGridPayloadBytes)
                {
                    error = "grid item " + std::to_string(record.id) +
                        " payload is too large";
                    return false;
                }
                total = next;
            }
            return ReadItemBytesRaw(file, parsed, record,
                kMaxGridPayloadBytes, payload, error);
        }

        bool ParseGridPayload(const std::vector<uint8_t>& payload,
            const ParsedFile& parsed, uint32_t item_id, GridInfo& grid,
            std::string& error)
        {
            if (payload.size() < 8)
            {
                error = "grid item " + std::to_string(item_id) +
                    " payload is truncated";
                return false;
            }
            ByteCursor cursor(payload.data(), payload.size());
            uint8_t version = 0;
            uint8_t flags = 0;
            uint8_t rows_minus_one = 0;
            uint8_t cols_minus_one = 0;
            if (!cursor.ReadU8(version) || !cursor.ReadU8(flags) ||
                !cursor.ReadU8(rows_minus_one) ||
                !cursor.ReadU8(cols_minus_one))
            {
                error = "grid item " + std::to_string(item_id) +
                    " payload is truncated";
                return false;
            }
            if (version != 0)
            {
                error = "unsupported grid version";
                return false;
            }
            if ((flags & 0xfeu) != 0)
            {
                error = "unsupported grid flags";
                return false;
            }
            grid.rows = static_cast<uint32_t>(rows_minus_one) + 1;
            grid.cols = static_cast<uint32_t>(cols_minus_one) + 1;
            if (grid.rows > 256 || grid.cols > 256 ||
                static_cast<uint64_t>(grid.rows) * grid.cols > kMaxGridCells)
            {
                error = "grid dimensions are too large";
                return false;
            }
            uint32_t out_w = 0;
            uint32_t out_h = 0;
            if ((flags & 1u) != 0)
            {
                if (!cursor.ReadU32(out_w) || !cursor.ReadU32(out_h))
                {
                    error = "grid dimensions are truncated";
                    return false;
                }
            }
            else
            {
                uint16_t w16 = 0;
                uint16_t h16 = 0;
                if (!cursor.ReadU16(w16) || !cursor.ReadU16(h16))
                {
                    error = "grid dimensions are truncated";
                    return false;
                }
                out_w = w16;
                out_h = h16;
            }
            if (cursor.Remaining() != 0)
            {
                error = "grid item " + std::to_string(item_id) +
                    " payload has trailing bytes";
                return false;
            }
            if (out_w == 0 || out_h == 0 || out_w > kMaxDimension ||
                out_h > kMaxDimension)
            {
                error = "grid output dimensions are invalid";
                return false;
            }
            grid.out_w = out_w;
            grid.out_h = out_h;
            return true;
        }

        bool ResolveImageItem(FileReader& file, const ParsedFile& parsed,
            BackendSet* backends, uint32_t item_id, ImageItem& out,
            std::string& error)
        {
            auto found = parsed.item_index.find(item_id);
            if (found == parsed.item_index.end())
            {
                error = "referenced item " + std::to_string(item_id) +
                    " is missing";
                return false;
            }
            const ItemRecord& record = parsed.items[found->second];
            if (record.protected_item)
            {
                error = "protected item " + std::to_string(item_id) +
                    " is not supported";
                return false;
            }
            if (!TypeEquals(record.type, "hvc1") &&
                !TypeEquals(record.type, "hev1") &&
                !TypeEquals(record.type, "av01"))
            {
                error = "item " + std::to_string(item_id) + " has unsupported type " +
                    TypeName(record.type);
                return false;
            }
            ItemProps props;
            if (!ApplyProperties(file, parsed, record, props, error))
                return false;
            if (!props.has_ispe)
            {
                error = "item " + std::to_string(item_id) + " has no ispe property";
                return false;
            }
            if (props.has_transform)
            {
                error = "item " + std::to_string(item_id) +
                    " uses clap/irot/imir, which is not supported";
                return false;
            }

            ImageItem item;
            item.item_id = item_id;
            item.type = record.type;
            item.width = props.width;
            item.height = props.height;
            item.has_transform = false;
            if (TypeEquals(record.type, "hvc1") ||
                TypeEquals(record.type, "hev1"))
            {
                item.codec = IVP_LOAD_CODEC_HEVC;
            }
            else
            {
                item.codec = IVP_LOAD_CODEC_AV1;
            }
            if (backends == nullptr ||
                !backends->CanDecodePixels(item.codec))
            {
                error = item.codec == IVP_LOAD_CODEC_AV1
                    ? "AV1 decoder is not built in this configuration"
                    : "HEVC decoder is not built in this configuration";
                return false;
            }

            bool have_config = false;
            for (uint32_t index : parsed.item_properties.count(item_id)
                     ? parsed.item_properties.at(item_id)
                     : std::vector<uint32_t>{})
            {
                const Property& property = parsed.properties[index - 1];
                if (TypeIs(property.type, "hvcC"))
                {
                    if (item.codec != IVP_LOAD_CODEC_HEVC || have_config)
                    {
                        error = "item " + std::to_string(item_id) +
                            " has an unexpected hvcC property";
                        return false;
                    }
                    std::vector<uint8_t> payload;
                    if (!ReadProperty(file, property, kMaxConfigBytes, payload,
                            error))
                        return false;
                    std::string config_error;
                    if (!ParseHvcC(payload, item.hevc, config_error))
                    {
                        error = "item " + std::to_string(item_id) +
                            " hvcC: " + config_error;
                        return false;
                    }
                    have_config = true;
                }
                else if (TypeIs(property.type, "av1C"))
                {
                    if (item.codec != IVP_LOAD_CODEC_AV1 || have_config)
                    {
                        error = "item " + std::to_string(item_id) +
                            " has an unexpected av1C property";
                        return false;
                    }
                    std::vector<uint8_t> payload;
                    if (!ReadProperty(file, property, kMaxConfigBytes, payload,
                            error))
                        return false;
                    std::string config_error;
                    if (!ParseAv1C(payload, item.av1, config_error))
                    {
                        error = "item " + std::to_string(item_id) +
                            " av1C: " + config_error;
                        return false;
                    }
                    have_config = true;
                }
            }
            if (!have_config)
            {
                error = "item " + std::to_string(item_id) +
                    " has no codec configuration property";
                return false;
            }
            if (item.codec == IVP_LOAD_CODEC_HEVC)
            {
                item.bit_depth = item.hevc.bit_depth;
                if (item.width > item.hevc.width ||
                    item.height > item.hevc.height)
                {
                    error = "item " + std::to_string(item_id) +
                        " ispe exceeds its HEVC SPS dimensions";
                    return false;
                }
            }
            else
            {
                item.bit_depth = item.av1.bit_depth;
            }
            if (props.has_pixi && props.pixi_max_bits != item.bit_depth)
            {
                error = "item " + std::to_string(item_id) +
                    " pixi depth disagrees with codec configuration";
                return false;
            }
            if (item.bit_depth > 8)
                item.format = IVP_FORMAT_RGBA16;
            else
                item.format = IVP_FORMAT_RGBA8;

            if (!ResolveExtents(file, parsed, record, item.extents,
                    item.total_bytes, error))
                return false;
            out = std::move(item);
            return true;
        }

        bool IsAlphaAux(FileReader& file, const ParsedFile& parsed,
            uint32_t item_id, bool& alpha, std::string& error)
        {
            alpha = false;
            auto it = parsed.item_properties.find(item_id);
            if (it == parsed.item_properties.end())
                return true;
            for (uint32_t index : it->second)
            {
                const Property& property = parsed.properties[index - 1];
                if (!TypeIs(property.type, "auxC"))
                    continue;
                std::vector<uint8_t> payload;
                if (!ReadProperty(file, property, 4096, payload, error))
                    return false;
                if (payload.size() < 5)
                {
                    error = "auxC property is malformed";
                    return false;
                }
                ByteCursor cursor(payload.data() + 4, payload.size() - 4);
                std::string aux_type;
                if (!cursor.ReadCString(aux_type))
                {
                    error = "auxC type string is truncated";
                    return false;
                }
                std::string lower;
                for (char ch : aux_type)
                    lower.push_back(static_cast<char>(
                        std::tolower(static_cast<unsigned char>(ch))));
                if (lower.find("alpha") != std::string::npos)
                    alpha = true;
            }
            return true;
        }

        bool FindAlphaAux(FileReader& file, const ParsedFile& parsed,
            uint32_t primary_id, uint32_t& alpha_id, std::string& error)
        {
            alpha_id = 0;
            for (const auto& entry : parsed.auxl)
            {
                const uint32_t aux_id = entry.first;
                for (uint32_t to_id : entry.second)
                {
                    if (to_id != primary_id)
                        continue;
                    if (parsed.item_index.find(aux_id) == parsed.item_index.end())
                    {
                        error = "auxiliary item " + std::to_string(aux_id) +
                            " is missing";
                        return false;
                    }
                    bool is_alpha = false;
                    if (!IsAlphaAux(file, parsed, aux_id, is_alpha, error))
                        return false;
                    if (!is_alpha)
                    {
                        error = "auxiliary item " + std::to_string(aux_id) +
                            " is not an alpha item and is not supported";
                        return false;
                    }
                    if (alpha_id != 0)
                    {
                        error = "image item has multiple alpha items";
                        return false;
                    }
                    alpha_id = aux_id;
                }
            }
            return true;
        }

        // A thmb reference points from a thumbnail item to the master it belongs
        // to, so the primary item has to be searched as a target. The thumbnail
        // becomes the coarse level of the source, which is why a thumbnail that
        // cannot be decoded or that is not a faithful reduction of the master is
        // simply skipped instead of failing the whole file.
        bool FindThumbnailItem(FileReader& file, const ParsedFile& parsed,
            BackendSet* backends, uint32_t primary_id, uint32_t master_w,
            uint32_t master_h, ImageItem& out)
        {
            if (master_w == 0 || master_h == 0)
                return false;
            bool found = false;
            uint64_t best_area = 0;
            for (const auto& entry : parsed.thmb)
            {
                if (entry.first == primary_id)
                    continue;
                bool targets_primary = false;
                for (uint32_t to_id : entry.second)
                {
                    if (to_id == primary_id)
                    {
                        targets_primary = true;
                        break;
                    }
                }
                if (!targets_primary)
                    continue;
                ImageItem candidate;
                std::string ignored;
                if (!ResolveImageItem(file, parsed, backends, entry.first,
                        candidate, ignored))
                    continue;
                if (candidate.width == 0 || candidate.height == 0)
                    continue;
                if (candidate.width >= master_w || candidate.height >= master_h)
                    continue;
                // Encoders round thumbnail dimensions, so the reduction lands a
                // few pixels off the master ratio. Allow two percent; anything
                // wider than that would visibly stretch when the view picks this
                // level.
                const uint64_t lhs =
                    static_cast<uint64_t>(candidate.width) * master_h;
                const uint64_t rhs =
                    static_cast<uint64_t>(candidate.height) * master_w;
                const uint64_t diff = lhs > rhs ? lhs - rhs : rhs - lhs;
                if (diff * 50ull > std::max(lhs, rhs))
                    continue;
                const uint64_t area =
                    static_cast<uint64_t>(candidate.width) * candidate.height;
                if (!found || area > best_area)
                {
                    out = std::move(candidate);
                    best_area = area;
                    found = true;
                }
            }
            return found;
        }

        bool ResolveGrid(FileReader& file, const ParsedFile& parsed,
            BackendSet* backends, uint32_t primary_id, GridInfo& grid,
            std::vector<ImageItem>& color_cells,
            std::vector<ImageItem>& alpha_cells, bool& has_alpha,
            std::string& error)
        {
            const ItemRecord& primary = parsed.items[parsed.item_index.at(primary_id)];
            if (primary.protected_item)
            {
                error = "protected item " + std::to_string(primary_id) +
                    " is not supported";
                return false;
            }
            std::vector<uint8_t> payload;
            if (!ReadGridPayload(file, parsed, primary, payload, error))
                return false;
            if (!ParseGridPayload(payload, parsed, primary_id, grid, error))
                return false;

            ItemProps primary_props;
            if (!ApplyProperties(file, parsed, primary, primary_props, error))
                return false;
            if (primary_props.has_transform)
            {
                error = "grid item " + std::to_string(primary_id) +
                    " uses clap/irot/imir, which is not supported";
                return false;
            }
            if (primary_props.has_ispe &&
                (primary_props.width != grid.out_w ||
                    primary_props.height != grid.out_h))
            {
                error = "grid item " + std::to_string(primary_id) +
                    " ispe disagrees with grid payload dimensions";
                return false;
            }

            auto dimg = parsed.dimg.find(primary_id);
            if (dimg == parsed.dimg.end())
            {
                error = "grid item " + std::to_string(primary_id) +
                    " has no dimg references";
                return false;
            }
            if (dimg->second.size() !=
                static_cast<size_t>(grid.rows) * grid.cols)
            {
                error = "grid item " + std::to_string(primary_id) +
                    " cell count disagrees with dimg";
                return false;
            }
            bool first_cell = true;
            uint32_t first_codec = IVP_LOAD_CODEC_UNKNOWN;
            uint32_t first_depth = 0;
            color_cells.clear();
            color_cells.reserve(dimg->second.size());
            for (uint32_t cell_id : dimg->second)
            {
                ImageItem cell;
                if (!ResolveImageItem(file, parsed, backends, cell_id, cell,
                        error))
                    return false;
                if (first_cell)
                {
                    if (cell.width == 0 || cell.height == 0)
                    {
                        error = "grid cell has zero dimensions";
                        return false;
                    }
                    grid.cell_w = cell.width;
                    grid.cell_h = cell.height;
                    first_codec = cell.codec;
                    first_depth = cell.bit_depth;
                    first_cell = false;
                }
                else if (cell.width != grid.cell_w ||
                    cell.height != grid.cell_h ||
                    cell.codec != first_codec ||
                    cell.bit_depth != first_depth)
                {
                    error = "grid cells disagree on dimensions, codec or depth";
                    return false;
                }
                color_cells.push_back(std::move(cell));
            }
            if (grid.cell_w == 0 || grid.cell_h == 0)
            {
                error = "grid has no valid cells";
                return false;
            }
            const uint64_t grid_width = static_cast<uint64_t>(grid.cols) *
                grid.cell_w;
            const uint64_t grid_height = static_cast<uint64_t>(grid.rows) *
                grid.cell_h;
            if (grid.out_w > grid_width || grid.out_h > grid_height ||
                grid.out_w <= static_cast<uint64_t>(grid.cols - 1) *
                    grid.cell_w ||
                grid.out_h <= static_cast<uint64_t>(grid.rows - 1) *
                    grid.cell_h)
            {
                error = "grid output dimensions do not fit its cells";
                return false;
            }

            has_alpha = false;
            alpha_cells.clear();
            uint32_t alpha_id = 0;
            if (!FindAlphaAux(file, parsed, primary_id, alpha_id, error))
                return false;
            if (alpha_id != 0)
            {
                auto alpha_found = parsed.item_index.find(alpha_id);
                if (alpha_found == parsed.item_index.end())
                {
                    error = "alpha item is missing";
                    return false;
                }
                const ItemRecord& alpha_record =
                    parsed.items[alpha_found->second];
                if (alpha_record.protected_item)
                {
                    error = "protected alpha item " + std::to_string(alpha_id) +
                        " is not supported";
                    return false;
                }
                if (!TypeEquals(alpha_record.type, "grid"))
                {
                    error = "grid alpha item must itself be a grid";
                    return false;
                }
                GridInfo alpha_grid;
                std::vector<uint8_t> alpha_payload;
                if (!ReadGridPayload(file, parsed, alpha_record,
                        alpha_payload, error))
                    return false;
                if (!ParseGridPayload(alpha_payload, parsed, alpha_id,
                        alpha_grid, error))
                    return false;
                if (alpha_grid.rows != grid.rows ||
                    alpha_grid.cols != grid.cols ||
                    alpha_grid.out_w != grid.out_w ||
                    alpha_grid.out_h != grid.out_h)
                {
                    error = "alpha grid geometry disagrees with the primary grid";
                    return false;
                }
                ItemProps alpha_props;
                if (!ApplyProperties(file, parsed, alpha_record, alpha_props,
                        error))
                    return false;
                if (alpha_props.has_transform)
                {
                    error = "alpha grid uses clap/irot/imir, which is not supported";
                    return false;
                }
                if (alpha_props.has_ispe &&
                    (alpha_props.width != grid.out_w ||
                        alpha_props.height != grid.out_h))
                {
                    error = "alpha grid ispe disagrees with grid output dimensions";
                    return false;
                }
                auto alpha_dimg = parsed.dimg.find(alpha_id);
                if (alpha_dimg == parsed.dimg.end() ||
                    alpha_dimg->second.size() !=
                        static_cast<size_t>(alpha_grid.rows) *
                            alpha_grid.cols)
                {
                    error = "alpha grid dimg references are invalid";
                    return false;
                }
                alpha_cells.reserve(alpha_dimg->second.size());
                for (uint32_t cell_id : alpha_dimg->second)
                {
                    ImageItem cell;
                    if (!ResolveImageItem(file, parsed, backends, cell_id, cell,
                            error))
                        return false;
                    if (cell.width != grid.cell_w ||
                        cell.height != grid.cell_h)
                    {
                        error = "alpha grid cell dimensions disagree with color grid";
                        return false;
                    }
                    if (!alpha_cells.empty() &&
                        (cell.codec != alpha_cells.front().codec ||
                            cell.bit_depth != alpha_cells.front().bit_depth))
                    {
                        error = "alpha grid cells disagree on codec or depth";
                        return false;
                    }
                    alpha_cells.push_back(std::move(cell));
                }
                has_alpha = true;
            }
            return true;
        }

        bool ResolveDirect(FileReader& file, const ParsedFile& parsed,
            BackendSet* backends, uint32_t primary_id,
            std::vector<ImageItem>& color_cells,
            std::vector<ImageItem>& alpha_cells, bool& has_alpha,
            uint32_t& out_w, uint32_t& out_h, std::string& error)
        {
            ImageItem primary;
            if (!ResolveImageItem(file, parsed, backends, primary_id, primary,
                    error))
                return false;
            out_w = primary.width;
            out_h = primary.height;
            color_cells.clear();
            alpha_cells.clear();
            color_cells.push_back(std::move(primary));
            has_alpha = false;
            uint32_t alpha_id = 0;
            if (!FindAlphaAux(file, parsed, primary_id, alpha_id, error))
                return false;
            if (alpha_id != 0)
            {
                ImageItem alpha;
                if (!ResolveImageItem(file, parsed, backends, alpha_id, alpha,
                        error))
                    return false;
                if (alpha.width != out_w || alpha.height != out_h)
                {
                    error = "alpha item dimensions disagree with the primary item";
                    return false;
                }
                alpha_cells.push_back(std::move(alpha));
                has_alpha = true;
            }
            return true;
        }

        bool BuildHevcAccessUnit(const ImageItem& item,
            const std::vector<uint8_t>& sample, std::vector<uint8_t>& out,
            std::string& error)
        {
            struct Span
            {
                const uint8_t* data = nullptr;
                size_t size = 0;
            };
            std::vector<Span> sample_nals;
            bool have_start_code = sample.size() >= 3 &&
                ((sample[0] == 0 && sample[1] == 0 && sample[2] == 1) ||
                    (sample.size() >= 4 && sample[0] == 0 &&
                        sample[1] == 0 && sample[2] == 0 &&
                        sample[3] == 1));
            if (have_start_code)
            {
                std::vector<NalSpan> spans;
                if (!SplitBitstream(sample.data(), sample.size(), spans) ||
                    spans.empty())
                {
                    error = "HEVC grid cell has malformed Annex B data";
                    return false;
                }
                for (const NalSpan& span : spans)
                    sample_nals.push_back(Span{span.data, span.size});
            }
            else
            {
                const uint32_t prefix = item.hevc.length_size;
                size_t pos = 0;
                while (pos < sample.size())
                {
                    if (sample.size() - pos < prefix)
                    {
                        error = "HEVC sample NAL length prefix is truncated";
                        return false;
                    }
                    uint32_t nal_size = 0;
                    if (prefix == 1)
                        nal_size = sample[pos];
                    else if (prefix == 2)
                        nal_size = Read16(sample.data() + pos);
                    else
                        nal_size = Read32(sample.data() + pos);
                    pos += prefix;
                    if (nal_size < 2 || nal_size > sample.size() - pos)
                    {
                        error = "HEVC sample NAL has an invalid length";
                        return false;
                    }
                    sample_nals.push_back(
                        Span{sample.data() + pos, nal_size});
                    pos += nal_size;
                }
                if (sample_nals.empty())
                {
                    error = "HEVC sample contains no NAL units";
                    return false;
                }
            }

            bool have_vps = false;
            bool have_sps = false;
            bool have_pps = false;
            for (const Span& span : sample_nals)
            {
                if (span.size < 2)
                {
                    error = "HEVC sample NAL is too short";
                    return false;
                }
                const uint8_t type = (span.data[0] >> 1) & 0x3fu;
                if (type == 32)
                    have_vps = true;
                else if (type == 33)
                    have_sps = true;
                else if (type == 34)
                    have_pps = true;
            }

            out.clear();
            const auto append_start_code = [&out]() {
                out.push_back(0);
                out.push_back(0);
                out.push_back(0);
                out.push_back(1);
            };
            for (const auto& nal : item.hevc.parameter_sets)
            {
                if (nal.size() < 2)
                    continue;
                const uint8_t type = (nal[0] >> 1) & 0x3fu;
                if ((type == 32 && have_vps) || (type == 33 && have_sps) ||
                    (type == 34 && have_pps))
                    continue;
                if (out.size() + nal.size() + 4 > kMaxSingleImageBytes)
                {
                    error = "HEVC access unit exceeds the byte budget";
                    return false;
                }
                append_start_code();
                out.insert(out.end(), nal.begin(), nal.end());
            }
            for (const Span& span : sample_nals)
            {
                if (out.size() + span.size + 4 > kMaxSingleImageBytes)
                {
                    error = "HEVC access unit exceeds the byte budget";
                    return false;
                }
                append_start_code();
                out.insert(out.end(), span.data, span.data + span.size);
            }
            return true;
        }

        bool HasAv1SequenceHeader(const uint8_t* data, size_t size)
        {
            size_t pos = 0;
            int obus = 0;
            while (pos < size && obus++ < 64)
            {
                const uint8_t header = data[pos++];
                if ((header & 0x80u) != 0)
                    return false;
                const uint8_t type = (header >> 3) & 0x0fu;
                const bool extension = (header & 0x04u) != 0;
                const bool has_size = (header & 0x02u) != 0;
                if (extension)
                {
                    if (pos >= size)
                        return false;
                    ++pos;
                }
                if (!has_size)
                    return false;
                uint64_t obu_size = 0;
                int shift = 0;
                bool done = false;
                for (int i = 0; i < 8 && pos < size; ++i)
                {
                    const uint8_t byte = data[pos++];
                    obu_size |= static_cast<uint64_t>(byte & 0x7fu) << shift;
                    if ((byte & 0x80u) == 0)
                    {
                        done = true;
                        break;
                    }
                    shift += 7;
                }
                if (!done)
                    return false;
                if (obu_size > size - pos)
                    return false;
                if (type == 1)
                    return true;
                pos += static_cast<size_t>(obu_size);
            }
            return false;
        }

        bool BuildAv1Sample(const ImageItem& item,
            const std::vector<uint8_t>& sample, std::vector<uint8_t>& out,
            std::string& error)
        {
            if (sample.empty())
            {
                error = "AV1 sample is empty";
                return false;
            }
            out.clear();
            if (!item.av1.config_obus.empty() &&
                !HasAv1SequenceHeader(sample.data(), sample.size()))
            {
                if (item.av1.config_obus.size() + sample.size() >
                    kMaxSingleImageBytes)
                {
                    error = "AV1 sample exceeds the byte budget";
                    return false;
                }
                out.insert(out.end(), item.av1.config_obus.begin(),
                    item.av1.config_obus.end());
            }
            out.insert(out.end(), sample.begin(), sample.end());
            return true;
        }

        IvpStatus ReadImageItemBytes(FileReader& file, const ImageItem& item,
            std::vector<uint8_t>& out, std::string& error)
        {
            if (item.total_bytes > kMaxSingleImageBytes)
            {
                error = "item " + std::to_string(item.item_id) +
                    " exceeds the single-image byte budget";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            out.clear();
            out.reserve(static_cast<size_t>(item.total_bytes));
            for (const Extent& extent : item.extents)
            {
                std::vector<uint8_t> part;
                if (!file.ReadVector(extent.offset, extent.length, part, error))
                    return IVP_STATUS_IO_ERROR;
                out.insert(out.end(), part.begin(), part.end());
            }
            if (out.empty())
            {
                error = "item " + std::to_string(item.item_id) +
                    " has no compressed bytes";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            return IVP_STATUS_OK;
        }

        bool BuildDecodeData(const ImageItem& item,
            const std::vector<uint8_t>& sample, std::vector<uint8_t>& data,
            std::string& error)
        {
            if (item.codec == IVP_LOAD_CODEC_HEVC)
                return BuildHevcAccessUnit(item, sample, data, error);
            if (item.codec == IVP_LOAD_CODEC_AV1)
                return BuildAv1Sample(item, sample, data, error);
            error = "unsupported codec for item " + std::to_string(item.item_id);
            return false;
        }

        IvpStatus DecodeOneItem(FileReader& file, BackendSet* backends,
            const ImageItem& item, uint32_t target_format, uint64_t max_pixels,
            DecodedTile& out, std::string& error)
        {
            const uint64_t limit = max_pixels != 0 ? max_pixels
                                                   : kDefaultMaxTilePixels;
            const uint64_t pixels =
                static_cast<uint64_t>(item.width) * item.height;
            if (pixels > limit)
            {
                error = "item " + std::to_string(item.item_id) +
                    " exceeds the decode pixel budget";
                return IVP_STATUS_OUT_OF_MEMORY;
            }
            if (!IsSupportedOutputFormat(target_format))
            {
                error = "requested output format is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (backends == nullptr)
            {
                error = "no decode backend set is attached";
                return IVP_STATUS_UNSUPPORTED;
            }
            std::vector<uint8_t> sample;
            const IvpStatus read_status =
                ReadImageItemBytes(file, item, sample, error);
            if (read_status != IVP_STATUS_OK)
                return read_status;
            std::vector<uint8_t> data;
            if (!BuildDecodeData(item, sample, data, error))
                return IVP_STATUS_PLUGIN_ERROR;

            DecodeBlockRequest request;
            request.codec = item.codec;
            request.data = data.data();
            request.size = data.size();
            request.width = item.width;
            request.height = item.height;
            request.target_format = target_format;
            DecodedTile decoded;
            const IvpStatus status =
                backends->DecodePixels(request, decoded, error);
            if (status != IVP_STATUS_OK)
                return status;
            if (decoded.width != item.width ||
                decoded.height != item.height ||
                decoded.format != target_format)
            {
                error = "decoded item geometry or format disagrees with its declaration";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            decoded.source_bytes = sample.size();
            out = std::move(decoded);
            return IVP_STATUS_OK;
        }

        class IsobmffAdapter final : public FormatAdapter
        {
        public:
            IsobmffAdapter(std::shared_ptr<FileReader> file,
                BackendSet* backends, uint32_t container, bool grid,
                uint32_t out_w, uint32_t out_h, uint32_t rows, uint32_t cols,
                uint32_t cell_w, uint32_t cell_h,
                std::vector<ImageItem> color_cells,
                std::vector<ImageItem> alpha_cells, bool has_thumb,
                ImageItem thumb)
                : file_(std::move(file)), backends_(backends),
                  container_(container), grid_(grid),
                  out_w_(out_w), out_h_(out_h), rows_(rows), cols_(cols),
                  cell_w_(cell_w), cell_h_(cell_h),
                  color_cells_(std::move(color_cells)),
                  alpha_cells_(std::move(alpha_cells)), thumb_(std::move(thumb))
            {
                LevelInfo level;
                level.width = out_w_;
                level.height = out_h_;
                level.tile_width = grid_ ? cell_w_ : 0;
                level.tile_height = grid_ ? cell_h_ : 0;
                level.tiles_x = grid_ ? cols_ : 0;
                level.tiles_y = grid_ ? rows_ : 0;
                level.compression = color_cells_.empty()
                    ? IVP_LOAD_CODEC_UNKNOWN
                    : color_cells_.front().codec;
                level.format = IVP_FORMAT_RGBA8;
                uint32_t max_depth = 8;
                for (const ImageItem& item : color_cells_)
                    max_depth = std::max(max_depth, item.bit_depth);
                for (const ImageItem& item : alpha_cells_)
                    max_depth = std::max(max_depth, item.bit_depth);
                if (max_depth > 8)
                    level.format = IVP_FORMAT_RGBA16;
                level.codec_profile = 0;
                level.flags = grid_ ? IVP_LOAD_LEVEL_GRID
                                    : IVP_LOAD_LEVEL_NO_RANDOM_ACCESS;
                levels_.push_back(level);

                // The thmb item is a whole picture of its own, not a DWT or DC
                // reduction of the coded frames, so it is a level without random
                // access that also carries the preview flag.
                if (has_thumb && thumb_.width != 0 && thumb_.height != 0)
                {
                    LevelInfo preview;
                    preview.width = thumb_.width;
                    preview.height = thumb_.height;
                    preview.tile_width = 0;
                    preview.tile_height = 0;
                    preview.tiles_x = 0;
                    preview.tiles_y = 0;
                    preview.compression = thumb_.codec;
                    preview.format = thumb_.format;
                    preview.codec_profile = 0;
                    preview.flags = IVP_LOAD_LEVEL_NO_RANDOM_ACCESS |
                        IVP_LOAD_LEVEL_PREVIEW_AVAILABLE;
                    levels_.push_back(preview);
                }
            }

            uint32_t Container() const override { return container_; }
            uint32_t SourceFlags() const override
            {
                uint32_t flags = grid_ ? IVP_LOAD_SOURCE_GRID
                                       : (IVP_LOAD_SOURCE_SINGLE_BLOCK |
                                             IVP_LOAD_SOURCE_NO_RANDOM_ACCESS);
                if (levels_.size() > 1)
                    flags |= IVP_LOAD_SOURCE_NATIVE_PYRAMID |
                        IVP_LOAD_SOURCE_PREVIEW_AVAILABLE;
                return flags;
            }
            const char* FormatName() const override
            {
                return container_ == IVP_LOAD_CONTAINER_AVIF ? "AVIF" : "HEIF";
            }
            uint32_t LevelCount() const override
            {
                return static_cast<uint32_t>(levels_.size());
            }
            const LevelInfo& Level(uint32_t index) const override
            {
                return levels_[std::min<size_t>(index, levels_.size() - 1)];
            }
            bool IsSingleBlock() const override { return !grid_; }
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
                if (level >= levels_.size())
                {
                    error = "level index out of range";
                    return false;
                }
                if (level != 0)
                {
                    if (tx != 0 || ty != 0)
                    {
                        error = "preview level only has tile (0, 0)";
                        return false;
                    }
                    out.offset = thumb_.extents.empty()
                        ? 0
                        : thumb_.extents.front().offset;
                    out.size = thumb_.total_bytes;
                    return true;
                }
                if (grid_)
                {
                    if (tx >= cols_ || ty >= rows_)
                    {
                        error = "grid tile index is out of range";
                        return false;
                    }
                }
                else if (tx != 0 || ty != 0)
                {
                    error = "single-block image only has tile (0, 0)";
                    return false;
                }
                const size_t index = grid_
                    ? static_cast<size_t>(ty) * cols_ + tx
                    : 0;
                if (index >= color_cells_.size())
                {
                    error = "grid tile has no backing item";
                    return false;
                }
                const ImageItem& item = color_cells_[index];
                out.offset = item.extents.empty() ? 0 : item.extents.front().offset;
                out.size = item.total_bytes;
                return true;
            }
            IvpStatus DecodeTile(uint32_t level, uint32_t tx, uint32_t ty,
                uint32_t format, uint64_t max_pixels, DecodedTile& out,
                std::string& error) override;
            uint64_t FileSize() const override { return file_->Size(); }

        private:
            std::shared_ptr<FileReader> file_;
            BackendSet* backends_ = nullptr;
            uint32_t container_ = IVP_LOAD_CONTAINER_UNKNOWN;
            bool grid_ = false;
            uint32_t out_w_ = 0;
            uint32_t out_h_ = 0;
            uint32_t rows_ = 0;
            uint32_t cols_ = 0;
            uint32_t cell_w_ = 0;
            uint32_t cell_h_ = 0;
            std::vector<ImageItem> color_cells_;
            std::vector<ImageItem> alpha_cells_;
            ImageItem thumb_;
            std::vector<LevelInfo> levels_;
        };

        IvpStatus IsobmffAdapter::DecodeTile(uint32_t level, uint32_t tx,
            uint32_t ty, uint32_t format, uint64_t max_pixels, DecodedTile& out,
            std::string& error)
        {
            if (level >= levels_.size())
            {
                error = "level index out of range";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            const uint64_t limit = max_pixels != 0 ? max_pixels
                                                   : kDefaultMaxTilePixels;
            // The preview level is one coded picture standing in for the whole
            // frame: no grid, no alpha plane, no cropping.
            if (level != 0)
            {
                if (tx != 0 || ty != 0)
                {
                    error = "preview level only has tile (0, 0)";
                    return IVP_STATUS_INVALID_ARGUMENT;
                }
                const uint32_t preview_target =
                    format == IVP_FORMAT_UNKNOWN ? levels_[level].format : format;
                if (!IsSupportedOutputFormat(preview_target))
                {
                    error = "requested output format is not supported";
                    return IVP_STATUS_UNSUPPORTED;
                }
                const uint64_t preview_pixels =
                    static_cast<uint64_t>(thumb_.width) * thumb_.height;
                if (preview_pixels > limit)
                {
                    error = "preview item exceeds the decode pixel budget";
                    return IVP_STATUS_OUT_OF_MEMORY;
                }
                DecodedTile preview;
                const IvpStatus status = DecodeOneItem(*file_, backends_, thumb_,
                    preview_target, limit, preview, error);
                if (status != IVP_STATUS_OK)
                    return status;
                if (preview.width != thumb_.width ||
                    preview.height != thumb_.height)
                {
                    error = "decoded preview disagrees with its declared geometry";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                out = std::move(preview);
                return IVP_STATUS_OK;
            }
            uint32_t actual_w = 0;
            uint32_t actual_h = 0;
            size_t cell_index = 0;
            if (grid_)
            {
                if (tx >= cols_ || ty >= rows_)
                {
                    error = "grid tile index is out of range";
                    return IVP_STATUS_INVALID_ARGUMENT;
                }
                cell_index = static_cast<size_t>(ty) * cols_ + tx;
                const uint64_t x0 = static_cast<uint64_t>(tx) * cell_w_;
                const uint64_t y0 = static_cast<uint64_t>(ty) * cell_h_;
                actual_w = static_cast<uint32_t>(
                    std::min<uint64_t>(cell_w_, out_w_ - x0));
                actual_h = static_cast<uint32_t>(
                    std::min<uint64_t>(cell_h_, out_h_ - y0));
            }
            else
            {
                if (tx != 0 || ty != 0)
                {
                    error = "single-block image only has tile (0, 0)";
                    return IVP_STATUS_INVALID_ARGUMENT;
                }
                actual_w = out_w_;
                actual_h = out_h_;
            }
            if (cell_index >= color_cells_.size())
            {
                error = "grid tile has no backing item";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const ImageItem& color_item = color_cells_[cell_index];
            const bool has_alpha = !alpha_cells_.empty();
            if (has_alpha && cell_index >= alpha_cells_.size())
            {
                error = "alpha grid is missing a cell";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const ImageItem* alpha_item = has_alpha
                ? &alpha_cells_[cell_index]
                : nullptr;
            const uint32_t target =
                format == IVP_FORMAT_UNKNOWN ? levels_.front().format : format;
            if (!IsSupportedOutputFormat(target))
            {
                error = "requested output format is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            const bool target_has_alpha = FormatChannels(target) >= 4;
            const uint64_t nominal_pixels =
                static_cast<uint64_t>(color_item.width) * color_item.height;
            if (nominal_pixels > limit)
            {
                error = "grid cell exceeds the decode pixel budget";
                return IVP_STATUS_OUT_OF_MEMORY;
            }

            DecodedTile color_tile;
            IvpStatus status = DecodeOneItem(*file_, backends_, color_item,
                target, limit, color_tile, error);
            if (status != IVP_STATUS_OK)
                return status;

            DecodedTile alpha_tile;
            if (has_alpha && target_has_alpha)
            {
                status = DecodeOneItem(*file_, backends_, *alpha_item,
                    alpha_item->format, limit, alpha_tile, error);
                if (status != IVP_STATUS_OK)
                    return status;
            }

            const uint32_t bpp = FormatBytesPerPixel(target);
            out.width = actual_w;
            out.height = actual_h;
            out.format = target;
            out.stride = actual_w * bpp;
            out.pixels.assign(static_cast<size_t>(out.stride) * actual_h, 0);
            for (uint32_t y = 0; y < actual_h; ++y)
            {
                uint8_t* row = out.pixels.data() +
                    static_cast<size_t>(y) * out.stride;
                for (uint32_t x = 0; x < actual_w; ++x)
                {
                    Rgba16 pixel;
                    if (!ReadRgba16(color_tile, x, y, pixel))
                    {
                        error = "decoded color cell is smaller than its tile";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    if (has_alpha && target_has_alpha)
                    {
                        Rgba16 alpha;
                        if (!ReadRgba16(alpha_tile, x, y, alpha))
                        {
                            error = "decoded alpha cell is smaller than its tile";
                            return IVP_STATUS_PLUGIN_ERROR;
                        }
                        pixel.a = alpha.r;
                    }
                    WriteRgba16(target, row, x, pixel);
                }
            }
            out.source_bytes = color_tile.source_bytes +
                alpha_tile.source_bytes;
            out.decode_us = color_tile.decode_us + alpha_tile.decode_us;
            return IVP_STATUS_OK;
        }

        IvpStatus CreateIsobmffAdapterImpl(std::shared_ptr<FileReader> file,
            BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
            std::string& error)
        {
            ParsedFile parsed;
            if (!ParseTopLevel(*file, parsed, error))
                return LooksUnsupported(error) ? IVP_STATUS_UNSUPPORTED
                                               : IVP_STATUS_PLUGIN_ERROR;
            if (!ApplyIlocEntries(parsed, error))
                return IVP_STATUS_PLUGIN_ERROR;
            if (parsed.has_moov)
            {
                error = "ISOBMFF image sequences are not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (!parsed.has_ftyp)
            {
                error = "ISOBMFF file is missing ftyp";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (!parsed.has_meta)
            {
                error = "ISOBMFF file is missing meta";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (parsed.has_protection)
            {
                error = "protected ISOBMFF content is not supported";
                return IVP_STATUS_UNSUPPORTED;
            }
            if (!parsed.has_pitm)
            {
                error = "ISOBMFF file is missing pitm";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (parsed.primary_id == 0)
            {
                error = "pitm has a zero item ID";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            auto primary_found = parsed.item_index.find(parsed.primary_id);
            if (primary_found == parsed.item_index.end())
            {
                error = "pitm references missing item " +
                    std::to_string(parsed.primary_id);
                return IVP_STATUS_PLUGIN_ERROR;
            }
            const std::string& primary_type =
                parsed.items[primary_found->second].type;
            GridInfo grid;
            std::vector<ImageItem> color_cells;
            std::vector<ImageItem> alpha_cells;
            bool has_alpha = false;
            bool is_grid = false;
            uint32_t out_w = 0;
            uint32_t out_h = 0;
            if (TypeEquals(primary_type, "grid"))
            {
                is_grid = true;
                if (!ResolveGrid(*file, parsed, backends, parsed.primary_id,
                        grid, color_cells, alpha_cells, has_alpha, error))
                {
                    return LooksUnsupported(error) ? IVP_STATUS_UNSUPPORTED
                                                   : IVP_STATUS_PLUGIN_ERROR;
                }
                out_w = grid.out_w;
                out_h = grid.out_h;
            }
            else if (TypeEquals(primary_type, "hvc1") ||
                TypeEquals(primary_type, "hev1") ||
                TypeEquals(primary_type, "av01"))
            {
                if (!ResolveDirect(*file, parsed, backends, parsed.primary_id,
                        color_cells, alpha_cells, has_alpha, out_w, out_h,
                        error))
                {
                    return LooksUnsupported(error) ? IVP_STATUS_UNSUPPORTED
                                                   : IVP_STATUS_PLUGIN_ERROR;
                }
            }
            else
            {
                error = "primary item has unsupported type " +
                    TypeName(primary_type);
                return IVP_STATUS_UNSUPPORTED;
            }

            if (has_alpha && alpha_cells.size() != color_cells.size())
            {
                error = "alpha cell count disagrees with color cells";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (color_cells.empty())
            {
                error = "ISOBMFF image contains no cells";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (!is_grid)
            {
                // Grid metadata is unused for direct images; the adapter uses
                // the primary item's dimensions.
                if (out_w == 0 || out_h == 0)
                {
                    error = "ISOBMFF image has zero dimensions";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
            }

            // The thumbnail is optional in every sense: no thmb reference, an
            // item that cannot be decoded, or one that is not a reduction of the
            // master all just leave the source with its single full-resolution
            // level.
            ImageItem thumb;
            const bool has_thumb = FindThumbnailItem(*file, parsed, backends,
                parsed.primary_id, out_w, out_h, thumb);

            out = std::make_unique<IsobmffAdapter>(
                std::move(file), backends, parsed.container, is_grid, out_w,
                out_h, grid.rows, grid.cols, grid.cell_w, grid.cell_h,
                std::move(color_cells), std::move(alpha_cells), has_thumb,
                std::move(thumb));
            return IVP_STATUS_OK;
        }
    } // namespace

    IvpStatus CreateIsobmffAdapter(std::shared_ptr<FileReader> file,
        BackendSet* backends, std::unique_ptr<FormatAdapter>& out,
        std::string& error)
    {
        if (file == nullptr)
        {
            error = "ISOBMFF source is missing a file reader";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        return CreateIsobmffAdapterImpl(std::move(file), backends, out, error);
    }
} // namespace imageloader
