#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "decoder_hevc_cpu.h"
#include "imageloader/loader_contract.h"
#include "loader_session.h"
#include "pixel_format.h"
#include "tile_buffer_pool.h"
#include "tile_cache.h"
#include "view_compose.h"
#include "view_renderer.h"
#ifdef IMAGELOADER_HAS_D3D12
#include "decoder_d3d12.h"
#include "gpu_context.h"
#include "nv12_convert.h"
#endif

namespace
{
    int g_failures = 0;

    void Check(bool condition, const char* what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what);
        std::fflush(stdout);
        ++g_failures;
    }

    void Put16(std::vector<uint8_t>& out, uint16_t v)
    {
        out.push_back(static_cast<uint8_t>(v & 0xffu));
        out.push_back(static_cast<uint8_t>(v >> 8));
    }

    void Put32(std::vector<uint8_t>& out, uint32_t v)
    {
        out.push_back(static_cast<uint8_t>(v & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
    }

    struct Entry
    {
        uint16_t tag;
        uint16_t type;
        uint32_t count;
        uint32_t value;
    };

    std::vector<uint8_t> MakeTiledTiff()
    {
        const uint32_t width = 4;
        const uint32_t height = 4;
        const uint32_t tile_w = 2;
        const uint32_t tile_h = 2;
        const uint32_t tiles_x = 2;
        const uint32_t tiles_y = 2;
        auto pixel = [](uint32_t x, uint32_t y) {
            return std::array<uint8_t, 3>{
                static_cast<uint8_t>(10 + x * 20),
                static_cast<uint8_t>(20 + y * 20),
                30};
        };
        std::vector<uint8_t> data;
        for (uint32_t ty = 0; ty < tiles_y; ++ty)
        {
            for (uint32_t tx = 0; tx < tiles_x; ++tx)
            {
                for (uint32_t y = 0; y < tile_h; ++y)
                {
                    for (uint32_t x = 0; x < tile_w; ++x)
                    {
                        const auto p = pixel(tx * tile_w + x, ty * tile_h + y);
                        data.insert(data.end(), p.begin(), p.end());
                    }
                }
            }
        }
        const uint32_t tile_bytes = tile_w * tile_h * 3;
        const uint32_t tile_count = tiles_x * tiles_y;
        const uint32_t ifd_offset = static_cast<uint32_t>(8 + data.size());
        const uint32_t entry_count = 12;
        const uint32_t ifd_size = 2 + entry_count * 12 + 4;
        const uint32_t bits_offset = ifd_offset + ifd_size;
        const uint32_t tile_offsets_offset = bits_offset + 6;
        const uint32_t tile_counts_offset = tile_offsets_offset + tile_count * 4;

        std::vector<uint8_t> out;
        out.push_back('I');
        out.push_back('I');
        Put16(out, 42);
        Put32(out, ifd_offset);
        out.insert(out.end(), data.begin(), data.end());

        Put16(out, entry_count);
        auto add = [&](uint16_t tag, uint16_t type, uint32_t count, uint32_t value) {
            Put16(out, tag);
            Put16(out, type);
            Put32(out, count);
            Put32(out, value);
        };
        add(256, 4, 1, width);
        add(257, 4, 1, height);
        add(258, 3, 3, bits_offset);
        add(259, 3, 1, 1);
        add(262, 3, 1, 2);
        add(277, 3, 1, 3);
        add(284, 3, 1, 1);
        add(322, 4, 1, tile_w);
        add(323, 4, 1, tile_h);
        add(324, 4, tile_count, tile_offsets_offset);
        add(325, 4, tile_count, tile_counts_offset);
        add(339, 3, 1, 1);
        Put32(out, 0);

        Put16(out, 8); Put16(out, 8); Put16(out, 8);
        for (uint32_t i = 0; i < tile_count; ++i)
            Put32(out, static_cast<uint32_t>(8 + i * tile_bytes));
        for (uint32_t i = 0; i < tile_count; ++i)
            Put32(out, tile_bytes);
        return out;
    }

    void Put64(std::vector<uint8_t>& out, uint64_t v)
    {
        Put32(out, static_cast<uint32_t>(v & 0xffffffffull));
        Put32(out, static_cast<uint32_t>(v >> 32));
    }

    std::vector<uint8_t> MakeBigTiffPyramid()
    {
        const uint64_t base_offset = 16;
        const uint64_t lvl1_offset = 64;
        const uint64_t ifd0_offset = 76;
        const uint64_t ifd0_size = 8 + 12 * 20 + 8;
        const uint64_t bits0_offset = ifd0_offset + ifd0_size;
        const uint64_t offsets0_offset = bits0_offset + 6;
        const uint64_t counts0_offset = offsets0_offset + 32;
        const uint64_t ifd1_offset = counts0_offset + 32;
        const uint64_t bits1_offset = ifd1_offset + (8 + 11 * 20 + 8);

        std::vector<uint8_t> out;
        out.push_back('I');
        out.push_back('I');
        Put16(out, 43);
        Put16(out, 8);
        Put16(out, 0);
        Put64(out, ifd0_offset);

        auto pixel0 = [](uint32_t x, uint32_t y) {
            return std::array<uint8_t, 3>{static_cast<uint8_t>(10 + x * 20),
                static_cast<uint8_t>(20 + y * 20), 30};
        };
        for (uint32_t ty = 0; ty < 2; ++ty)
            for (uint32_t tx = 0; tx < 2; ++tx)
                for (uint32_t y = 0; y < 2; ++y)
                    for (uint32_t x = 0; x < 2; ++x)
                    {
                        const auto p = pixel0(tx * 2 + x, ty * 2 + y);
                        out.insert(out.end(), p.begin(), p.end());
                    }
        auto pixel1 = [](uint32_t x, uint32_t y) {
            return std::array<uint8_t, 3>{static_cast<uint8_t>(90 + x * 10),
                static_cast<uint8_t>(100 + y * 10), 110};
        };
        for (uint32_t y = 0; y < 2; ++y)
            for (uint32_t x = 0; x < 2; ++x)
            {
                const auto p = pixel1(x, y);
                out.insert(out.end(), p.begin(), p.end());
            }

        auto put_entry = [&](uint16_t tag, uint16_t type, uint64_t count,
                             uint64_t value) {
            Put16(out, tag);
            Put16(out, type);
            Put64(out, count);
            Put64(out, value);
        };
        const uint64_t bits_inline = 8ull | (8ull << 16) | (8ull << 32);
        Put64(out, 12);
        put_entry(256, 4, 1, 4);
        put_entry(257, 4, 1, 4);
        put_entry(258, 3, 3, bits_inline);
        put_entry(259, 3, 1, 1);
        put_entry(262, 3, 1, 2);
        put_entry(277, 3, 1, 3);
        put_entry(284, 3, 1, 1);
        put_entry(322, 4, 1, 2);
        put_entry(323, 4, 1, 2);
        put_entry(324, 16, 4, offsets0_offset);
        put_entry(325, 16, 4, counts0_offset);
        put_entry(330, 18, 1, ifd1_offset);
        Put64(out, 0);
        Put16(out, 8); Put16(out, 8); Put16(out, 8);
        for (uint32_t i = 0; i < 4; ++i)
            Put64(out, base_offset + i * 12);
        for (uint32_t i = 0; i < 4; ++i)
            Put64(out, 12);

        Put64(out, 11);
        put_entry(256, 4, 1, 2);
        put_entry(257, 4, 1, 2);
        put_entry(258, 3, 3, bits_inline);
        put_entry(259, 3, 1, 1);
        put_entry(262, 3, 1, 2);
        put_entry(277, 3, 1, 3);
        put_entry(284, 3, 1, 1);
        put_entry(322, 4, 1, 2);
        put_entry(323, 4, 1, 2);
        put_entry(324, 16, 1, lvl1_offset);
        put_entry(325, 16, 1, 12);
        Put64(out, 0);
        Put16(out, 8); Put16(out, 8); Put16(out, 8);
        return out;
    }

    std::vector<uint8_t> PackBitsEncode(const std::vector<uint8_t>& raw)
    {
        std::vector<uint8_t> out;
        size_t i = 0;
        while (i < raw.size())
        {
            size_t run = 1;
            while (i + run < raw.size() && run < 128 && raw[i + run] == raw[i])
                ++run;
            if (run >= 2)
            {
                out.push_back(static_cast<uint8_t>(1 - static_cast<int>(run)));
                out.push_back(raw[i]);
                i += run;
            }
            else
            {
                size_t literal = 0;
                while (i + literal < raw.size() && literal < 128)
                {
                    if (i + literal + 1 < raw.size() &&
                        raw[i + literal] == raw[i + literal + 1])
                        break;
                    ++literal;
                }
                if (literal == 0)
                    literal = 1;
                out.push_back(static_cast<uint8_t>(literal - 1));
                out.insert(out.end(), raw.begin() + static_cast<ptrdiff_t>(i),
                    raw.begin() + static_cast<ptrdiff_t>(i + literal));
                i += literal;
            }
        }
        return out;
    }

    std::vector<uint8_t> LzwLiteralEncode(const std::vector<uint8_t>& raw)
    {
        std::vector<uint8_t> bits;
        auto write = [&](uint32_t code, int width) {
            for (int b = width - 1; b >= 0; --b)
                bits.push_back(static_cast<uint8_t>((code >> b) & 1u));
        };
        write(256, 9);
        for (uint8_t byte : raw)
            write(byte, 9);
        write(257, 9);
        std::vector<uint8_t> out((bits.size() + 7) / 8, 0);
        for (size_t i = 0; i < bits.size(); ++i)
            out[i / 8] |= static_cast<uint8_t>(bits[i] << (7 - (i % 8)));
        return out;
    }

    struct TiffSpec
    {
        uint32_t width = 4;
        uint32_t height = 4;
        uint32_t tile_width = 2;
        uint32_t tile_height = 2;
        uint16_t bits = 8;
        uint16_t samples = 3;
        uint16_t photometric = 2;
        uint16_t compression = 1;
        uint16_t planar = 1;
        uint16_t predictor = 1;
        uint16_t sample_format = 1;
        bool tiled = true;
        bool omit_counts = false;
        bool big_endian = false;
        // Malformed-input knobs: they write header values that no real encoder
        // would produce so the parser guards can be exercised.
        bool next_ifd_self = false;
        uint32_t sub_ifd_self = 0;
        std::vector<uint32_t> sub_ifd_offsets;
        bool far_offsets = false;
        uint32_t forced_count = 0;
        std::vector<uint8_t> jpeg_tables;
        std::vector<uint8_t> color_map;
        std::vector<std::vector<uint8_t>> blocks;
    };

    std::vector<uint8_t> BuildClassicTiff(const TiffSpec& spec)
    {
        auto put16 = [&](std::vector<uint8_t>& out, uint16_t value) {
            if (spec.big_endian)
            {
                out.push_back(static_cast<uint8_t>(value >> 8));
                out.push_back(static_cast<uint8_t>(value));
            }
            else
            {
                Put16(out, value);
            }
        };
        auto put32 = [&](std::vector<uint8_t>& out, uint32_t value) {
            if (spec.big_endian)
            {
                out.push_back(static_cast<uint8_t>(value >> 24));
                out.push_back(static_cast<uint8_t>(value >> 16));
                out.push_back(static_cast<uint8_t>(value >> 8));
                out.push_back(static_cast<uint8_t>(value));
            }
            else
            {
                Put32(out, value);
            }
        };
        struct TagDef
        {
            uint16_t tag;
            uint16_t type;
            uint32_t count;
            uint32_t value;
            std::vector<uint8_t> ext;
        };
        std::vector<TagDef> tags;
        auto add = [&](uint16_t tag, uint16_t type, uint32_t count,
                       uint32_t value) {
            tags.push_back(TagDef{tag, type, count, value, {}});
        };
        std::vector<uint8_t> bits;
        for (uint16_t i = 0; i < spec.samples; ++i)
            put16(bits, spec.bits);
        if (bits.size() <= 4)
        {
            uint32_t inline_bits = 0;
            for (size_t i = 0; i < bits.size(); ++i)
            {
                const size_t shift = spec.big_endian
                    ? (3u - i) * 8u
                    : i * 8u;
                inline_bits |= static_cast<uint32_t>(bits[i]) << shift;
            }
            add(258, 3, spec.samples, inline_bits);
        }
        else
        {
            tags.push_back(TagDef{258, 3, spec.samples, 0, bits});
        }
        add(256, 4, 1, spec.width);
        add(257, 4, 1, spec.height);
        add(259, 3, 1, spec.compression);
        add(262, 3, 1, spec.photometric);
        add(277, 3, 1, spec.samples);
        add(284, 3, 1, spec.planar);
        if (spec.predictor != 1)
            add(317, 3, 1, spec.predictor);
        if (spec.sample_format != 1)
            add(339, 3, 1, spec.sample_format);
        if (!spec.color_map.empty())
            tags.push_back(TagDef{320, 3,
                static_cast<uint32_t>(spec.color_map.size() / 2), 0,
                spec.color_map});
        if (!spec.jpeg_tables.empty())
            tags.push_back(TagDef{347, 7,
                static_cast<uint32_t>(spec.jpeg_tables.size()), 0,
                spec.jpeg_tables});
        if (spec.tiled)
        {
            add(322, 4, 1, spec.tile_width);
            add(323, 4, 1, spec.tile_height);
        }
        else
        {
            add(278, 4, 1, spec.tile_height);
        }

        std::vector<uint8_t> data;
        std::vector<uint32_t> offsets;
        std::vector<uint32_t> counts;
        for (const auto& block : spec.blocks)
        {
            offsets.push_back(static_cast<uint32_t>(8 + data.size()));
            counts.push_back(static_cast<uint32_t>(block.size()));
            data.insert(data.end(), block.begin(), block.end());
        }
        if (spec.far_offsets)
        {
            for (uint32_t& v : offsets)
                v = 0xFFFFFF00u;
        }
        if (spec.forced_count != 0)
        {
            for (uint32_t& v : counts)
                v = spec.forced_count;
        }
        // The directory starts right after the block payload, which is known
        // before the tags are laid out; SubIFD self-references need it.
        const uint32_t ifd_offset = static_cast<uint32_t>(8 + data.size());
        std::vector<uint8_t> off_bytes;
        std::vector<uint8_t> count_bytes;
        for (uint32_t v : offsets)
            put32(off_bytes, v);
        for (uint32_t v : counts)
            put32(count_bytes, v);
        const uint32_t block_count = static_cast<uint32_t>(counts.size());
        if (spec.tiled)
        {
            tags.push_back(TagDef{324, 4, block_count,
                block_count == 1 ? offsets[0] : 0,
                block_count == 1 ? std::vector<uint8_t>{} : off_bytes});
            if (!spec.omit_counts)
            {
                tags.push_back(TagDef{325, 4, block_count,
                    block_count == 1 ? counts[0] : 0,
                    block_count == 1 ? std::vector<uint8_t>{} : count_bytes});
            }
        }
        else
        {
            tags.push_back(TagDef{273, 4, block_count,
                block_count == 1 ? offsets[0] : 0,
                block_count == 1 ? std::vector<uint8_t>{} : off_bytes});
            if (!spec.omit_counts)
            {
                tags.push_back(TagDef{279, 4, block_count,
                    block_count == 1 ? counts[0] : 0,
                    block_count == 1 ? std::vector<uint8_t>{} : count_bytes});
            }
        }
        if (spec.sub_ifd_self != 0 || !spec.sub_ifd_offsets.empty())
        {
            std::vector<uint32_t> values = spec.sub_ifd_offsets;
            for (uint32_t i = 0; i < spec.sub_ifd_self; ++i)
                values.push_back(ifd_offset);
            std::vector<uint8_t> ext;
            for (uint32_t v : values)
                put32(ext, v);
            // A single LONG fits the 4-byte value field, so it must stay inline;
            // the parser only follows a pointer when the count exceeds it.
            const bool inline_value = values.size() == 1;
            tags.push_back(TagDef{330, 4, static_cast<uint32_t>(values.size()),
                inline_value ? values[0] : 0,
                inline_value ? std::vector<uint8_t>{} : ext});
        }
        std::sort(tags.begin(), tags.end(),
            [](const TagDef& a, const TagDef& b) { return a.tag < b.tag; });

        const uint32_t ifd_size = 2 +
            static_cast<uint32_t>(tags.size()) * 12u + 4u;
        uint32_t aux_cursor = ifd_offset + ifd_size;
        std::vector<uint8_t> aux;
        for (auto& t : tags)
        {
            if (t.ext.empty())
                continue;
            t.value = aux_cursor;
            aux.insert(aux.end(), t.ext.begin(), t.ext.end());
            aux_cursor += static_cast<uint32_t>(t.ext.size());
        }

        std::vector<uint8_t> out;
        out.push_back(spec.big_endian ? 'M' : 'I');
        out.push_back(spec.big_endian ? 'M' : 'I');
        put16(out, 42);
        put32(out, ifd_offset);
        out.insert(out.end(), data.begin(), data.end());
        put16(out, static_cast<uint16_t>(tags.size()));
        for (const auto& t : tags)
        {
            put16(out, t.tag);
            put16(out, t.type);
            put32(out, t.count);
            if (t.type == 3 && t.count == 1)
            {
                put16(out, static_cast<uint16_t>(t.value));
                put16(out, 0);
            }
            else
            {
                put32(out, t.value);
            }
        }
        put32(out, spec.next_ifd_self ? ifd_offset : 0u);
        out.insert(out.end(), aux.begin(), aux.end());
        return out;
    }

    std::vector<std::array<uint8_t, 3>> TiledPixels()
    {
        std::vector<std::array<uint8_t, 3>> pixels;
        for (uint32_t y = 0; y < 4; ++y)
            for (uint32_t x = 0; x < 4; ++x)
                pixels.push_back({static_cast<uint8_t>(10 + x * 20),
                    static_cast<uint8_t>(20 + y * 20), 30});
        return pixels;
    }

    std::vector<std::vector<uint8_t>> RawRgbTiles()
    {
        const auto pixels = TiledPixels();
        std::vector<std::vector<uint8_t>> blocks;
        for (uint32_t ty = 0; ty < 2; ++ty)
            for (uint32_t tx = 0; tx < 2; ++tx)
            {
                std::vector<uint8_t> raw;
                for (uint32_t y = 0; y < 2; ++y)
                    for (uint32_t x = 0; x < 2; ++x)
                    {
                        const auto& p = pixels[(ty * 2 + y) * 4 + tx * 2 + x];
                        raw.insert(raw.end(), p.begin(), p.end());
                    }
                blocks.push_back(std::move(raw));
            }
        return blocks;
    }

    std::vector<uint8_t> MakePackBitsPredictorTiff()
    {
        TiffSpec spec;
        spec.compression = 32773;
        spec.predictor = 2;
        auto raw_tiles = RawRgbTiles();
        for (const auto& raw : raw_tiles)
        {
            std::vector<uint8_t> encoded(raw.size(), 0);
            for (size_t i = 0; i < raw.size(); ++i)
            {
                const uint8_t left = (i % 6u) >= 3u ? raw[i - 3] : 0;
                encoded[i] = static_cast<uint8_t>(raw[i] - left);
            }
            spec.blocks.push_back(PackBitsEncode(encoded));
        }
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeLzwPredictor16Tiff()
    {
        TiffSpec spec;
        spec.width = 4;
        spec.height = 4;
        spec.bits = 16;
        spec.compression = 5;
        spec.predictor = 2;
        const auto pixels = TiledPixels();
        for (uint32_t ty = 0; ty < 2; ++ty)
            for (uint32_t tx = 0; tx < 2; ++tx)
            {
                std::vector<uint8_t> encoded;
                for (uint32_t y = 0; y < 2; ++y)
                {
                    std::vector<uint16_t> row;
                    for (uint32_t x = 0; x < 2; ++x)
                    {
                        const auto& p = pixels[(ty * 2 + y) * 4 + tx * 2 + x];
                        row.push_back(static_cast<uint16_t>(p[0] * 257u));
                        row.push_back(static_cast<uint16_t>(p[1] * 257u));
                        row.push_back(static_cast<uint16_t>(p[2] * 257u));
                    }
                    for (size_t i = 0; i < row.size(); ++i)
                    {
                        const uint16_t diff = i >= 3
                            ? static_cast<uint16_t>(row[i] - row[i - 3])
                            : row[i];
                        Put16(encoded, diff);
                    }
                }
                spec.blocks.push_back(LzwLiteralEncode(encoded));
            }
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeLzwTiff()
    {
        TiffSpec spec;
        spec.compression = 5;
        for (const auto& raw : RawRgbTiles())
            spec.blocks.push_back(LzwLiteralEncode(raw));
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakePlanarTiff()
    {
        TiffSpec spec;
        spec.planar = 2;
        const auto pixels = TiledPixels();
        for (uint32_t plane = 0; plane < 3; ++plane)
            for (uint32_t ty = 0; ty < 2; ++ty)
                for (uint32_t tx = 0; tx < 2; ++tx)
                {
                    std::vector<uint8_t> raw;
                    for (uint32_t y = 0; y < 2; ++y)
                        for (uint32_t x = 0; x < 2; ++x)
                            raw.push_back(pixels[(ty * 2 + y) * 4 + tx * 2 + x][plane]);
                    spec.blocks.push_back(std::move(raw));
                }
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeStripTiff()
    {
        TiffSpec spec;
        spec.tiled = false;
        spec.tile_width = 4;
        spec.tile_height = 2;
        const auto pixels = TiledPixels();
        for (uint32_t strip = 0; strip < 2; ++strip)
        {
            std::vector<uint8_t> raw;
            for (uint32_t y = 0; y < 2; ++y)
                for (uint32_t x = 0; x < 4; ++x)
                {
                    const auto& p = pixels[(strip * 2 + y) * 4 + x];
                    raw.insert(raw.end(), p.begin(), p.end());
                }
            spec.blocks.push_back(std::move(raw));
        }
        return BuildClassicTiff(spec);
    }

    // Deterministic pattern whose 2x2 and 4x4 averages differ from every single
    // source sample, so a box-filtered level cannot pass by copying a pixel.
    std::array<uint8_t, 3> SynthPatternPixel(uint32_t x, uint32_t y)
    {
        return {static_cast<uint8_t>((x * 7u + y * 13u) % 251u),
            static_cast<uint8_t>((x * 29u + y * 5u) % 241u),
            static_cast<uint8_t>((x * 3u + y * 47u) % 239u)};
    }

    std::vector<uint8_t> MakeSyntheticPyramidTiff(uint32_t width = 1027,
        uint32_t height = 1027, uint32_t rows_per_strip = 16, bool tiled = false)
    {
        TiffSpec spec;
        spec.width = width;
        spec.height = height;
        spec.tiled = tiled;
        if (tiled)
        {
            const uint32_t tile = 512;
            spec.tile_width = tile;
            spec.tile_height = tile;
            for (uint32_t ty = 0; ty < height / tile; ++ty)
                for (uint32_t tx = 0; tx < width / tile; ++tx)
                {
                    std::vector<uint8_t> raw;
                    for (uint32_t y = 0; y < tile; ++y)
                        for (uint32_t x = 0; x < tile; ++x)
                        {
                            const auto p = SynthPatternPixel(tx * tile + x,
                                ty * tile + y);
                            raw.insert(raw.end(), p.begin(), p.end());
                        }
                    spec.blocks.push_back(std::move(raw));
                }
            return BuildClassicTiff(spec);
        }
        spec.tile_width = width;
        spec.tile_height = rows_per_strip;
        for (uint32_t y0 = 0; y0 < height; y0 += rows_per_strip)
        {
            const uint32_t rows = std::min(rows_per_strip, height - y0);
            std::vector<uint8_t> raw;
            for (uint32_t y = 0; y < rows; ++y)
                for (uint32_t x = 0; x < width; ++x)
                {
                    const auto p = SynthPatternPixel(x, y0 + y);
                    raw.insert(raw.end(), p.begin(), p.end());
                }
            spec.blocks.push_back(std::move(raw));
        }
        return BuildClassicTiff(spec);
    }

    constexpr uint32_t kSynthWidth = 1027;
    constexpr uint32_t kSynthHeight = 1027;

    // Largest 8-bit difference between a decoded reduced level tile and the exact
    // box average of the source block it covers. One step of slack covers the
    // 16-bit rounding the decoder does before packing back to 8 bits.
    int MaxBoxError(const std::vector<uint8_t>& tile, const IvpBufferDesc& desc,
        uint32_t shift, uint32_t first_row)
    {
        const uint32_t factor = 1u << shift;
        const uint32_t rows = static_cast<uint32_t>(desc.height);
        const uint32_t cols = static_cast<uint32_t>(desc.width);
        int worst = 0;
        for (uint32_t y = 0; y < rows; ++y)
            for (uint32_t x = 0; x < cols; ++x)
                for (uint32_t c = 0; c < 3; ++c)
                {
                    uint32_t sum = 0;
                    uint32_t count = 0;
                    for (uint32_t dy = 0; dy < factor; ++dy)
                        for (uint32_t dx = 0; dx < factor; ++dx)
                        {
                            const uint32_t sx = x * factor + dx;
                            const uint32_t sy = (first_row + y) * factor + dy;
                            if (sx >= kSynthWidth || sy >= kSynthHeight)
                                continue;
                            sum += SynthPatternPixel(sx, sy)[c];
                            ++count;
                        }
                    if (count == 0)
                        continue;
                    const int want = static_cast<int>((sum + count / 2) / count);
                    const int got = tile[(static_cast<size_t>(y) * cols + x) * 3 + c];
                    int diff = got - want;
                    if (diff < 0)
                        diff = -diff;
                    worst = std::max(worst, diff);
                }
        return worst;
    }

    struct TiffPage
    {
        uint32_t width = 512;
        uint32_t height = 512;
        uint32_t rows_per_strip = 16;
        std::string description;
    };

    // Multi-page classic TIFF: pages are chained through the next-IFD pointer, so
    // every offset has to be written after its payload is placed. `BuildClassicTiff`
    // only emits a single directory, hence this builder.
    std::vector<uint8_t> BuildMultiPageTiff(const std::vector<TiffPage>& pages)
    {
        std::vector<uint8_t> out;
        out.push_back('I');
        out.push_back('I');
        Put16(out, 42);
        const size_t first_ifd_pos = out.size();
        Put32(out, 0);
        uint32_t first_ifd = 0;
        size_t previous_link = 0;
        auto patch32 = [&](size_t pos, uint32_t value) {
            out[pos] = static_cast<uint8_t>(value);
            out[pos + 1] = static_cast<uint8_t>(value >> 8);
            out[pos + 2] = static_cast<uint8_t>(value >> 16);
            out[pos + 3] = static_cast<uint8_t>(value >> 24);
        };
        for (const TiffPage& page : pages)
        {
            std::vector<uint32_t> offsets;
            std::vector<uint32_t> counts;
            for (uint32_t y0 = 0; y0 < page.height; y0 += page.rows_per_strip)
            {
                const uint32_t rows = std::min(page.rows_per_strip, page.height - y0);
                offsets.push_back(static_cast<uint32_t>(out.size()));
                for (uint32_t y = 0; y < rows; ++y)
                    for (uint32_t x = 0; x < page.width; ++x)
                    {
                        const auto p = SynthPatternPixel(x, y0 + y);
                        out.insert(out.end(), p.begin(), p.end());
                    }
                counts.push_back(static_cast<uint32_t>(out.size()) - offsets.back());
            }

            struct Entry
            {
                uint16_t tag;
                uint16_t type;
                uint32_t count;
                uint32_t value;
                std::vector<uint8_t> ext;
            };
            std::vector<Entry> entries;
            std::vector<uint8_t> bits;
            Put16(bits, 8);
            Put16(bits, 8);
            Put16(bits, 8);
            std::vector<uint8_t> off_bytes;
            std::vector<uint8_t> count_bytes;
            for (uint32_t v : offsets)
                Put32(off_bytes, v);
            for (uint32_t v : counts)
                Put32(count_bytes, v);
            std::vector<uint8_t> desc(page.description.begin(),
                page.description.end());
            entries.push_back({256, 4, 1, page.width, {}});
            entries.push_back({257, 4, 1, page.height, {}});
            entries.push_back({258, 3, 3, 0, bits});
            entries.push_back({259, 3, 1, 1, {}});
            entries.push_back({262, 3, 1, 2, {}});
            if (!desc.empty())
                entries.push_back({270, 2, static_cast<uint32_t>(desc.size()), 0, desc});
            entries.push_back({273, 4, static_cast<uint32_t>(offsets.size()),
                offsets.size() == 1 ? offsets[0] : 0,
                offsets.size() == 1 ? std::vector<uint8_t>{} : off_bytes});
            entries.push_back({277, 3, 1, 3, {}});
            entries.push_back({278, 4, 1, page.rows_per_strip, {}});
            entries.push_back({279, 4, static_cast<uint32_t>(counts.size()),
                counts.size() == 1 ? counts[0] : 0,
                counts.size() == 1 ? std::vector<uint8_t>{} : count_bytes});
            entries.push_back({284, 3, 1, 1, {}});
            std::sort(entries.begin(), entries.end(),
                [](const Entry& a, const Entry& b) { return a.tag < b.tag; });

            const uint32_t ifd_offset = static_cast<uint32_t>(out.size());
            if (first_ifd == 0)
            {
                first_ifd = ifd_offset;
            }
            else
            {
                patch32(previous_link, ifd_offset);
            }
            const uint32_t ifd_bytes = 2 +
                static_cast<uint32_t>(entries.size()) * 12u + 4u;
            uint32_t aux_cursor = ifd_offset + ifd_bytes;
            std::vector<uint8_t> aux;
            for (Entry& e : entries)
            {
                if (e.ext.empty())
                    continue;
                if (e.ext.size() <= 4)
                {
                    // Short values stay in the 4-byte field.
                    uint32_t value = 0;
                    for (size_t i = 0; i < e.ext.size(); ++i)
                        value |= static_cast<uint32_t>(e.ext[i]) << (8u * i);
                    e.value = value;
                    e.ext.clear();
                    continue;
                }
                e.value = aux_cursor;
                aux.insert(aux.end(), e.ext.begin(), e.ext.end());
                aux_cursor += static_cast<uint32_t>(e.ext.size());
            }
            Put16(out, static_cast<uint16_t>(entries.size()));
            for (const Entry& e : entries)
            {
                Put16(out, e.tag);
                Put16(out, e.type);
                Put32(out, e.count);
                if (e.type == 3 && e.count == 1)
                {
                    Put16(out, static_cast<uint16_t>(e.value));
                    Put16(out, 0);
                }
                else
                {
                    Put32(out, e.value);
                }
            }
            previous_link = out.size();
            Put32(out, 0);
            out.insert(out.end(), aux.begin(), aux.end());
        }
        patch32(first_ifd_pos, first_ifd);
        return out;
    }

    // Aperio SVS: the baseline pyramid plus a slide label and a macro shot, all
    // chained as ordinary pages.
    std::vector<uint8_t> MakeSvsTiff()
    {
        const std::string aperio =
            "Aperio Image Library v12.0.15\r\n512x512 -> 512x512 - "
            "|AppMag = 20|MPP = 0.4990";
        return BuildMultiPageTiff({{512, 512, 16, aperio},
            {256, 256, 16, ""}, {64, 64, 16, "label 64x64"},
            {64, 48, 16, "macro 64x48"}});
    }

    // OME-TIFF with a planed RGB image: each channel is its own page at the same
    // geometry, so the pyramid repeats once per channel.
    std::vector<uint8_t> MakeOmeTiff()
    {
        const std::string ome =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<OME xmlns=\"http://www.openmicroscopy.org/Schemas/OME/2016-06\">"
            "<Image ID=\"Image:0\"><Pixels ID=\"Pixels:0\" SizeX=\"512\" "
            "SizeY=\"512\" SizeC=\"3\" SizeZ=\"1\" SizeT=\"1\" "
            "PhysicalSizeX=\"0.499\" PhysicalSizeXUnit=\"um\" Type=\"uint8\" "
            "Interleaved=\"false\"/></Image></OME>";
        return BuildMultiPageTiff({{512, 512, 16, ome}, {512, 512, 16, ome},
            {512, 512, 16, ome}, {256, 256, 16, ome}, {256, 256, 16, ome},
            {256, 256, 16, ome}});
    }

    std::vector<uint8_t> MakePlainMultiPageTiff()
    {
        return BuildMultiPageTiff(
            {{256, 192, 16, "page 1"}, {192, 144, 16, "page 2"},
                {128, 96, 16, "page 3"}});
    }

    std::vector<uint8_t> MakePaletteTiff()
    {
        TiffSpec spec;
        spec.samples = 1;
        spec.photometric = 3;
        for (uint32_t i = 0; i < 256; ++i)
            Put16(spec.color_map, static_cast<uint16_t>(i * 257));
        for (uint32_t i = 0; i < 256; ++i)
            Put16(spec.color_map, static_cast<uint16_t>((255 - i) * 257));
        for (uint32_t i = 0; i < 256; ++i)
            Put16(spec.color_map, static_cast<uint16_t>((i / 2) * 257));
        for (uint32_t i = 0; i < 4; ++i)
        {
            std::vector<uint8_t> raw(4);
            for (uint32_t j = 0; j < 4; ++j)
                raw[j] = static_cast<uint8_t>(i * 4 + j);
            spec.blocks.push_back(std::move(raw));
        }
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeRgb16Tiff()
    {
        TiffSpec spec;
        spec.bits = 16;
        const auto pixels = TiledPixels();
        for (uint32_t ty = 0; ty < 2; ++ty)
            for (uint32_t tx = 0; tx < 2; ++tx)
            {
                std::vector<uint8_t> raw;
                for (uint32_t y = 0; y < 2; ++y)
                    for (uint32_t x = 0; x < 2; ++x)
                    {
                        const auto& p = pixels[(ty * 2 + y) * 4 + tx * 2 + x];
                        for (uint8_t v : p)
                            Put16(raw, static_cast<uint16_t>(v * 257));
                    }
                spec.blocks.push_back(std::move(raw));
            }
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeRectTiff()
    {
        TiffSpec spec;
        spec.width = 4;
        spec.height = 2;
        for (uint32_t tx = 0; tx < 2; ++tx)
        {
            std::vector<uint8_t> raw;
            for (uint32_t y = 0; y < 2; ++y)
                for (uint32_t x = 0; x < 2; ++x)
                {
                    raw.push_back(static_cast<uint8_t>(10 + (tx * 2 + x) * 20));
                    raw.push_back(static_cast<uint8_t>(20 + y * 20));
                    raw.push_back(30);
                }
            spec.blocks.push_back(std::move(raw));
        }
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> DecodeBase64(const std::string& text)
    {
        std::vector<uint8_t> out;
        uint32_t accumulator = 0;
        int bits = 0;
        for (char ch : text)
        {
            int value = -1;
            if (ch >= 'A' && ch <= 'Z')
                value = ch - 'A';
            else if (ch >= 'a' && ch <= 'z')
                value = ch - 'a' + 26;
            else if (ch >= '0' && ch <= '9')
                value = ch - '0' + 52;
            else if (ch == '+')
                value = 62;
            else if (ch == '/')
                value = 63;
            else if (ch == '=')
                break;
            if (value < 0)
                continue;
            accumulator = (accumulator << 6) | static_cast<uint32_t>(value);
            bits += 6;
            if (bits >= 8)
            {
                bits -= 8;
                out.push_back(static_cast<uint8_t>(
                    (accumulator >> bits) & 0xffu));
            }
        }
        return out;
    }

    std::vector<uint8_t> MakeNoCountsEdgeTiff()
    {
        TiffSpec spec;
        spec.width = 3;
        spec.height = 3;
        spec.omit_counts = true;
        for (uint32_t ty = 0; ty < 2; ++ty)
            for (uint32_t tx = 0; tx < 2; ++tx)
            {
                std::vector<uint8_t> raw(12, 0);
                raw[0] = static_cast<uint8_t>(10 + tx * 2 * 20);
                raw[1] = static_cast<uint8_t>(20 + ty * 2 * 20);
                raw[2] = 30;
                spec.blocks.push_back(std::move(raw));
            }
        return BuildClassicTiff(spec);
    }

    // Directory chain loops back to itself: the parser must stop at the first
    // repeat instead of walking forever.
    std::vector<uint8_t> MakeIfdCycleTiff()
    {
        TiffSpec spec;
        spec.width = 2;
        spec.height = 2;
        spec.tile_width = 2;
        spec.tile_height = 2;
        spec.next_ifd_self = true;
        spec.blocks.push_back(std::vector<uint8_t>(12, 7));
        return BuildClassicTiff(spec);
    }

    // SubIFD pointing at the directory that owns it: same guard, different tag.
    std::vector<uint8_t> MakeSubIfdCycleTiff()
    {
        TiffSpec spec;
        spec.width = 2;
        spec.height = 2;
        spec.tile_width = 2;
        spec.tile_height = 2;
        spec.sub_ifd_self = 3;
        spec.blocks.push_back(std::vector<uint8_t>(12, 7));
        return BuildClassicTiff(spec);
    }

    // SubIFD pointing past the end of the file makes the whole index
    // untrustworthy, so OPEN has to fail rather than silently drop the level.
    std::vector<uint8_t> MakeSubIfdPastEofTiff()
    {
        TiffSpec spec;
        spec.width = 2;
        spec.height = 2;
        spec.tile_width = 2;
        spec.tile_height = 2;
        spec.sub_ifd_offsets = {0xFFFFFFF0u};
        spec.blocks.push_back(std::vector<uint8_t>(12, 7));
        return BuildClassicTiff(spec);
    }

    // Declared 4G x 4G with 1x1 tiles: the grid is rejected before any table is
    // indexed.
    std::vector<uint8_t> MakeHugeGridTiff()
    {
        TiffSpec spec;
        spec.width = 0xFFFFFFFFu;
        spec.height = 0xFFFFFFFFu;
        spec.tile_width = 1;
        spec.tile_height = 1;
        spec.blocks.push_back(std::vector<uint8_t>(3, 0));
        return BuildClassicTiff(spec);
    }

    // Tile offsets point past the end of the file.
    std::vector<uint8_t> MakeFarTileOffsetTiff()
    {
        TiffSpec spec;
        spec.width = 4;
        spec.height = 4;
        spec.far_offsets = true;
        spec.blocks = RawRgbTiles();
        return BuildClassicTiff(spec);
    }

    // Tile byte counts claim 3.75 GiB each.
    std::vector<uint8_t> MakeLyingTileCountTiff()
    {
        TiffSpec spec;
        spec.width = 4;
        spec.height = 4;
        spec.forced_count = 0xF0000000u;
        spec.blocks = RawRgbTiles();
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeRectJpeg()
    {
        return DecodeBase64(
            "/9j/4AAQSkZJRgABAQEAYABgAAD/2wBDAAgGBgcGBQgHBwcJCQgKDBQNDAsLDBkSEw8UHRofHh0a"
            "HBwgJC4nICIsIxwcKDcpLDAxNDQ0Hyc5PTgyPC4zNDL/2wBDAQkJCQwLDBgNDRgyIRwhMjIyMjIy"
            "MjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjIyMjL/wAARCAACAAQDASIA"
            "AhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQA"
            "AAF9AQIDAAQRBRIhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3"
            "ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWm"
            "p6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEA"
            "AwEBAQEBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSEx"
            "BhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYkNOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElK"
            "U1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tba3"
            "uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9oADAMBAAIRAxEAPwDymBF8"
            "ofKPyooorJ7ndS+BH//Z");
    }

    std::vector<uint8_t> MakeJpegTiledTiff()
    {
        TiffSpec spec;
        spec.width = 4;
        spec.height = 2;
        spec.compression = 7;
        spec.photometric = 6;
        const auto jpeg = MakeRectJpeg();
        spec.blocks.push_back(jpeg);
        spec.blocks.push_back(jpeg);
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeHugeTileTiff()
    {
        TiffSpec spec;
        spec.width = 20000;
        spec.height = 10000;
        spec.tile_width = 20000;
        spec.tile_height = 10000;
        spec.blocks.push_back({0});
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeBigEndianTiff()
    {
        TiffSpec spec;
        spec.big_endian = true;
        spec.blocks = RawRgbTiles();
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakePackBitsEdgeTiff()
    {
        TiffSpec spec;
        spec.width = 3;
        spec.height = 3;
        spec.tile_width = 2;
        spec.tile_height = 2;
        spec.compression = 32773;
        for (uint32_t ty = 0; ty < 2; ++ty)
        {
            for (uint32_t tx = 0; tx < 2; ++tx)
            {
                const uint32_t actual_w = std::min<uint32_t>(2, 3 - tx * 2);
                const uint32_t actual_h = std::min<uint32_t>(2, 3 - ty * 2);
                std::vector<uint8_t> raw;
                for (uint32_t y = 0; y < actual_h; ++y)
                {
                    for (uint32_t x = 0; x < actual_w; ++x)
                    {
                        const uint32_t gx = tx * 2 + x;
                        const uint32_t gy = ty * 2 + y;
                        raw.push_back(static_cast<uint8_t>(10 + gx * 20));
                        raw.push_back(static_cast<uint8_t>(20 + gy * 20));
                        raw.push_back(30);
                    }
                }
                spec.blocks.push_back(PackBitsEncode(raw));
            }
        }
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeTruncatedPackBitsTiff()
    {
        TiffSpec spec;
        spec.compression = 32773;
        const auto raw_tiles = RawRgbTiles();
        for (size_t i = 0; i < raw_tiles.size(); ++i)
        {
            std::vector<uint8_t> block = PackBitsEncode(raw_tiles[i]);
            if (i == 0)
                block.pop_back();
            spec.blocks.push_back(std::move(block));
        }
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeTruncatedUncompressedTiff()
    {
        TiffSpec spec;
        const auto raw_tiles = RawRgbTiles();
        for (size_t i = 0; i < raw_tiles.size(); ++i)
        {
            std::vector<uint8_t> block = raw_tiles[i];
            if (i == 0)
                block.pop_back();
            spec.blocks.push_back(std::move(block));
        }
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeDeflateTiff()
    {
        TiffSpec spec;
        spec.compression = 8;
        static const char* const blocks[] = {
            "eNrjEpGTE5Hj0pCT05ADAAdQAUE=",
            "eNozEpFzE5Ez0pBz05ADAAwAAeE=",
            "eNrjspGTs5HjCpCTC5ADAAtgAeE=",
            "eNozspFzs5EzCpBzC5ADABAQAoE=",
        };
        for (const char* block : blocks)
            spec.blocks.push_back(DecodeBase64(block));
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeTruncatedDeflateTiff()
    {
        TiffSpec spec;
        spec.compression = 8;
        spec.blocks.push_back(DecodeBase64("eNrjEpGTE5Hj0pCT05ADAAdQ"));
        spec.blocks.push_back(DecodeBase64("eNozEpFzE5Ez0pBz05ADAAwAAeE="));
        spec.blocks.push_back(DecodeBase64("eNrjspGTs5HjCpCTC5ADAAtgAeE="));
        spec.blocks.push_back(DecodeBase64("eNozspFzs5EzCpBzC5ADABAQAoE="));
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeJpegTablesTiledTiff()
    {
        const std::vector<uint8_t> jpeg = MakeRectJpeg();
        std::vector<uint8_t> tables = {0xff, 0xd8};
        std::vector<uint8_t> tile = {0xff, 0xd8};
        size_t pos = 2;
        while (pos + 1 < jpeg.size() && jpeg[pos] == 0xff)
        {
            const size_t start = pos;
            while (pos < jpeg.size() && jpeg[pos] == 0xff)
                ++pos;
            if (pos >= jpeg.size())
                break;
            const uint8_t marker = jpeg[pos++];
            if (marker == 0xd9)
                break;
            if (marker == 0xda)
            {
                tile.insert(tile.end(), jpeg.begin() + start, jpeg.end());
                break;
            }
            if (pos + 2 > jpeg.size())
                break;
            const uint16_t length = static_cast<uint16_t>(
                (static_cast<uint16_t>(jpeg[pos]) << 8) | jpeg[pos + 1]);
            const size_t segment_end = pos + length;
            if (length < 2 || segment_end > jpeg.size())
                break;
            const bool is_table = marker == 0xdb || marker == 0xc4;
            std::vector<uint8_t>& target = is_table ? tables : tile;
            target.insert(target.end(), jpeg.begin() + start,
                jpeg.begin() + segment_end);
            pos = segment_end;
        }
        tables.insert(tables.end(), {0xff, 0xd9});
        TiffSpec spec;
        spec.width = 4;
        spec.height = 2;
        spec.compression = 7;
        spec.photometric = 6;
        spec.jpeg_tables = tables;
        spec.blocks.push_back(tile);
        spec.blocks.push_back(tile);
        return BuildClassicTiff(spec);
    }

    std::vector<uint8_t> MakeRgbPng()
    {
        static const uint8_t bytes[] = {
            0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0x00,0x00,0x00,0x0d,
            0x49,0x48,0x44,0x52,0x00,0x00,0x00,0x20,0x00,0x00,0x00,0x20,
            0x08,0x02,0x00,0x00,0x00,0xfc,0x18,0xed,0xa3,0x00,0x00,0x00,
            0x04,0x67,0x41,0x4d,0x41,0x00,0x01,0x86,0xa0,0x31,0xe8,0x96,
            0x5f,0x00,0x00,0x00,0x48,0x49,0x44,0x41,0x54,0x78,0x9c,0xed,
            0xd5,0xc1,0x09,0x00,0x30,0x0c,0x02,0x40,0x85,0xec,0x91,0xfd,
            0xb7,0x72,0x13,0x3b,0x44,0x2b,0xf4,0xa1,0xf8,0xce,0xe1,0x2b,
            0xb4,0x0d,0x04,0x3b,0x80,0x0a,0x14,0xf8,0x1c,0xa0,0xed,0xe4,
            0x7d,0x4c,0x78,0x40,0x81,0x02,0x0f,0x4a,0x87,0x1f,0xc2,0x84,
            0x07,0x14,0x28,0xf0,0xa0,0x74,0x38,0x23,0xa9,0x40,0x81,0xbb,
            0x70,0x77,0xa3,0xc0,0x01,0x82,0xb1,0xf9,0x5e,0x0f,0x40,0xcf,
            0x4b,0x00,0x00,0x00,0x00,0x49,0x45,0x4e,0x44,0xae,0x42,0x60,
            0x82};
        return std::vector<uint8_t>(std::begin(bytes), std::end(bytes));
    }

    std::vector<uint8_t> MakeAlphaPng()
    {
        return DecodeBase64(
            "iVBORw0KGgoAAAANSUhEUgAAAAMAAAABCAYAAAAb4BS0AAAAEklEQVR4nGP4z8DwnwFMMPwHACDs"
            "BPwHiqELAAAAAElFTkSuQmCC");
    }

    std::vector<uint8_t> MakeGrayJpeg()
    {
        return DecodeBase64(
            "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAAIBAQEBAQIBAQECAgICAgQDAgICAgUEBAMEBgUGBgYF"
            "BgYGBwkIBgcJBwYGCAsICQoKCgoKBggLDAsKDAkKCgr/wAALCAACAAIBAREA/8QAHwAAAQUBAQEB"
            "AQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBRIhMUEGE1Fh"
            "ByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZ"
            "WmNkZWZnaGlqc3R1dnd4eXqDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXG"
            "x8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/9oACAEBAAA/AP2C+Gf7FH7Glr8N/D9t"
            "bfsk/DGOOPQ7RY408BacFVRCgAAEPAAr/9k=");
    }

    std::vector<uint8_t> MakePngFixture(const std::string& name)
    {
        if (name == "gray16")
            return DecodeBase64(
                "iVBORw0KGgoAAAANSUhEUgAAAAIAAAABEAAAAACB2fwVAAAADUlEQVR4nGMQMll9FgADDAG/brnG"
                "XQAAAABJRU5ErkJggg==");
        if (name == "rgb16")
            return DecodeBase64(
                "iVBORw0KGgoAAAANSUhEUgAAAAIAAAABEAIAAAAr0DSeAAAAFUlEQVR4nGMQYFBgMGD4/7+BgYER"
                "ABCDAuDUvFKAAAAAAElFTkSuQmCC");
        if (name == "gray_trns")
            return DecodeBase64(
                "iVBORw0KGgoAAAANSUhEUgAAAAIAAAABCAAAAADRSSBWAAAAAnRSTlMAyOMsh7oAAAALSURBVHic"
                "Y+A6AQAA3wDTSyGlSQAAAABJRU5ErkJggg==");
        if (name == "rgb_trns")
            return DecodeBase64(
                "iVBORw0KGgoAAAANSUhEUgAAAAIAAAABCAIAAAB7QOjdAAAABnRSTlMAyABkADIwypb3AAAAD0lE"
                "QVR4nGPgEpE7kWIEAARxAZt3MVGCAAAAAElFTkSuQmCC");
        if (name == "gray_alpha")
            return DecodeBase64(
                "iVBORw0KGgoAAAANSUhEUgAAAAIAAAABCAQAAABeK7cBAAAADUlEQVR4nGNIaTjhAAAE5QHta1ph"
                "7wAAAABJRU5ErkJggg==");
        return DecodeBase64(
            "iVBORw0KGgoAAAANSUhEUgAAAAIAAAABCAMAAADD/I+4AAAABlBMVEX/AAAA/wDSh+9xAAAAAXRS"
            "TlOArV5bRgAAAAtJREFUeJxjYGAEAAAEAAK/ej9KAAAAAElFTkSuQmCC");
    }

    struct ProbeResult
    {
        IvpLoadSourceDesc desc{};
        std::vector<IvpLoadLevelDesc> levels;
    };

    bool DoProbe(imageloader::Session& session, const std::string& path,
        const std::vector<uint8_t>& file, ProbeResult& result,
        bool quiet = false)
    {
        {
            std::ofstream f(path, std::ios::binary);
            f.write(reinterpret_cast<const char*>(file.data()),
                static_cast<std::streamsize>(file.size()));
        }
        IvpBuffer buffers[2] = {};
        buffers[0].desc.struct_size = sizeof(IvpBufferDesc);
        buffers[0].desc.role = IVP_ROLE_INPUT;
        buffers[0].desc.size = path.size();
        buffers[0].data = const_cast<char*>(path.data());
        buffers[1].desc.struct_size = sizeof(IvpBufferDesc);
        buffers[1].desc.role = IVP_ROLE_OUTPUT;
        buffers[1].desc.size = 1024;
        std::vector<uint8_t> out(1024);
        buffers[1].data = out.data();
        IvpInvokeRequest req{};
        req.struct_size = sizeof(req);
        req.opcode = IVP_LOAD_PROBE;
        req.config.kind = IVP_LOAD_CONFIG_PROBE;
        req.config.size = 0;
        req.config.data = nullptr;
        req.buffer_count = 2;
        req.buffers = buffers;
        IvpInvokeResponse resp{};
        resp.struct_size = sizeof(resp);
        resp.buffer_count = 2;
        resp.buffers = buffers;
        IvpStatus st = session.Dispatch(req, resp);
        if (st != IVP_STATUS_OK || resp.status != IVP_STATUS_OK)
        {
            if (!quiet)
                std::printf("probe failed: %s\n", resp.error_text);
            return false;
        }
        std::memcpy(&result.desc, out.data(), sizeof(result.desc));
        result.levels.resize(result.desc.level_count);
        if (!result.levels.empty())
        {
            std::memcpy(result.levels.data(),
                out.data() + sizeof(IvpLoadSourceDesc),
                result.levels.size() * sizeof(IvpLoadLevelDesc));
        }
        return true;
    }

    IvpStatus Call(imageloader::Session& session, uint32_t opcode,
        IvpConfigBlob config, IvpBuffer* buffers, uint32_t buffer_count,
        IvpInvokeResponse& resp)
    {
        IvpInvokeRequest req{};
        req.struct_size = sizeof(req);
        req.opcode = opcode;
        req.config = config;
        req.buffer_count = buffer_count;
        req.buffers = buffers;
        resp = IvpInvokeResponse{};
        resp.struct_size = sizeof(resp);
        resp.buffer_count = buffer_count;
        resp.buffers = buffers;
        return session.Dispatch(req, resp);
    }

    bool OpenTempFile(imageloader::Session& session, const std::string& path,
        const std::vector<uint8_t>& file, uint32_t& handle,
        IvpLoadInstanceDesc& instance)
    {        {
            std::ofstream f(path, std::ios::binary);
            f.write(reinterpret_cast<const char*>(file.data()),
                static_cast<std::streamsize>(file.size()));
        }
        std::vector<uint8_t> path_bytes(path.begin(), path.end());
        IvpBuffer ob[2] = {};
        ob[0].desc.struct_size = sizeof(IvpBufferDesc);
        ob[0].desc.role = IVP_ROLE_INPUT;
        ob[0].desc.size = path_bytes.size();
        ob[0].data = path_bytes.data();
        ob[1].desc.struct_size = sizeof(IvpBufferDesc);
        ob[1].desc.role = IVP_ROLE_OUTPUT;
        ob[1].desc.size = sizeof(instance);
        ob[1].data = &instance;
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_OPEN;
        IvpInvokeResponse r{};
        if (Call(session, IVP_LOAD_OPEN, cfg, ob, 2, r) != IVP_STATUS_OK)
        {
            std::printf("open %s failed: %s\n", path.c_str(), r.error_text);
            return false;
        }
        handle = instance.handle;
        return handle != 0;
    }

    IvpStatus ReadTileGeneric(imageloader::Session& session, uint32_t handle,
        uint32_t level, uint32_t tx, uint32_t ty, uint32_t format,
        std::vector<uint8_t>& pixels, IvpBufferDesc& desc, std::string& error,
        size_t min_bytes = 4096)
    {
        IvpLoadTileRequest tr{};
        tr.struct_size = sizeof(tr);
        tr.handle = handle;
        tr.level = level;
        tr.tile_x = tx;
        tr.tile_y = ty;
        tr.format = format;
        IvpBuffer b[1] = {};
        b[0].desc.struct_size = sizeof(IvpBufferDesc);
        b[0].desc.role = IVP_ROLE_OUTPUT;
        pixels.assign(min_bytes, 0);
        b[0].desc.size = pixels.size();
        b[0].data = pixels.data();
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_READ_TILE;
        cfg.size = sizeof(tr);
        cfg.data = &tr;
        IvpInvokeResponse r{};
        const IvpStatus st = Call(session, IVP_LOAD_READ_TILE, cfg, b, 1, r);
        desc = b[0].desc;
        if (st != IVP_STATUS_OK)
            error = r.error_text;
        return st;
    }

    bool ReadInstanceInfo(imageloader::Session& session, uint32_t handle,
        IvpLoadInstanceDesc& info)
    {
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_INFO;
        cfg.size = sizeof(handle);
        cfg.data = &handle;
        IvpBuffer out[1] = {};
        out[0].desc.struct_size = sizeof(IvpBufferDesc);
        out[0].desc.role = IVP_ROLE_OUTPUT;
        out[0].desc.size = sizeof(info);
        out[0].data = &info;
        IvpInvokeResponse resp{};
        return Call(session, IVP_LOAD_INFO, cfg, out, 1, resp) == IVP_STATUS_OK;
    }

    void CloseHandle(imageloader::Session& session, uint32_t handle)
    {
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_CLOSE;
        cfg.size = sizeof(handle);
        cfg.data = &handle;
        IvpInvokeResponse r{};
        Call(session, IVP_LOAD_CLOSE, cfg, nullptr, 0, r);
    }
} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    using namespace imageloader;
    const std::vector<uint8_t> file = MakeTiledTiff();
    const std::string path = (std::filesystem::temp_directory_path() /
        "imageloader_decode_test.tif").string();

    Session session;
    ProbeResult probe;
    Check(DoProbe(session, path, file, probe), "probe succeeds");
    Check(probe.desc.contract_version == IVP_LOAD_CONTRACT_VERSION, "probe contract version");
    Check(probe.desc.container == IVP_LOAD_CONTAINER_TIFF, "probe container is TIFF");
    Check(probe.desc.width == 4 && probe.desc.height == 4, "probe dimensions");
    Check(probe.desc.pixel_count == 16, "probe pixel count");
    Check(probe.desc.level_count == 1, "probe one level");
    if (!probe.levels.empty())
    {
        const auto& lv = probe.levels[0];
        Check(lv.struct_size == sizeof(IvpLoadLevelDesc), "level struct size");
        Check(lv.width == 4 && lv.height == 4, "level dimensions");
        Check(lv.tile_width == 2 && lv.tile_height == 2, "level tile size");
        Check(lv.tiles_x == 2 && lv.tiles_y == 2, "level tile grid");
        Check(lv.format == IVP_FORMAT_RGB8, "level native format RGB8");
        Check(lv.compression == IVP_LOAD_CODEC_TIFF_NONE, "level compression none");
    }

    std::vector<uint8_t> path_bytes(path.begin(), path.end());
    IvpBuffer open_buffers[2] = {};
    open_buffers[0].desc.struct_size = sizeof(IvpBufferDesc);
    open_buffers[0].desc.role = IVP_ROLE_INPUT;
    open_buffers[0].desc.size = path_bytes.size();
    open_buffers[0].data = path_bytes.data();
    open_buffers[1].desc.struct_size = sizeof(IvpBufferDesc);
    open_buffers[1].desc.role = IVP_ROLE_OUTPUT;
    open_buffers[1].desc.size = 256;
    std::vector<uint8_t> instance_bytes(256);
    open_buffers[1].data = instance_bytes.data();
    IvpConfigBlob open_config{};
    open_config.kind = IVP_LOAD_CONFIG_OPEN;
    IvpInvokeResponse resp{};
    Check(Call(session, IVP_LOAD_OPEN, open_config, open_buffers, 2, resp) ==
            IVP_STATUS_OK, "open succeeds");
    IvpLoadInstanceDesc instance{};
    std::memcpy(&instance, instance_bytes.data(), sizeof(instance));
    Check(instance.handle != 0, "open returns handle");
    Check(instance.backend_active == IVP_LOAD_BACKEND_CPU, "open backend CPU");
    Check((instance.capabilities & IVP_LOAD_CAP_VIEW_SAMPLE) != 0, "open view cap");
    Check(instance.width == 4 && instance.height == 4, "open dimensions");
    const uint32_t handle = instance.handle;

    auto read_tile = [&](uint32_t tx, uint32_t ty, uint32_t format,
                          std::vector<uint8_t>& out, IvpBufferDesc& out_desc) -> IvpStatus {
        IvpLoadTileRequest tile{};
        tile.struct_size = sizeof(tile);
        tile.handle = handle;
        tile.level = 0;
        tile.tile_x = tx;
        tile.tile_y = ty;
        tile.format = format;
        tile.flags = 0;
        tile.max_tile_pixels = 0;
        out.assign(256, 0);
        IvpBuffer b[1] = {};
        b[0].desc.struct_size = sizeof(IvpBufferDesc);
        b[0].desc.role = IVP_ROLE_OUTPUT;
        b[0].desc.size = out.size();
        b[0].data = out.data();
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_READ_TILE;
        cfg.size = sizeof(tile);
        cfg.data = &tile;
        IvpInvokeResponse r{};
        const IvpStatus st = Call(session, IVP_LOAD_READ_TILE, cfg, b, 1, r);
        out_desc = b[0].desc;
        if (st != IVP_STATUS_OK)
            std::printf("read_tile failed: %s\n", r.error_text);
        return st;
    };

    std::vector<uint8_t> tile_out;
    IvpBufferDesc tile_desc{};
    Check(read_tile(1, 0, IVP_FORMAT_UNKNOWN, tile_out, tile_desc) == IVP_STATUS_OK,
        "read_tile succeeds");
    Check(tile_desc.width == 2 && tile_desc.height == 2, "read_tile dims");
    Check(tile_desc.format == IVP_FORMAT_RGB8, "read_tile native format");
    Check(tile_desc.stride == 6 && tile_desc.size == 12, "read_tile stride and size");
    Check(tile_out[0] == 50 && tile_out[1] == 20 && tile_out[2] == 30,
        "read_tile pixel (2,0)");
    Check(tile_out[3] == 70 && tile_out[4] == 20 && tile_out[5] == 30,
        "read_tile pixel (3,0)");
    Check(tile_out[9] == 70 && tile_out[10] == 40 && tile_out[11] == 30,
        "read_tile pixel (3,1)");

    {
        IvpLoadTileRequest tile{};
        tile.struct_size = sizeof(tile);
        tile.handle = handle;
        tile.level = 0;
        tile.tile_x = 1;
        tile.tile_y = 0;
        tile.format = IVP_FORMAT_UNKNOWN;
        IvpBuffer b[1] = {};
        b[0].desc.struct_size = sizeof(IvpBufferDesc);
        b[0].desc.role = IVP_ROLE_OUTPUT;
        b[0].desc.flags = IVP_BUFFER_FLAG_QUERY_SIZE;
        b[0].data = nullptr;
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_READ_TILE;
        cfg.size = sizeof(tile);
        cfg.data = &tile;
        IvpInvokeResponse r{};
        Check(Call(session, IVP_LOAD_READ_TILE, cfg, b, 1, r) == IVP_STATUS_OK,
            "read_tile query succeeds");
        Check(b[0].desc.size == 12 && b[0].desc.width == 2 &&
                b[0].desc.format == IVP_FORMAT_RGB8, "read_tile query descriptor");
    }

    auto view = [&](IvpLoadViewRequest vr, std::vector<uint8_t>& pixels,
                     IvpLoadViewInfo& meta, uint32_t* out_width = nullptr,
                     uint32_t* out_height = nullptr,
                     uint32_t* out_format = nullptr) -> IvpStatus {
        const uint32_t bpp = vr.format == IVP_FORMAT_UNKNOWN
            ? 8u : FormatBytesPerPixel(vr.format);
        pixels.assign(static_cast<size_t>(vr.dst_width) * vr.dst_height * bpp, 0);
        meta = IvpLoadViewInfo{};
        IvpBuffer b[2] = {};
        b[0].desc.struct_size = sizeof(IvpBufferDesc);
        b[0].desc.role = IVP_ROLE_OUTPUT;
        b[0].desc.size = pixels.size();
        b[0].data = pixels.data();
        b[1].desc.struct_size = sizeof(IvpBufferDesc);
        b[1].desc.role = IVP_ROLE_OUTPUT;
        b[1].desc.size = sizeof(meta);
        b[1].data = &meta;
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_READ_VIEW;
        cfg.size = sizeof(vr);
        cfg.data = &vr;
        IvpInvokeResponse r{};
        const IvpStatus st = Call(session, IVP_LOAD_READ_VIEW, cfg, b, 2, r);
        if (out_width != nullptr)
            *out_width = b[0].desc.width;
        if (out_height != nullptr)
            *out_height = b[0].desc.height;
        if (out_format != nullptr)
            *out_format = b[0].desc.format;
        if (st != IVP_STATUS_OK)
            std::printf("read_view failed: %s\n", r.error_text);
        return st;
    };

    // INFO must describe the backends this build really has. A CPU-only build
    // therefore reports CPU as the serving backend, leaves the hardware bit clear,
    // and does not invent fallbacks when the host asks for hardware anyway.
    {
        IvpLoadInstanceDesc info{};
        Check(ReadInstanceInfo(session, handle, info), "backend INFO succeeds");
        Check((info.capabilities & IVP_LOAD_CAP_SHARED_OUTPUT) != 0,
            "INFO advertises shared output");
        Check((info.capabilities & IVP_LOAD_CAP_HARDWARE_DECODE) == 0,
            "no level of this source is accelerated, so INFO claims no hardware");
        Check(info.backend_active == IVP_LOAD_BACKEND_CPU,
            "INFO reports the CPU backend before any decode");
        Check(info.hardware_fallbacks == 0, "INFO starts with no fallbacks");

        IvpLoadViewRequest vr{};
        vr.struct_size = sizeof(vr);
        vr.handle = handle;
        vr.src_width = 4.0;
        vr.src_height = 4.0;
        vr.dst_width = 4;
        vr.dst_height = 4;
        vr.format = IVP_FORMAT_RGBA8;
        vr.filter = IVP_LOAD_FILTER_NEAREST;
        vr.quality = IVP_LOAD_QUALITY_NORMAL;
        vr.preferred_backend = IVP_LOAD_BACKEND_HARDWARE;
        std::vector<uint8_t> pixels;
        IvpLoadViewInfo meta{};
        Check(view(vr, pixels, meta) == IVP_STATUS_OK,
            "hardware preference still renders on CPU");
        Check(ReadInstanceInfo(session, handle, info), "backend INFO after view");
        Check(info.backend_active == IVP_LOAD_BACKEND_CPU,
            "backend_active follows the backend that actually served");
        Check(info.hardware_fallbacks == 0,
            "an unservable preference is not counted as a hardware failure");
    }

    // QUERY_SIZE is the wire protocol's two-phase output sizing (design §7.1):
    // READ_VIEW is sent once with the flag to learn the exact size — NATIVE_CROP
    // shrinks it below dst_width x dst_height, so the host cannot derive it — and
    // only then with a buffer of that size. The probe must also not count as a
    // gesture: a host that probes a newer view_id than the one it is about to
    // render would otherwise supersede its own render.
    {
        auto view_query = [&](const IvpLoadViewRequest& vr, IvpBufferDesc& desc,
                              IvpBufferDesc& info_desc) -> IvpStatus {
            IvpBuffer b[2] = {};
            b[0].desc.struct_size = sizeof(IvpBufferDesc);
            b[0].desc.role = IVP_ROLE_OUTPUT;
            b[0].desc.flags = IVP_BUFFER_FLAG_QUERY_SIZE;
            b[1].desc.struct_size = sizeof(IvpBufferDesc);
            b[1].desc.role = IVP_ROLE_OUTPUT;
            b[1].desc.flags = IVP_BUFFER_FLAG_QUERY_SIZE;
            IvpConfigBlob cfg{};
            cfg.kind = IVP_LOAD_CONFIG_READ_VIEW;
            cfg.size = sizeof(vr);
            cfg.data = &vr;
            IvpInvokeResponse r{};
            const IvpStatus st = Call(session, IVP_LOAD_READ_VIEW, cfg, b, 2, r);
            if (st != IVP_STATUS_OK)
                std::printf("read_view query failed: %s\n", r.error_text);
            desc = b[0].desc;
            info_desc = b[1].desc;
            return st;
        };

        IvpLoadViewRequest vr{};
        vr.struct_size = sizeof(vr);
        vr.handle = handle;
        vr.src_width = 4.0;
        vr.src_height = 4.0;
        vr.dst_width = 4;
        vr.dst_height = 4;
        vr.format = IVP_FORMAT_RGB8;
        vr.filter = IVP_LOAD_FILTER_NEAREST;
        vr.quality = IVP_LOAD_QUALITY_NORMAL;
        IvpBufferDesc qdesc{};
        IvpBufferDesc qinfo{};
        Check(view_query(vr, qdesc, qinfo) == IVP_STATUS_OK,
            "read_view query succeeds");
        Check(qdesc.width == 4 && qdesc.height == 4 && qdesc.stride == 12 &&
                qdesc.size == 48 && qdesc.format == IVP_FORMAT_RGB8,
            "a plain view query reports dst_width x dst_height and its byte size");
        Check(qinfo.size == sizeof(IvpLoadViewInfo),
            "the query sizes the optional metadata buffer too");

        // NATIVE_CROP at 4x: the output is the source window, not the destination
        // size, which is exactly why the size has to be asked for.
        vr.flags = IVP_LOAD_VIEW_NATIVE_CROP;
        vr.src_width = 2.0;
        vr.src_height = 2.0;
        vr.dst_width = 8;
        vr.dst_height = 8;
        Check(view_query(vr, qdesc, qinfo) == IVP_STATUS_OK,
            "native-crop query succeeds");
        Check(qdesc.width == 2 && qdesc.height == 2 && qdesc.size == 12,
            "native crop shrinks the queried output to the source window");

        // A probe is not a gesture: probing view 2 must leave view 1 current.
        {
            IvpLoadViewRequest render{};
            render.struct_size = sizeof(render);
            render.handle = handle;
            render.src_width = 4.0;
            render.src_height = 4.0;
            render.dst_width = 4;
            render.dst_height = 4;
            render.format = IVP_FORMAT_RGBA8;
            render.filter = IVP_LOAD_FILTER_NEAREST;
            render.quality = IVP_LOAD_QUALITY_NORMAL;
            render.flags = IVP_LOAD_VIEW_NO_CACHE;
            render.view_id = 1;

            IvpLoadViewRequest probe = render;
            probe.view_id = 2;
            probe.flags = IVP_LOAD_VIEW_NATIVE_CROP;
            probe.src_width = 2.0;
            probe.src_height = 2.0;
            probe.dst_width = 8;
            probe.dst_height = 8;
            IvpBufferDesc ignored{};
            Check(view_query(probe, ignored, ignored) == IVP_STATUS_OK,
                "a newer probe succeeds");
            std::vector<uint8_t> pixels;
            IvpLoadViewInfo meta{};
            Check(view(render, pixels, meta) == IVP_STATUS_OK,
                "the older render after a probe still succeeds");
            Check((meta.flags & IVP_LOAD_INFO_PARTIAL) == 0 &&
                    meta.tiles_decoded > 0 && meta.tiles_missing == 0,
                "a probe does not supersede the render that follows it");
        }
    }

#ifdef IMAGELOADER_HAS_D3D12
    // The GPU compose path (design §6.3) promises the same bytes as the CPU
    // kernel, not "close enough", so the test is a memcmp of one frame rendered
    // twice: once with the pass switched off and once with it on. The frame is
    // 2048x2048 because that is roughly where the cost model starts to prefer the
    // dispatch (WorthIt) -- a small view would take the CPU path in both runs and
    // the comparison would prove nothing.
    {
        const std::string gpu_path = (std::filesystem::temp_directory_path() /
            "imageloader_decode_test_gpu_view.tif").string();
        const std::vector<uint8_t> gpu_file =
            MakeSyntheticPyramidTiff(2048, 2048, 16, true);
        const std::vector<uint8_t> gpu_path_bytes(gpu_path.begin(),
            gpu_path.end());
        {
            std::ofstream f(gpu_path, std::ios::binary);
            f.write(reinterpret_cast<const char*>(gpu_file.data()),
                static_cast<std::streamsize>(gpu_file.size()));
        }
        IvpBuffer gb[2] = {};
        gb[0].desc.struct_size = sizeof(IvpBufferDesc);
        gb[0].desc.role = IVP_ROLE_INPUT;
        gb[0].desc.size = gpu_path_bytes.size();
        gb[0].data = const_cast<uint8_t*>(gpu_path_bytes.data());
        gb[1].desc.struct_size = sizeof(IvpBufferDesc);
        gb[1].desc.role = IVP_ROLE_OUTPUT;
        gb[1].desc.size = sizeof(IvpLoadInstanceDesc);
        IvpLoadInstanceDesc gpu_inst{};
        gb[1].data = &gpu_inst;
        IvpConfigBlob gpu_open{};
        gpu_open.kind = IVP_LOAD_CONFIG_OPEN;
        IvpInvokeResponse gr{};
        Check(Call(session, IVP_LOAD_OPEN, gpu_open, gb, 2, gr) == IVP_STATUS_OK,
            "the 2048x2048 source opens");

        auto render_compose_rect = [&](uint32_t filter, double src_x, double src_y,
                                       double src_w, double src_h, uint32_t dst_w,
                                       uint32_t dst_h, uint32_t flags,
                                       std::vector<uint8_t>& pixels,
                                       IvpLoadViewInfo& meta) -> IvpStatus {
            IvpLoadViewRequest vr{};
            vr.struct_size = sizeof(vr);
            vr.handle = gpu_inst.handle;
            vr.src_x = src_x;
            vr.src_y = src_y;
            vr.src_width = src_w;
            vr.src_height = src_h;
            vr.dst_width = dst_w;
            vr.dst_height = dst_h;
            vr.format = IVP_FORMAT_RGBA8;
            vr.filter = filter;
            vr.quality = IVP_LOAD_QUALITY_NORMAL;
            // NO_CACHE so the second run decodes its own tiles instead of
            // sampling the first run's viewport cache: the two frames have to be
            // independent for the comparison to mean anything.
            vr.flags = flags;
            vr.view_id = 1;
            return view(vr, pixels, meta);
        };
        auto render_compose = [&](uint32_t filter, uint32_t dst_w, uint32_t dst_h,
                                  uint32_t flags, std::vector<uint8_t>& pixels,
                                  IvpLoadViewInfo& meta) -> IvpStatus {
            return render_compose_rect(filter, 0.0, 0.0, 2048.0, 2048.0, dst_w, dst_h,
                flags, pixels, meta);
        };
        // Worst absolute step between a CPU frame and a composed one, and how
        // many bytes moved. The nearest case has to report 0/0; the bilinear
        // cases are allowed one code value, never more.
        auto diff_frames = [](const std::vector<uint8_t>& cpu,
                               const std::vector<uint8_t>& gpu, int& worst,
                               size_t& differing) {
            worst = 0;
            differing = 0;
            const size_t count = std::min(cpu.size(), gpu.size());
            for (size_t i = 0; i < count; ++i)
            {
                const int step = std::abs(static_cast<int>(cpu[i]) -
                    static_cast<int>(gpu[i]));
                if (step != 0)
                    ++differing;
                worst = std::max(worst, step);
            }
        };

        imageloader::view_compose::Reset();
        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "0");
        std::vector<uint8_t> cpu_pixels;
        IvpLoadViewInfo cpu_meta{};
        Check(render_compose(IVP_LOAD_FILTER_NEAREST, 2048, 2048,
                IVP_LOAD_VIEW_NO_CACHE, cpu_pixels, cpu_meta) == IVP_STATUS_OK,
            "the 1:1 2048x2048 view renders on the CPU");
        const imageloader::view_compose::Stats cpu_stats =
            imageloader::view_compose::GetStats();

        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "1");
        std::vector<uint8_t> gpu_pixels;
        IvpLoadViewInfo gpu_meta{};
        Check(render_compose(IVP_LOAD_FILTER_NEAREST, 2048, 2048,
                IVP_LOAD_VIEW_NO_CACHE, gpu_pixels, gpu_meta) == IVP_STATUS_OK,
            "the same view renders with the compose pass enabled");
        const imageloader::view_compose::Stats gpu_stats =
            imageloader::view_compose::GetStats();
        std::printf("gpu view compose: frames %llu, fallbacks %llu, atlas "
                    "%llu B, %llu us (%s)\n",
            static_cast<unsigned long long>(gpu_stats.frames),
            static_cast<unsigned long long>(gpu_stats.fallbacks),
            static_cast<unsigned long long>(gpu_stats.atlas_bytes),
            static_cast<unsigned long long>(gpu_stats.total_us),
            gpu_stats.error.empty() ? "ok" : gpu_stats.error.c_str());

        // Either the dispatch ran or the pass said why it could not: a silent
        // fall-through would make the byte check below prove nothing.
        const bool engaged = gpu_stats.frames > cpu_stats.frames;
        Check(engaged || gpu_stats.fallbacks > 0,
            "the compose pass either ran or reported its reason");
        Check(cpu_pixels.size() == 2048u * 2048u * 4u &&
                gpu_pixels.size() == cpu_pixels.size(),
            "both compose frames have the expected size");
        Check(!cpu_pixels.empty() &&
                std::memcmp(cpu_pixels.data(), gpu_pixels.data(),
                    cpu_pixels.size()) == 0,
            "GPU compose reproduces the CPU kernel byte for byte");
        Check((gpu_meta.flags & IVP_LOAD_INFO_PARTIAL) == 0 &&
                gpu_meta.tiles_missing == 0 &&
                gpu_meta.tiles_decoded == cpu_meta.tiles_decoded,
            "a composed frame reports itself complete and decodes the same tiles");

        // A second frame measures the steady state: the first one also paid for
        // the device, the PSO and the D3DCompile, which is a one-off a viewer pays
        // once and a per-frame number should not include.
        std::vector<uint8_t> warm_pixels;
        IvpLoadViewInfo warm_meta{};
        Check(render_compose(IVP_LOAD_FILTER_NEAREST, 2048, 2048,
                IVP_LOAD_VIEW_NO_CACHE, warm_pixels, warm_meta) == IVP_STATUS_OK,
            "a second composed frame succeeds");
        const imageloader::view_compose::Stats warm_stats =
            imageloader::view_compose::GetStats();
        std::printf("gpu view compose steady state: %llu us for %ux%u\n",
            static_cast<unsigned long long>(warm_stats.total_us), 2048u, 2048u);
        Check(warm_pixels.size() == gpu_pixels.size() &&
                std::memcmp(warm_pixels.data(), gpu_pixels.data(),
                    gpu_pixels.size()) == 0,
            "a warm composed frame matches the cold one");

        // BILINEAR at 1:1 is the case this kernel exists for: AUTO picks bilinear
        // whenever the footprint is exactly 1, so a 100 % pan is bilinear and not
        // nearest. Every sample lands on a texel centre, which the shader
        // short-circuits to a copy, so both sides have to agree byte for byte.
        const imageloader::view_compose::Stats before_bilinear =
            imageloader::view_compose::GetStats();
        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "0");
        std::vector<uint8_t> cpu_bilinear;
        IvpLoadViewInfo cpu_bilinear_meta{};
        Check(render_compose(IVP_LOAD_FILTER_BILINEAR, 2048, 2048,
                IVP_LOAD_VIEW_NO_CACHE, cpu_bilinear, cpu_bilinear_meta) ==
                IVP_STATUS_OK,
            "the 1:1 2048x2048 view renders on the CPU with BILINEAR");
        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "1");
        std::vector<uint8_t> gpu_bilinear;
        IvpLoadViewInfo gpu_bilinear_meta{};
        Check(render_compose(IVP_LOAD_FILTER_BILINEAR, 2048, 2048,
                IVP_LOAD_VIEW_NO_CACHE, gpu_bilinear, gpu_bilinear_meta) ==
                IVP_STATUS_OK,
            "the same view renders with the compose pass on BILINEAR");
        const imageloader::view_compose::Stats bilinear_stats =
            imageloader::view_compose::GetStats();
        std::printf("gpu view compose bilinear 1:1: frames %llu, %llu us "
                    "(cpu %u us, gpu %u us)\n",
            static_cast<unsigned long long>(
                bilinear_stats.frames - before_bilinear.frames),
            static_cast<unsigned long long>(bilinear_stats.total_us),
            cpu_bilinear_meta.elapsed_us, gpu_bilinear_meta.elapsed_us);
        int bilinear_worst = 0;
        size_t bilinear_diff = 0;
        diff_frames(cpu_bilinear, gpu_bilinear, bilinear_worst, bilinear_diff);
        std::printf("gpu view compose bilinear 1:1: worst %d, %zu bytes differ\n",
            bilinear_worst, bilinear_diff);
        Check(bilinear_stats.frames > before_bilinear.frames,
            "the bilinear 1:1 frame took the compose pass");
        Check(!cpu_bilinear.empty() && bilinear_worst == 0 &&
                bilinear_diff == 0,
            "BILINEAR at 1:1 reproduces the CPU kernel byte for byte");
        Check((gpu_bilinear_meta.flags & IVP_LOAD_INFO_PARTIAL) == 0 &&
                gpu_bilinear_meta.tiles_decoded ==
                    cpu_bilinear_meta.tiles_decoded,
            "a composed bilinear frame reports itself complete");

        // A 1:1 window that does not start on a tile boundary. The whole-view case
        // above cannot see an origin bug, because its region origin is 0 and both
        // the shader's rect and its Tap() then agree by accident; with an origin
        // inside a tile, subtracting it twice zeroes the left `region_x` texels of
        // the frame and shifts everything else by the same amount. Source x 960
        // puts the region origin at 768 (tile 3) and the offset at 192, which is
        // not a whole tile -- a shift by a tile would hide in the 256-periodic
        // synthetic pattern.
        const imageloader::view_compose::Stats before_window =
            imageloader::view_compose::GetStats();
        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "0");
        std::vector<uint8_t> cpu_window;
        IvpLoadViewInfo cpu_window_meta{};
        Check(render_compose_rect(IVP_LOAD_FILTER_BILINEAR, 960.0, 544.0, 1024.0,
                512.0, 1024, 512, IVP_LOAD_VIEW_NO_CACHE, cpu_window,
                cpu_window_meta) == IVP_STATUS_OK,
            "a 1:1 window at an unaligned origin renders on the CPU");
        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "1");
        std::vector<uint8_t> gpu_window;
        IvpLoadViewInfo gpu_window_meta{};
        Check(render_compose_rect(IVP_LOAD_FILTER_BILINEAR, 960.0, 544.0, 1024.0,
                512.0, 1024, 512, IVP_LOAD_VIEW_NO_CACHE, gpu_window,
                gpu_window_meta) == IVP_STATUS_OK,
            "the same window renders with the compose pass");
        const imageloader::view_compose::Stats window_stats =
            imageloader::view_compose::GetStats();
        int window_worst = 0;
        size_t window_diff = 0;
        diff_frames(cpu_window, gpu_window, window_worst, window_diff);
        std::printf("gpu view compose 1:1 window @960,544: frames %llu, worst %d, "
                    "%zu bytes differ\n",
            static_cast<unsigned long long>(window_stats.frames - before_window.frames),
            window_worst, window_diff);
        Check(window_stats.frames > before_window.frames,
            "the unaligned 1:1 window took the compose pass");
        Check(window_worst == 0 && window_diff == 0,
            "a 1:1 window at an unaligned origin matches the CPU kernel exactly");

        // AREA is the shrinking kernel: 2048 to 512 is a 4x4 footprint, so every
        // output pixel integrates 16 taps against 262144 pixels -- both sides of
        // the cost model the GPU is meant to win. The box weights partial rows and
        // columns on the outer ring, which is where a transcription drifts first.
        const imageloader::view_compose::Stats before_area =
            imageloader::view_compose::GetStats();
        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "0");
        std::vector<uint8_t> cpu_area;
        IvpLoadViewInfo cpu_area_meta{};
        Check(render_compose(IVP_LOAD_FILTER_AREA, 512, 512,
                IVP_LOAD_VIEW_NO_CACHE, cpu_area, cpu_area_meta) == IVP_STATUS_OK,
            "the 4x shrink renders on the CPU with AREA");
        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "1");
        std::vector<uint8_t> gpu_area;
        IvpLoadViewInfo gpu_area_meta{};
        Check(render_compose(IVP_LOAD_FILTER_AREA, 512, 512,
                IVP_LOAD_VIEW_NO_CACHE, gpu_area, gpu_area_meta) == IVP_STATUS_OK,
            "the same shrink renders with the compose pass on AREA");
        const imageloader::view_compose::Stats area_stats =
            imageloader::view_compose::GetStats();
        int area_worst = 0;
        size_t area_diff = 0;
        diff_frames(cpu_area, gpu_area, area_worst, area_diff);
        std::printf("gpu view compose area 4x shrink: frames %llu, worst %d, "
                    "%zu bytes differ (cpu %u us, gpu %u us)\n",
            static_cast<unsigned long long>(area_stats.frames - before_area.frames),
            area_worst, area_diff, cpu_area_meta.elapsed_us,
            gpu_area_meta.elapsed_us);
        Check(area_stats.frames > before_area.frames,
            "the AREA shrink took the compose pass");
        Check(cpu_area.size() == 512u * 512u * 4u &&
                gpu_area.size() == cpu_area.size(),
            "both AREA frames have the expected size");
        Check(area_worst <= 1,
            "the area box kernel stays within one code value");
        Check((gpu_area_meta.flags & IVP_LOAD_INFO_PARTIAL) == 0 &&
                gpu_area_meta.tiles_decoded == cpu_area_meta.tiles_decoded,
            "a composed AREA frame reports itself complete");

        // AREA's second gate, pinned at the API: SampleGrid only takes its box
        // path for a footprint wider than one pixel and no wider than 32 taps, and
        // falls through to the bilinear kernel for everything else. If the pass
        // accepted those shapes it would compute a box the CPU would not have --
        // a disagreement, not a speed-up -- so the two rejections and the one
        // acceptance are asserted here instead of being left to a fixture that
        // happens to land on the right side.
        {
            imageloader::view_compose::Request area_gate;
            area_gate.level_width = 2048;
            area_gate.level_height = 2048;
            area_gate.out_width = 512;
            area_gate.out_height = 512;
            area_gate.region_width = 2048;
            area_gate.region_height = 2048;
            area_gate.lw = 2048.0;
            area_gate.lh = 2048.0;
            area_gate.filter = IVP_LOAD_FILTER_AREA;
            area_gate.out_format = IVP_FORMAT_RGBA8;
            area_gate.tile_format = IVP_FORMAT_RGBA8;
            area_gate.dst_stride = 512u * 4u;

            std::string gate_reason;
            area_gate.fw_x = 1.0;
            area_gate.fw_y = 1.0;
            Check(!imageloader::view_compose::Supported(area_gate, &gate_reason) &&
                    gate_reason.find("footprint") != std::string::npos,
                "AREA at a 1:1 footprint is refused, not boxed");

            area_gate.fw_x = 64.0;
            area_gate.fw_y = 64.0;
            Check(!imageloader::view_compose::Supported(area_gate, &gate_reason),
                "AREA wider than 32 taps per axis is refused");

            area_gate.fw_x = 4.0;
            area_gate.fw_y = 4.0;
            Check(imageloader::view_compose::Supported(area_gate, &gate_reason),
                "AREA at a 4x4 footprint is accepted");

            // The same frame shape, three times the taps: NEAREST would leave it
            // on the CPU (262144 pixels do not pay for 17 MB of transfers), so the
            // only thing that takes this frame is the AREA cost tier.
            area_gate.filter = IVP_LOAD_FILTER_NEAREST;
            area_gate.fw_x = 1.0;
            area_gate.fw_y = 1.0;
            const bool nearest_wants_it =
                imageloader::view_compose::WorthIt(area_gate, 2048ull * 2048ull * 4ull);
            area_gate.filter = IVP_LOAD_FILTER_AREA;
            area_gate.fw_x = 4.0;
            area_gate.fw_y = 4.0;
            const bool area_wants_it =
                imageloader::view_compose::WorthIt(area_gate, 2048ull * 2048ull * 4ull);
            Check(!nearest_wants_it && area_wants_it,
                "the AREA cost tier is what takes a shrinking frame, not the shape");
        }

        // The alpha-weighted divide is the whole reason a hardware sampler cannot
        // do this kernel, so the comparison needs a source whose alpha actually
        // varies. A 3x1 RGBA PNG stretched to 512x512 spends 262144 output pixels
        // on four taps -- about 9 ms on the CPU at 35 ns/px -- so WorthIt takes
        // the frame, and the taps clamp against the level edges as well.
        const std::string alpha_compose_path =
            (std::filesystem::temp_directory_path() /
                "imageloader_compose_alpha.png").string();
        uint32_t alpha_compose_handle = 0;
        IvpLoadInstanceDesc alpha_compose_inst{};
        Check(OpenTempFile(session, alpha_compose_path, MakeAlphaPng(),
                alpha_compose_handle, alpha_compose_inst),
            "the alpha PNG opens for the compose comparison");
        auto render_alpha = [&](std::vector<uint8_t>& pixels,
                                IvpLoadViewInfo& meta) -> IvpStatus {
            IvpLoadViewRequest vr{};
            vr.struct_size = sizeof(vr);
            vr.handle = alpha_compose_handle;
            vr.src_width = 3.0;
            vr.src_height = 1.0;
            vr.dst_width = 512;
            vr.dst_height = 512;
            vr.format = IVP_FORMAT_RGBA8;
            vr.filter = IVP_LOAD_FILTER_BILINEAR;
            vr.quality = IVP_LOAD_QUALITY_NORMAL;
            vr.flags = IVP_LOAD_VIEW_NO_CACHE | IVP_LOAD_VIEW_ALLOW_UPSCALE;
            vr.view_id = 1;
            return view(vr, pixels, meta);
        };
        const imageloader::view_compose::Stats before_alpha =
            imageloader::view_compose::GetStats();
        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "0");
        std::vector<uint8_t> cpu_alpha;
        IvpLoadViewInfo cpu_alpha_meta{};
        Check(render_alpha(cpu_alpha, cpu_alpha_meta) == IVP_STATUS_OK,
            "the upscaled alpha view renders on the CPU");
        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "1");
        std::vector<uint8_t> gpu_alpha;
        IvpLoadViewInfo gpu_alpha_meta{};
        Check(render_alpha(gpu_alpha, gpu_alpha_meta) == IVP_STATUS_OK,
            "the same view renders with the compose pass on BILINEAR");
        const imageloader::view_compose::Stats alpha_stats =
            imageloader::view_compose::GetStats();
        int alpha_worst = 0;
        size_t alpha_diff = 0;
        diff_frames(cpu_alpha, gpu_alpha, alpha_worst, alpha_diff);
        // The reference must actually carry transparent coverage, otherwise the
        // alpha divide was never exercised and this comparison proves nothing.
        std::set<int> alpha_values;
        for (size_t i = 3; i < cpu_alpha.size(); i += 4)
            alpha_values.insert(static_cast<int>(cpu_alpha[i]));
        std::printf("gpu view compose alpha upscale: frames %llu, worst %d, "
                    "%zu bytes differ, %zu alpha levels (cpu %u us, gpu %u us)\n",
            static_cast<unsigned long long>(alpha_stats.frames - before_alpha.frames),
            alpha_worst, alpha_diff, alpha_values.size(),
            cpu_alpha_meta.elapsed_us, gpu_alpha_meta.elapsed_us);
        Check(alpha_stats.frames > before_alpha.frames,
            "the alpha upscale took the compose pass");
        Check(alpha_values.size() >= 8,
            "the alpha reference really varies across the frame");
        Check(alpha_worst <= 1,
            "the alpha-weighted bilinear kernel stays within one code value");
        Check((gpu_alpha_meta.flags & IVP_LOAD_INFO_PARTIAL) == 0,
            "a composed alpha frame reports itself complete");

        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "");
        uint32_t alpha_close = alpha_compose_handle;
        IvpConfigBlob alpha_blob{};
        alpha_blob.kind = IVP_LOAD_CONFIG_CLOSE;
        alpha_blob.size = sizeof(alpha_close);
        alpha_blob.data = &alpha_close;
        Call(session, IVP_LOAD_CLOSE, alpha_blob, nullptr, 0, gr);
        std::filesystem::remove(alpha_compose_path);

        uint32_t gh = gpu_inst.handle;
        IvpConfigBlob gpu_close{};
        gpu_close.kind = IVP_LOAD_CONFIG_CLOSE;
        gpu_close.size = sizeof(gh);
        gpu_close.data = &gh;
        Call(session, IVP_LOAD_CLOSE, gpu_close, nullptr, 0, gr);
    }
#endif

#ifdef IMAGELOADER_HAS_D3D12
    // The D3D12 backend is the only hardware backend in this build. Two facts
    // must hold whatever the machine is: D3D exposes no JPEG decoder profile, and
    // a source nobody accelerates keeps INFO on CPU without inventing a fallback.
    // Whether the adapter, the profiles or a decodable geometry exist is a
    // property of the machine, so it is reported rather than asserted.
    {
        imageloader::GpuContext& gpu = imageloader::GpuContext::Instance();
        const bool available = gpu.Available();
        const uint64_t decodes_before = gpu.Decodes();
        const uint32_t warnings_before = gpu.WarningCount();
        std::printf("d3d12 backend: %s (%s)\n",
            available ? "available" : "unavailable",
            available ? gpu.Adapter().name.c_str() : gpu.LastError().c_str());
        Check(!gpu.HasProfile(IVP_LOAD_CODEC_JPEG),
            "D3D12 exposes no JPEG decoder profile");
        if (available)
        {
            uint32_t tier = 0;
            std::string support_error;
            Check(!gpu.DecodeSupport(IVP_LOAD_CODEC_JPEG, 256, 256, tier,
                    support_error),
                "D3D12 refuses a JPEG block, so JPEG stays on the CPU path");
            std::printf("d3d12 backend: AV1 Profile0 profile %s, HEVC Main profile %s\n",
                gpu.HasProfile(IVP_LOAD_CODEC_AV1) ? "exposed" : "absent",
                gpu.HasProfile(IVP_LOAD_CODEC_HEVC) ? "exposed" : "absent");
        }

        const imageloader::D3d12ProbeResult probe =
            imageloader::ProbeD3d12(1920, 1080);
        std::printf("d3d12 probe: %s (%s), %u decode profiles, "
                    "hevc main %s/decodable %s/tier %u, "
                    "av1 %s/decodable %s/tier %u\n",
            probe.device_available ? "available" : "unavailable",
            probe.device_available ? probe.adapter_name.c_str()
                                   : probe.error.c_str(),
            probe.profile_count,
            probe.hevc_main_profile ? "yes" : "no",
            probe.hevc_decode_supported ? "yes" : "no", probe.hevc_decode_tier,
            probe.av1_profile0 ? "yes" : "no",
            probe.av1_decode_supported ? "yes" : "no", probe.av1_decode_tier);
        if (!probe.profile_report.empty())
            std::printf("%s", probe.profile_report.c_str());
        if (!probe.adapter_assignment.empty())
            std::printf("d3d12 assignment: %s\n",
                probe.adapter_assignment.c_str());
        if (probe.device_available)
        {
            Check(probe.hevc_decode_supported ? probe.hevc_main_profile : true,
                "D3D12 HEVC decode support implies the HEVC Main profile");
            Check(probe.av1_decode_supported ? probe.av1_profile0 : true,
                "D3D12 AV1 decode support implies the AV1 Profile 0");
            Check(probe.hevc_decode_supported ? probe.hevc_decode_tier >= 1
                                              : probe.hevc_decode_tier == 0,
                "D3D12 reports a decode tier exactly when HEVC is decodable");
            Check(!probe.profile_report.empty(),
                "an available D3D12 device reports what it enumerated");
            // Every codec the machine can serve is routed to some card, and the
            // route names it: "HEVC -> 0 <name> (...)" (N-17c).
            Check(!probe.adapter_assignment.empty(),
                "a device set reports which card serves which codec");
        }
        else
        {
            Check(probe.profile_count == 0,
                "an unavailable D3D12 device enumerates no decode profile");
        }

        const std::shared_ptr<imageloader::IDecodeBackend> d3d12 =
            imageloader::CreateD3d12Backend();
        Check(d3d12 != nullptr, "the D3D12 backend constructs");
        Check(d3d12->Kind() == IVP_LOAD_BACKEND_HARDWARE,
            "the D3D12 backend reports HARDWARE");
        Check(!d3d12->SupportsBytes(IVP_LOAD_CODEC_HEVC),
            "the D3D12 backend never claims a byte-stream codec");
        Check(!d3d12->SupportsPixels(IVP_LOAD_CODEC_JPEG),
            "the D3D12 backend never claims JPEG");

        // A claim needs both facts: this build's switch and the adapter's
        // profile. Without the switch nothing is claimed even on hardware that
        // exposes the profile, and a direct decode says which switch is missing.
        imageloader::DecodeBlockRequest hevc_request;
        hevc_request.codec = IVP_LOAD_CODEC_HEVC;
        imageloader::DecodedTile hevc_tile;
        std::string hevc_error;
#ifndef IMAGELOADER_D3D12_DECODE_HEVC
        Check(!d3d12->SupportsPixels(IVP_LOAD_CODEC_HEVC),
            "HEVC claims stay off unless IMAGELOADER_D3D12_DECODE_HEVC is on");
        Check(d3d12->DecodePixels(hevc_request, hevc_tile, hevc_error) ==
                IVP_STATUS_UNSUPPORTED,
            "a direct HEVC decode is refused while the switch is off");
        Check(hevc_error.find("compiled out") != std::string::npos,
            "the HEVC refusal names the switch that would enable it");
        Check(hevc_tile.pixels.empty(),
            "a refused HEVC decode produces no pixels");
#endif
        imageloader::DecodeBlockRequest av1_request;
        av1_request.codec = IVP_LOAD_CODEC_AV1;
        imageloader::DecodedTile av1_tile;
        std::string av1_error;
#ifndef IMAGELOADER_D3D12_DECODE_AV1
        Check(!d3d12->SupportsPixels(IVP_LOAD_CODEC_AV1),
            "AV1 claims stay off unless IMAGELOADER_D3D12_DECODE_AV1 is on");
        Check(d3d12->DecodePixels(av1_request, av1_tile, av1_error) ==
                IVP_STATUS_UNSUPPORTED,
            "a direct AV1 decode is refused while the switch is off");
        Check(av1_error.find("compiled out") != std::string::npos,
            "the AV1 refusal names the switch that would enable it");
        Check(av1_tile.pixels.empty(),
            "a refused AV1 decode produces no pixels");
#endif

        // The set must behave as if the backend claimed nothing: the JPEG source
        // above is still served by the CPU and nothing was counted as a fallback.
        IvpLoadInstanceDesc d3d12_info{};
        Check(ReadInstanceInfo(session, handle, d3d12_info),
            "D3D12 INFO succeeds");
        Check((d3d12_info.capabilities & IVP_LOAD_CAP_HARDWARE_DECODE) == 0,
            "a JPEG source claims no hardware decode even with D3D12 built in");
        Check(d3d12_info.backend_active == IVP_LOAD_BACKEND_CPU,
            "the D3D12 build still serves JPEG blocks on the CPU");
        Check(d3d12_info.hardware_fallbacks == 0,
            "an unclaimed D3D12 block is not a hardware fallback");

        // The statistics must describe work that happened, never intent. Nothing
        // above reached the queue, so the decode counter stays put, no warning is
        // invented and the byte accounting is back to zero instead of leaking a
        // per-block reservation (§7.2.4).
        std::printf("d3d12 stats: decodes %llu (+%llu), warnings %llu (+%llu), "
                    "peak %llu B, live %llu B\n",
            static_cast<unsigned long long>(gpu.Decodes()),
            static_cast<unsigned long long>(gpu.Decodes() - decodes_before),
            static_cast<unsigned long long>(gpu.WarningCount()),
            static_cast<unsigned long long>(gpu.WarningCount() - warnings_before),
            static_cast<unsigned long long>(gpu.PeakBytes()),
            static_cast<unsigned long long>(gpu.Bytes()));
        Check(gpu.Decodes() == decodes_before,
            "an unclaimed block counts no hardware decode");
        Check(gpu.WarningCount() == warnings_before,
            "a refusal raises no GPU warning");
        Check(gpu.Bytes() == 0,
            "the D3D12 backend releases its byte accounting per block");
    }

    // NV12 -> RGBA must land on the same bytes the software HEVC path produces
    // from the same planes: that equality is what makes "hardware and software
    // agree" checkable without a decoder profile on this machine (§7.2.5).
    {
        // Hand-built plane with three anchors: limited black, limited white and
        // saturated red. BT.709 lifts red by 1.5748 * 0.5, so the red pixel sits
        // near 201; the BT.601 integer table this code used to carry would give
        // ~179 and is what the N-11c measurement blamed on chroma siting.
        //
        // 4x4 pixels means two chroma rows: the pair at (2,2) picks up row one's
        // second pair, so the red anchor does not disturb the white one above it.
        const uint32_t w = 4;
        const uint32_t h = 4;
        std::vector<uint8_t> y_plane(w * h, 16);
        std::vector<uint8_t> uv_plane(w * (h / 2), 128);
        y_plane[0 * w + 0] = 16;  // (0,0) black
        y_plane[0 * w + 2] = 235; // (2,0) white
        y_plane[0 * w + 3] = 235; // (3,0) white
        // Lower chroma row, second pair: Cb empty, Cr full -> red at luma 16.
        uv_plane[w + 2] = 16;  // Cb
        uv_plane[w + 3] = 240; // Cr
        std::vector<uint8_t> rgba;
        imageloader::ConvertNv12ToRgba(y_plane.data(), w, uv_plane.data(), w, w,
            h, rgba);
        Check(rgba.size() == static_cast<size_t>(w) * h * 4,
            "NV12 conversion sizes the output");
        Check(rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 0 && rgba[3] == 255,
            "NV12 limited black becomes 0,0,0,255");
        Check(rgba[8] == 255 && rgba[9] == 255 && rgba[10] == 255,
            "NV12 limited white becomes 255,255,255");
        const size_t red_off = static_cast<size_t>(2 * w + 2) * 4;
        const int red = rgba[red_off];
        Check(red >= 198 && red <= 204,
            "NV12 red follows BT.709, not the BT.601 integer table");
        Check(rgba[red_off + 1] == 0 && rgba[red_off + 2] == 0,
            "NV12 saturated red keeps green and blue at 0");

        // Whole-picture equality against the software path's own arithmetic on
        // the shared fixture: nearest chroma, the same coefficients, the same
        // 16-bit step and the same top-byte truncation.
        std::filesystem::path fixture(IMAGELOADER_TEST_DATA_DIR);
        fixture /= "hevc_still_yuv420.raw";
        std::ifstream f(fixture, std::ios::binary);
        std::vector<uint8_t> yuv(
            (std::istreambuf_iterator<char>(f)),
            std::istreambuf_iterator<char>());
        Check(yuv.size() == 128u * 72u * 3u / 2u,
            "NV12 comparison fixture has the expected size");
        if (yuv.size() == 128u * 72u * 3u / 2u)
        {
            const uint32_t fw = 128;
            const uint32_t fh = 72;
            const uint8_t* luma = yuv.data();
            const uint8_t* cb = luma + fw * fh;
            const uint8_t* cr = cb + (fw / 2) * (fh / 2);
            std::vector<uint8_t> fuv(fw * (fh / 2), 0);
            for (uint32_t cy = 0; cy < fh / 2; ++cy)
            {
                for (uint32_t cx = 0; cx < fw / 2; ++cx)
                {
                    fuv[cy * fw + cx * 2] = cb[cy * (fw / 2) + cx];
                    fuv[cy * fw + cx * 2 + 1] = cr[cy * (fw / 2) + cx];
                }
            }
            std::vector<uint8_t> fout;
            imageloader::ConvertNv12ToRgba(luma, fw, fuv.data(), fw, fw, fh, fout);

            auto unit = [](int sample, int black, int span) {
                const double u =
                    static_cast<double>(sample - black) / span;
                return u <= 0.0 ? 0.0 : (u >= 1.0 ? 1.0 : u);
            };
            auto to_byte = [](double u) {
                if (u <= 0.0)
                    return static_cast<uint8_t>(0);
                if (u >= 1.0)
                    return static_cast<uint8_t>(255);
                return static_cast<uint8_t>(
                    static_cast<uint16_t>(std::lround(u * 65535.0)) >> 8);
            };
            int worst = 0;
            for (uint32_t yy = 0; yy < fh; ++yy)
            {
                for (uint32_t xx = 0; xx < fw; ++xx)
                {
                    const double lu = unit(luma[yy * fw + xx], 16, 219);
                    const int ci = (yy / 2) * fw + (xx / 2) * 2;
                    const double cbu = unit(fuv[ci], 16, 224) - 0.5;
                    const double cru = unit(fuv[ci + 1], 16, 224) - 0.5;
                    const uint8_t exp[3] = {to_byte(lu + 1.5748 * cru),
                        to_byte(lu - 0.1873 * cbu - 0.4681 * cru),
                        to_byte(lu + 1.8556 * cbu)};
                    const size_t off =
                        (static_cast<size_t>(yy) * fw + xx) * 4;
                    for (int c = 0; c < 3; ++c)
                    {
                        worst = std::max(worst,
                            std::abs(static_cast<int>(fout[off + c]) -
                                static_cast<int>(exp[c])));
                    }
                }
            }
            std::printf("nv12 convert: worst channel delta vs the software "
                        "path %d\n", worst);
            Check(worst == 0,
                "NV12 conversion reproduces the software path byte for byte");
        }
    }
#endif

    const std::string big_path = (std::filesystem::temp_directory_path() /
        "imageloader_decode_test_big.tif").string();
    const std::vector<uint8_t> big_file = MakeBigTiffPyramid();
    {
        ProbeResult big_probe;
        Check(DoProbe(session, big_path, big_file, big_probe),
            "BigTIFF pyramid probe succeeds");
        Check(big_probe.desc.container == IVP_LOAD_CONTAINER_BIGTIFF,
            "BigTIFF container reported");
        Check((big_probe.desc.flags & IVP_LOAD_SOURCE_NATIVE_PYRAMID) != 0,
            "BigTIFF reports native pyramid");
        Check(big_probe.desc.level_count == 2, "BigTIFF SubIFD level count");
        if (big_probe.levels.size() == 2)
        {
            Check(big_probe.levels[1].width == 2 &&
                    big_probe.levels[1].height == 2,
                "BigTIFF SubIFD dimensions");
            Check((big_probe.levels[1].flags & IVP_LOAD_LEVEL_NATIVE_PYRAMID) != 0,
                "BigTIFF SubIFD pyramid flag");
        }

        std::vector<uint8_t> big_path_bytes(big_path.begin(), big_path.end());
        IvpBuffer ob[2] = {};
        ob[0].desc.struct_size = sizeof(IvpBufferDesc);
        ob[0].desc.role = IVP_ROLE_INPUT;
        ob[0].desc.size = big_path_bytes.size();
        ob[0].data = big_path_bytes.data();
        ob[1].desc.struct_size = sizeof(IvpBufferDesc);
        ob[1].desc.role = IVP_ROLE_OUTPUT;
        ob[1].desc.size = sizeof(IvpLoadInstanceDesc);
        IvpLoadInstanceDesc big_inst{};
        ob[1].data = &big_inst;
        IvpConfigBlob open_cfg{};
        open_cfg.kind = IVP_LOAD_CONFIG_OPEN;
        IvpInvokeResponse r{};
        Check(Call(session, IVP_LOAD_OPEN, open_cfg, ob, 2, r) == IVP_STATUS_OK,
            "BigTIFF open succeeds");
        Check((big_inst.capabilities & IVP_LOAD_CAP_NATIVE_PYRAMID) != 0,
            "BigTIFF instance pyramid capability");

        IvpLoadViewRequest big_vr{};
        big_vr.struct_size = sizeof(big_vr);
        big_vr.handle = big_inst.handle;
        big_vr.src_width = 4.0;
        big_vr.src_height = 4.0;
        big_vr.dst_width = 2;
        big_vr.dst_height = 2;
        big_vr.format = IVP_FORMAT_RGBA8;
        big_vr.filter = IVP_LOAD_FILTER_NEAREST;
        big_vr.quality = IVP_LOAD_QUALITY_NORMAL;
        big_vr.preferred_backend = IVP_LOAD_BACKEND_AUTO;
        std::vector<uint8_t> big_pixels;
        IvpLoadViewInfo big_meta{};
        Check(view(big_vr, big_pixels, big_meta) == IVP_STATUS_OK,
            "BigTIFF downscaled view succeeds");
        Check(big_meta.level == 1, "BigTIFF downscaled view selects pyramid level 1");
        Check(big_pixels.size() == 16 && big_pixels[0] == 90 &&
                big_pixels[1] == 100 && big_pixels[2] == 110 &&
                big_pixels[3] == 255,
            "BigTIFF pyramid pixel (0,0)");
        Check(big_pixels[12] == 100 && big_pixels[13] == 110 &&
                big_pixels[14] == 110,
            "BigTIFF pyramid pixel (1,1)");

        uint32_t h = big_inst.handle;
        IvpConfigBlob close_cfg{};
        close_cfg.kind = IVP_LOAD_CONFIG_CLOSE;
        close_cfg.size = sizeof(h);
        close_cfg.data = &h;
        Call(session, IVP_LOAD_CLOSE, close_cfg, nullptr, 0, r);
    }

    const std::string png_path = (std::filesystem::temp_directory_path() /
        "imageloader_decode_test.png").string();
    {
        const std::vector<uint8_t> png_file = MakeRgbPng();
        ProbeResult png_probe;
        Check(DoProbe(session, png_path, png_file, png_probe),
            "PNG probe succeeds");
        Check(png_probe.desc.container == IVP_LOAD_CONTAINER_PNG,
            "PNG container reported");
        Check((png_probe.desc.flags & IVP_LOAD_SOURCE_SINGLE_BLOCK) != 0 &&
                (png_probe.desc.flags & IVP_LOAD_SOURCE_NO_RANDOM_ACCESS) != 0,
            "PNG single-block flags");
        Check(png_probe.desc.width == 32 && png_probe.desc.height == 32,
            "PNG probe dimensions");
        if (!png_probe.levels.empty())
        {
            Check(png_probe.levels[0].tile_width == 0 &&
                    png_probe.levels[0].format == IVP_FORMAT_RGB8,
                "PNG level descriptor");
        }

        std::vector<uint8_t> png_path_bytes(png_path.begin(), png_path.end());
        IvpBuffer ob[2] = {};
        ob[0].desc.struct_size = sizeof(IvpBufferDesc);
        ob[0].desc.role = IVP_ROLE_INPUT;
        ob[0].desc.size = png_path_bytes.size();
        ob[0].data = png_path_bytes.data();
        ob[1].desc.struct_size = sizeof(IvpBufferDesc);
        ob[1].desc.role = IVP_ROLE_OUTPUT;
        ob[1].desc.size = sizeof(IvpLoadInstanceDesc);
        IvpLoadInstanceDesc png_inst{};
        ob[1].data = &png_inst;
        IvpConfigBlob open_cfg{};
        open_cfg.kind = IVP_LOAD_CONFIG_OPEN;
        IvpInvokeResponse r{};
        Check(Call(session, IVP_LOAD_OPEN, open_cfg, ob, 2, r) == IVP_STATUS_OK,
            "PNG open succeeds");
        Check((png_inst.capabilities & IVP_LOAD_CAP_VIEW_SAMPLE) != 0,
            "PNG open capabilities");

        IvpLoadTileRequest tr{};
        tr.struct_size = sizeof(tr);
        tr.handle = png_inst.handle;
        tr.format = IVP_FORMAT_UNKNOWN;
        std::vector<uint8_t> png_pixels(32 * 32 * 3, 0);
        IvpBuffer tb[1] = {};
        tb[0].desc.struct_size = sizeof(IvpBufferDesc);
        tb[0].desc.role = IVP_ROLE_OUTPUT;
        tb[0].desc.size = png_pixels.size();
        tb[0].data = png_pixels.data();
        IvpConfigBlob tile_cfg{};
        tile_cfg.kind = IVP_LOAD_CONFIG_READ_TILE;
        tile_cfg.size = sizeof(tr);
        tile_cfg.data = &tr;
        Check(Call(session, IVP_LOAD_READ_TILE, tile_cfg, tb, 1, r) ==
                IVP_STATUS_OK, "PNG read_tile succeeds");
        Check(tb[0].desc.width == 32 && tb[0].desc.height == 32 &&
                tb[0].desc.format == IVP_FORMAT_RGB8 &&
                tb[0].desc.stride == 96 && tb[0].desc.size == 32 * 32 * 3,
            "PNG read_tile descriptor");
        tr.tile_x = 1;
        Check(Call(session, IVP_LOAD_READ_TILE, tile_cfg, tb, 1, r) ==
                IVP_STATUS_INVALID_ARGUMENT, "PNG rejects tile x=1");
        uint32_t h = png_inst.handle;
        IvpConfigBlob close_cfg{};
        close_cfg.kind = IVP_LOAD_CONFIG_CLOSE;
        close_cfg.size = sizeof(h);
        close_cfg.data = &h;
        Check(Call(session, IVP_LOAD_CLOSE, close_cfg, nullptr, 0, r) ==
                IVP_STATUS_OK, "PNG close succeeds");
    }

    {
        struct PngVariant
        {
            const char* file_name;
            const char* fixture;
            uint32_t format;
            std::vector<uint8_t> expected;
        };
        const std::vector<PngVariant> variants = {
            {"imageloader_png_gray16.png", "gray16", IVP_FORMAT_GRAY16,
                {0x34, 0x12, 0xcd, 0xab}},
            {"imageloader_png_rgb16.png", "rgb16", IVP_FORMAT_RGB16,
                {0x00, 0x10, 0x00, 0x20, 0x00, 0x30,
                 0xff, 0xff, 0x00, 0x80, 0x01, 0x00}},
            {"imageloader_png_gray_trns.png", "gray_trns", IVP_FORMAT_RGBA8,
                {10, 10, 10, 255, 200, 200, 200, 0}},
            {"imageloader_png_rgb_trns.png", "rgb_trns", IVP_FORMAT_RGBA8,
                {10, 20, 30, 255, 200, 100, 50, 0}},
            {"imageloader_png_gray_alpha.png", "gray_alpha", IVP_FORMAT_RGBA8,
                {100, 100, 100, 128, 200, 200, 200, 64}},
            {"imageloader_png_palette_trns.png", "palette_trns",
                IVP_FORMAT_RGBA8, {255, 0, 0, 128, 0, 255, 0, 255}},
        };
        for (const PngVariant& variant : variants)
        {
            const std::string path = (std::filesystem::temp_directory_path() /
                variant.file_name).string();
            const std::vector<uint8_t> bytes =
                MakePngFixture(variant.fixture);
            ProbeResult probe;
            Check(DoProbe(session, path, bytes, probe),
                "PNG variant probe succeeds");
            Check(probe.desc.container == IVP_LOAD_CONTAINER_PNG &&
                    probe.desc.width == 2 && probe.desc.height == 1 &&
                    probe.levels.size() == 1,
                "PNG variant descriptor");
            if (!probe.levels.empty())
            {
                Check(probe.levels[0].format == variant.format,
                    "PNG variant probe format with alpha/bit depth");
            }
            uint32_t h = 0;
            IvpLoadInstanceDesc inst{};
            Check(OpenTempFile(session, path, bytes, h, inst),
                "PNG variant open succeeds");
            std::vector<uint8_t> out;
            IvpBufferDesc desc{};
            std::string error;
            Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out,
                    desc, error) == IVP_STATUS_OK,
                "PNG variant read_tile succeeds");
            Check(desc.format == variant.format && desc.width == 2 &&
                    desc.height == 1 &&
                    desc.size == variant.expected.size() &&
                    std::equal(variant.expected.begin(),
                        variant.expected.end(), out.begin()),
                "PNG variant decoded pixels");
            CloseHandle(session, h);
            std::filesystem::remove(path);
        }
    }

    auto verify_gradient = [&](const char* name,
        const std::vector<uint8_t>& data, uint32_t format, bool sixteen) {
        const std::string variant_path = (std::filesystem::temp_directory_path() /
            name).string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, variant_path, data, h, inst),
            "variant open succeeds");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "variant read_tile (0,0) succeeds");
        Check(d.width == 2 && d.height == 2 && d.format == format,
            "variant tile format and dimensions");
        const uint32_t bpp = FormatBytesPerPixel(format);
        Check(d.stride == 2 * bpp && d.size == 4 * bpp, "variant tile layout");
        auto sample = [&](size_t pixel, uint32_t channel) -> uint32_t {
            const size_t off = pixel * bpp + channel * (sixteen ? 2u : 1u);
            if (sixteen)
                return out[off] | (static_cast<uint32_t>(out[off + 1]) << 8);
            return out[off] * 257u;
        };
        Check(sample(0, 0) == 10u * 257u && sample(0, 1) == 20u * 257u &&
                sample(0, 2) == 30u * 257u, "variant tile (0,0) pixel");
        Check(sample(2, 0) == 10u * 257u && sample(2, 1) == 40u * 257u &&
                sample(2, 2) == 30u * 257u, "variant tile (0,0) second row");
        Check(ReadTileGeneric(session, h, 0, 1, 1, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "variant read_tile (1,1) succeeds");
        Check(sample(0, 0) == 50u * 257u && sample(0, 1) == 60u * 257u &&
                sample(0, 2) == 30u * 257u, "variant tile (1,1) pixel");
        CloseHandle(session, h);
        std::filesystem::remove(variant_path);
    };
    verify_gradient("imageloader_variant_packbits.tif",
        MakePackBitsPredictorTiff(), IVP_FORMAT_RGB8, false);
    verify_gradient("imageloader_variant_lzw.tif", MakeLzwTiff(),
        IVP_FORMAT_RGB8, false);
    verify_gradient("imageloader_variant_planar.tif", MakePlanarTiff(),
        IVP_FORMAT_RGB8, false);
    verify_gradient("imageloader_variant_rgb16.tif", MakeRgb16Tiff(),
        IVP_FORMAT_RGB16, true);
    verify_gradient("imageloader_variant_lzw_predictor16.tif",
        MakeLzwPredictor16Tiff(), IVP_FORMAT_RGB16, true);
#ifdef IMAGELOADER_HAVE_ZLIB
    verify_gradient("imageloader_variant_deflate.tif", MakeDeflateTiff(),
        IVP_FORMAT_RGB8, false);
#endif

    {
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_deflate_status.tif").string();
#ifdef IMAGELOADER_HAVE_ZLIB
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, MakeDeflateTiff(), h, inst),
            "Deflate TIFF open succeeds");
        CloseHandle(session, h);
        Check(OpenTempFile(session, path, MakeTruncatedDeflateTiff(), h, inst),
            "truncated Deflate TIFF open succeeds");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_PLUGIN_ERROR,
            "truncated Deflate stream is rejected");
        CloseHandle(session, h);
#else
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, MakeDeflateTiff(), h, inst),
            "Deflate TIFF open succeeds without zlib");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_UNSUPPORTED,
            "Deflate reports unsupported when zlib is absent");
        CloseHandle(session, h);
#endif
        std::filesystem::remove(path);
    }

    {
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_big_endian.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, MakeBigEndianTiff(), h, inst),
            "big-endian TIFF open succeeds");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "big-endian TIFF read_tile succeeds");
        const auto expected = RawRgbTiles()[0];
        Check(d.format == IVP_FORMAT_RGB8 && d.width == 2 && d.height == 2 &&
                std::equal(expected.begin(), expected.end(), out.begin()),
            "big-endian TIFF decoded pixels");
        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_packbits_edge.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, MakePackBitsEdgeTiff(), h, inst),
            "compressed edge TIFF open succeeds");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 1, 1, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK,
            "compressed edge TIFF read_tile succeeds");
        const uint8_t expected[3] = {50, 60, 30};
        Check(d.width == 1 && d.height == 1 && d.size == 3 &&
                std::equal(std::begin(expected), std::end(expected), out.begin()),
            "compressed edge TIFF decoded pixels");
        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_truncated_packbits.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, MakeTruncatedPackBitsTiff(), h, inst),
            "truncated PackBits TIFF open succeeds");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_PLUGIN_ERROR,
            "truncated PackBits tile fails");
        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_truncated_none.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, MakeTruncatedUncompressedTiff(), h,
                inst), "truncated uncompressed TIFF open succeeds");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_PLUGIN_ERROR,
            "truncated uncompressed tile fails");
        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_jpegtables.tif").string();
        const std::vector<uint8_t> file = MakeJpegTablesTiledTiff();
        ProbeResult probe;
        Check(DoProbe(session, path, file, probe),
            "JPEGTables TIFF probe succeeds");
        Check(!probe.levels.empty() &&
                probe.levels[0].compression == IVP_LOAD_CODEC_JPEG,
            "JPEGTables TIFF compression reported");
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, file, h, inst),
            "JPEGTables TIFF open succeeds");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "JPEGTables tile (0,0) succeeds");
        Check(d.format == IVP_FORMAT_RGB8 && d.width == 2 && d.height == 2 &&
                std::abs(static_cast<int>(out[0]) - 10) <= 30 &&
                std::abs(static_cast<int>(out[1]) - 20) <= 30 &&
                std::abs(static_cast<int>(out[2]) - 30) <= 30,
            "JPEGTables tile decoded pixels");
        Check(ReadTileGeneric(session, h, 0, 1, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "JPEGTables tile (1,0) succeeds");
        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_alpha_view.png").string();
        const std::vector<uint8_t> file = MakeAlphaPng();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, file, h, inst),
            "alpha PNG open succeeds");
        IvpLoadViewRequest rv{};
        rv.struct_size = sizeof(rv);
        rv.handle = h;
        rv.dst_width = 1;
        rv.dst_height = 1;
        rv.format = IVP_FORMAT_RGBA8;
        rv.filter = IVP_LOAD_FILTER_AREA;
        rv.quality = IVP_LOAD_QUALITY_NORMAL;
        rv.preferred_backend = IVP_LOAD_BACKEND_AUTO;

        std::vector<uint8_t> pixels;
        IvpLoadViewInfo meta{};
        rv.src_x = 0.0;
        rv.src_y = 0.0;
        rv.src_width = 2.0;
        rv.src_height = 1.0;
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "AREA premultiplied alpha view succeeds");
        Check(pixels[0] >= 250 && pixels[1] <= 5 && pixels[2] <= 5 &&
                std::abs(static_cast<int>(pixels[3]) - 128) <= 2,
            "AREA premultiplied alpha blends transparent color");

        rv.src_x = 1.5;
        rv.src_width = 2.0;
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "AREA out-of-bounds edge view succeeds");
        Check((meta.flags & IVP_LOAD_INFO_OUT_OF_BOUNDS) != 0,
            "AREA out-of-bounds flag reported");
        Check(pixels[0] >= 250 && pixels[3] >= 125 && pixels[3] <= 130,
            "AREA out-of-bounds footprint weights transparent black");

        rv.format = IVP_FORMAT_RGB8;
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "AREA edge RGB view succeeds");
        Check(pixels[0] >= 120 && pixels[0] <= 135 && pixels[1] <= 5,
            "AREA transparent edge is composited over black for RGB output");

        rv.format = IVP_FORMAT_RGBA8;
        rv.src_x = 0.0;
        rv.src_width = 2.0;
        rv.dst_width = 3;
        rv.dst_height = 1;
        rv.flags = IVP_LOAD_VIEW_ALLOW_UPSCALE;
        rv.filter = IVP_LOAD_FILTER_BILINEAR;
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "bilinear premultiplied alpha view succeeds");
        const size_t mid = 4;
        Check(pixels[mid] >= 250 && pixels[mid + 1] <= 5 &&
                std::abs(static_cast<int>(pixels[mid + 3]) - 128) <= 2,
            "bilinear premultiplied alpha blends transparent color");

        rv.filter = IVP_LOAD_FILTER_AUTO;
        rv.quality = IVP_LOAD_QUALITY_DRAFT;
        rv.src_x = 0.0;
        rv.src_width = 3.0;
        rv.dst_width = 1;
        rv.dst_height = 1;
        rv.flags = 0;
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "DRAFT view succeeds");
        Check((meta.flags & IVP_LOAD_INFO_APPROXIMATE) != 0 &&
                meta.quality_achieved == IVP_LOAD_QUALITY_DRAFT,
            "DRAFT view reports approximate quality");

        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        // Pins the sampler arithmetic to values computed by hand, so the tiled
        // grid and the 1/65535 cancellation in the kernels cannot drift silently.
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_sample_reference.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, MakeTiledTiff(), h, inst),
            "sample reference open succeeds");
        IvpLoadViewRequest rv{};
        rv.struct_size = sizeof(rv);
        rv.handle = h;
        rv.format = IVP_FORMAT_RGBA8;
        rv.quality = IVP_LOAD_QUALITY_NORMAL;
        rv.preferred_backend = IVP_LOAD_BACKEND_AUTO;

        std::vector<uint8_t> pixels;
        IvpLoadViewInfo meta{};
        // 4x4 -> 1x1 AREA averages the whole image, so the taps span all four
        // tiles: R = mean(10 + 20x) = 40, G = mean(20 + 20y) = 50, B = 30.
        rv.dst_width = 1;
        rv.dst_height = 1;
        rv.src_width = 4.0;
        rv.src_height = 4.0;
        rv.filter = IVP_LOAD_FILTER_AREA;
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "AREA full-image average succeeds");
        Check(std::abs(static_cast<int>(pixels[0]) - 40) <= 1 &&
                std::abs(static_cast<int>(pixels[1]) - 50) <= 1 &&
                std::abs(static_cast<int>(pixels[2]) - 30) <= 1 &&
                pixels[3] == 255,
            "AREA full-image average matches the per-tile mean");

        // 1:1 bilinear lands exactly on source pixel centres, so every channel
        // must round-trip the tiled fixture values, including the tiles that
        // straddle a tile boundary.
        rv.dst_width = 4;
        rv.dst_height = 4;
        rv.filter = IVP_LOAD_FILTER_BILINEAR;
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "bilinear 1:1 view succeeds");
        bool identity = true;
        for (uint32_t y = 0; y < 4; ++y)
        {
            for (uint32_t x = 0; x < 4; ++x)
            {
                const size_t at = (static_cast<size_t>(y) * 4 + x) * 4;
                identity = identity &&
                    std::abs(static_cast<int>(pixels[at]) -
                        (10 + static_cast<int>(x) * 20)) <= 1 &&
                    std::abs(static_cast<int>(pixels[at + 1]) -
                        (20 + static_cast<int>(y) * 20)) <= 1 &&
                    std::abs(static_cast<int>(pixels[at + 2]) - 30) <= 1 &&
                    pixels[at + 3] == 255;
            }
        }
        Check(identity, "bilinear 1:1 view reproduces the tiled fixture");

        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_prefetch_cache.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, MakeRectTiff(), h, inst),
            "prefetch session open succeeds");

        {
            uint32_t queried_handle = h;
            IvpConfigBlob cfg{};
            cfg.kind = IVP_LOAD_CONFIG_INFO;
            cfg.size = sizeof(queried_handle);
            cfg.data = &queried_handle;
            IvpBuffer out[1] = {};
            out[0].desc.struct_size = sizeof(IvpBufferDesc);
            out[0].desc.role = IVP_ROLE_OUTPUT;
            out[0].desc.flags = IVP_BUFFER_FLAG_QUERY_SIZE;
            IvpInvokeResponse r{};
            Check(Call(session, IVP_LOAD_INFO, cfg, out, 1, r) == IVP_STATUS_OK,
                "INFO query succeeds");
            Check(out[0].desc.size == sizeof(IvpLoadInstanceDesc),
                "INFO query size");
            out[0].desc.flags = 0;
            IvpLoadInstanceDesc info{};
            out[0].data = &info;
            out[0].desc.size = sizeof(info);
            Check(Call(session, IVP_LOAD_INFO, cfg, out, 1, r) == IVP_STATUS_OK,
                "INFO succeeds");
            Check(info.handle == h &&
                    info.contract_version == IVP_LOAD_CONTRACT_VERSION &&
                    info.width == 4 && info.height == 2 &&
                    info.cpu_budget_bytes == kDefaultCacheBytes,
                "INFO descriptor fields");
        }

        {
            IvpLoadTileRequest tr{};
            tr.struct_size = sizeof(tr);
            tr.handle = h;
            tr.level = 0;
            tr.tile_x = 0;
            tr.tile_y = 0;
            tr.format = IVP_FORMAT_UNKNOWN;
            std::vector<uint8_t> small(4, 0);
            IvpBuffer out[1] = {};
            out[0].desc.struct_size = sizeof(IvpBufferDesc);
            out[0].desc.role = IVP_ROLE_OUTPUT;
            out[0].desc.size = small.size();
            out[0].data = small.data();
            IvpConfigBlob cfg{};
            cfg.kind = IVP_LOAD_CONFIG_READ_TILE;
            cfg.size = sizeof(tr);
            cfg.data = &tr;
            IvpInvokeResponse r{};
            Check(Call(session, IVP_LOAD_READ_TILE, cfg, out, 1, r) ==
                    IVP_STATUS_INVALID_ARGUMENT,
                "READ_TILE rejects undersized output buffer");
        }

        auto prefetch = [&](uint32_t request_id,
            const std::vector<IvpLoadPrefetchItem>& items) -> IvpStatus {
            IvpLoadPrefetchRequest header{};
            header.struct_size = sizeof(header);
            header.handle = h;
            header.item_count = static_cast<uint32_t>(items.size());
            std::vector<uint8_t> bytes(sizeof(header) +
                items.size() * sizeof(IvpLoadPrefetchItem), 0);
            std::memcpy(bytes.data(), &header, sizeof(header));
            if (!items.empty())
            {
                std::memcpy(bytes.data() + sizeof(header), items.data(),
                    items.size() * sizeof(IvpLoadPrefetchItem));
            }
            IvpConfigBlob cfg{};
            cfg.kind = IVP_LOAD_CONFIG_PREFETCH;
            cfg.size = static_cast<uint32_t>(bytes.size());
            cfg.data = bytes.data();
            IvpInvokeRequest req{};
            req.struct_size = sizeof(req);
            req.request_id = request_id;
            req.opcode = IVP_LOAD_PREFETCH;
            req.config = cfg;
            IvpInvokeResponse resp{};
            resp.struct_size = sizeof(resp);
            const IvpStatus st = session.Dispatch(req, resp);
            return st != IVP_STATUS_OK
                ? st
                : static_cast<IvpStatus>(resp.status);
        };

        std::vector<IvpLoadPrefetchItem> items(2);
        items[0] = {0, 0, 0, 0};
        items[1] = {0, 1, 0, 0};
        Check(prefetch(1111, items) == IVP_STATUS_OK,
            "PREFETCH queues tiles");
        // PREFETCH only enqueues: the worker lands the tiles afterwards, so poll
        // the INFO counters instead of assuming synchronous completion.
        bool prefetched = false;
        for (int attempt = 0; attempt < 300 && !prefetched; ++attempt)
        {
            IvpLoadInstanceDesc info{};
            prefetched = ReadInstanceInfo(session, h, info) &&
                info.cpu_cache_bytes > 0 && info.cache_misses >= 2;
            if (!prefetched)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        Check(prefetched, "PREFETCH populates CPU cache asynchronously");
        {
            uint32_t queried_handle = h;
            IvpConfigBlob cfg{};
            cfg.kind = IVP_LOAD_CONFIG_INFO;
            cfg.size = sizeof(queried_handle);
            cfg.data = &queried_handle;
            IvpLoadInstanceDesc info{};
            IvpBuffer out[1] = {};
            out[0].desc.struct_size = sizeof(IvpBufferDesc);
            out[0].desc.role = IVP_ROLE_OUTPUT;
            out[0].desc.size = sizeof(info);
            out[0].data = &info;
            IvpInvokeResponse r{};
            Check(Call(session, IVP_LOAD_INFO, cfg, out, 1, r) == IVP_STATUS_OK &&
                    info.cpu_cache_bytes > 0,
                "PREFETCH populates CPU cache");
        }

        IvpLoadViewRequest rv{};
        rv.struct_size = sizeof(rv);
        rv.handle = h;
        rv.src_x = 0.0;
        rv.src_y = 0.0;
        rv.src_width = 4.0;
        rv.src_height = 2.0;
        rv.dst_width = 4;
        rv.dst_height = 2;
        rv.format = IVP_FORMAT_RGBA8;
        rv.filter = IVP_LOAD_FILTER_NEAREST;
        rv.quality = IVP_LOAD_QUALITY_NORMAL;
        rv.preferred_backend = IVP_LOAD_BACKEND_AUTO;
        std::vector<uint8_t> pixels;
        IvpLoadViewInfo meta{};
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "view after PREFETCH succeeds");
        Check(meta.tiles_hit == 2 && meta.tiles_decoded == 0,
            "view after PREFETCH hits cached tiles");

        session.Cancel(2222);
        Check(prefetch(2222, {IvpLoadPrefetchItem{0, 0, 0, 0}}) ==
                IVP_STATUS_CANCELLED,
            "pre-cancelled PREFETCH returns CANCELLED");
        Check(prefetch(2222, {IvpLoadPrefetchItem{0, 0, 0, 0}}) ==
                IVP_STATUS_OK,
            "request id cancellation is cleared after dispatch");

        session.Cancel(3333);
        pixels.assign(4 * 2 * 4, 0);
        IvpBuffer vb[2] = {};
        vb[0].desc.struct_size = sizeof(IvpBufferDesc);
        vb[0].desc.role = IVP_ROLE_OUTPUT;
        vb[0].desc.size = pixels.size();
        vb[0].data = pixels.data();
        vb[1].desc.struct_size = sizeof(IvpBufferDesc);
        vb[1].desc.role = IVP_ROLE_OUTPUT;
        vb[1].desc.size = sizeof(meta);
        vb[1].data = &meta;
        IvpConfigBlob vcfg{};
        vcfg.kind = IVP_LOAD_CONFIG_READ_VIEW;
        vcfg.size = sizeof(rv);
        vcfg.data = &rv;
        IvpInvokeRequest vreq{};
        vreq.struct_size = sizeof(vreq);
        vreq.request_id = 3333;
        vreq.opcode = IVP_LOAD_READ_VIEW;
        vreq.config = vcfg;
        vreq.buffer_count = 2;
        vreq.buffers = vb;
        IvpInvokeResponse vresp{};
        vresp.struct_size = sizeof(vresp);
        vresp.buffer_count = 2;
        vresp.buffers = vb;
        Check(session.Dispatch(vreq, vresp) == IVP_STATUS_CANCELLED,
            "pre-cancelled READ_VIEW returns CANCELLED");

        {
            IvpLoadPrefetchRequest header{};
            header.struct_size = sizeof(header);
            header.handle = h;
            header.item_count = 4097;
            IvpConfigBlob cfg{};
            cfg.kind = IVP_LOAD_CONFIG_PREFETCH;
            cfg.size = sizeof(header);
            cfg.data = &header;
            IvpInvokeResponse r{};
            Check(Call(session, IVP_LOAD_PREFETCH, cfg, nullptr, 0, r) ==
                    IVP_STATUS_INVALID_ARGUMENT,
                "PREFETCH rejects excessive item count");
        }
        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        // The worker count must not change the viewport: the same plan rendered
        // with one worker and with a pool has to be byte-identical.
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_threaded_view.tif").string();
        {
            const std::vector<uint8_t> file = MakeRectTiff();
            std::ofstream f(path, std::ios::binary);
            f.write(reinterpret_cast<const char*>(file.data()),
                static_cast<std::streamsize>(file.size()));
        }
        std::shared_ptr<imageloader::Source> source;
        std::string error;
        Check(imageloader::Source::Open(path, imageloader::kDefaultCacheBytes,
                  source, error) == IVP_STATUS_OK,
            "threaded view source opens");
        IvpLoadViewRequest rv{};
        rv.struct_size = sizeof(rv);
        rv.src_width = 4.0;
        rv.src_height = 2.0;
        rv.dst_width = 8;
        rv.dst_height = 4;
        rv.format = IVP_FORMAT_RGBA8;
        rv.filter = IVP_LOAD_FILTER_BILINEAR;
        rv.quality = IVP_LOAD_QUALITY_NORMAL;
        rv.flags = IVP_LOAD_VIEW_NO_CACHE | IVP_LOAD_VIEW_ALLOW_UPSCALE;
        imageloader::ViewPlan plan;
        Check(imageloader::PlanView(*source, rv, plan, error) == IVP_STATUS_OK,
            "threaded view plan succeeds");

        std::vector<uint8_t> single_pixels;
        std::vector<uint8_t> pooled_pixels;
        IvpLoadViewInfo single_meta{};
        IvpLoadViewInfo pooled_meta{};
        const std::function<bool()> no_cancel;
        {
            imageloader::ThreadPool single_pool(1);
            Check(imageloader::RenderView(*source, plan, &single_pool,
                    single_pixels, single_meta, no_cancel, no_cancel, error) ==
                    IVP_STATUS_OK,
                "single-worker view renders");
        }
        {
            imageloader::ThreadPool worker_pool(4);
            Check(imageloader::RenderView(*source, plan, &worker_pool,
                    pooled_pixels, pooled_meta, no_cancel, no_cancel, error) ==
                    IVP_STATUS_OK,
                "pooled view renders");
        }
        Check(single_pixels == pooled_pixels,
            "pooled viewport matches single-worker output");
        Check(single_meta.tiles_decoded == pooled_meta.tiles_decoded,
            "pooled viewport decodes the same tiles");
        // The file cannot be removed while Source still holds the handle.
        source.reset();
        std::error_code remove_error;
        std::filesystem::remove(path, remove_error);
    }

    {
        // Sampling runs as disjoint row bands on the same pool that decodes the
        // tiles. A viewport tall enough to split must therefore come back
        // byte-identical to the single-threaded render, and a superseded frame
        // must clear every row its bands never reached.
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_banded_view.tif").string();
        {
            const std::vector<uint8_t> file = MakeRectTiff();
            std::ofstream f(path, std::ios::binary);
            f.write(reinterpret_cast<const char*>(file.data()),
                static_cast<std::streamsize>(file.size()));
        }
        std::shared_ptr<imageloader::Source> source;
        std::string error;
        Check(imageloader::Source::Open(path, imageloader::kDefaultCacheBytes,
                  source, error) == IVP_STATUS_OK,
            "banded view source opens");
        IvpLoadViewRequest rv{};
        rv.struct_size = sizeof(rv);
        rv.src_width = 4.0;
        rv.src_height = 2.0;
        rv.dst_width = 8;
        rv.dst_height = 128;
        rv.format = IVP_FORMAT_RGBA8;
        rv.filter = IVP_LOAD_FILTER_BILINEAR;
        rv.quality = IVP_LOAD_QUALITY_NORMAL;
        rv.flags = IVP_LOAD_VIEW_NO_CACHE | IVP_LOAD_VIEW_ALLOW_UPSCALE;
        imageloader::ViewPlan plan;
        Check(imageloader::PlanView(*source, rv, plan, error) == IVP_STATUS_OK,
            "banded view plan succeeds");
        const std::function<bool()> never;

        std::vector<uint8_t> serial;
        IvpLoadViewInfo serial_meta{};
        Check(imageloader::RenderView(*source, plan, nullptr, serial,
                  serial_meta, never, never, error) == IVP_STATUS_OK,
            "banded reference renders inline");

        std::vector<uint8_t> banded;
        IvpLoadViewInfo banded_meta{};
        {
            imageloader::ThreadPool pool(4);
            Check(imageloader::RenderView(*source, plan, &pool, banded,
                      banded_meta, never, never, error) == IVP_STATUS_OK,
                "banded viewport renders on the pool");
        }
        Check(serial == banded,
            "banded sampling matches the inline render byte for byte");
        Check(serial_meta.tiles_decoded == banded_meta.tiles_decoded &&
                (banded_meta.flags & IVP_LOAD_INFO_PARTIAL) == 0,
            "banded viewport decodes the same tiles without PARTIAL");

        // Every band stops at its first row, so the whole slice it owns is
        // unsampled and must be cleared rather than left holding arena content.
        const size_t stride = static_cast<size_t>(plan.out_width) * 4u;
        std::vector<uint8_t> stale(static_cast<size_t>(plan.out_height) * stride,
            0x5a);
        IvpLoadViewInfo superseded_meta{};
        const std::function<bool()> always_superseded = []() { return true; };
        {
            imageloader::ThreadPool pool(4);
            Check(imageloader::RenderView(*source, plan, &pool, stale.data(),
                      stride, superseded_meta, never, always_superseded,
                      error) == IVP_STATUS_OK,
                "superseded banded render returns");
        }
        Check((superseded_meta.flags & IVP_LOAD_INFO_PARTIAL) != 0,
            "superseded banded render reports PARTIAL");
        Check(std::all_of(stale.begin(), stale.end(),
                  [](uint8_t v) { return v == 0; }),
            "superseded banded render clears every unsampled row");

        IvpLoadViewInfo cancelled_meta{};
        const std::function<bool()> always_cancelled = []() { return true; };
        {
            imageloader::ThreadPool pool(4);
            Check(imageloader::RenderView(*source, plan, &pool, stale.data(),
                      stride, cancelled_meta, always_cancelled, never,
                      error) == IVP_STATUS_CANCELLED,
                "cancelled banded render reports CANCELLED");
        }
        source.reset();
        std::error_code banded_remove_error;
        std::filesystem::remove(path, banded_remove_error);
    }

    {
        // READ_VIEW renders straight into the host buffer (the shared arena), so
        // a padded stride must be honoured and the padding left untouched.
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_direct_dst.tif").string();
        {
            const std::vector<uint8_t> file = MakeRectTiff();
            std::ofstream f(path, std::ios::binary);
            f.write(reinterpret_cast<const char*>(file.data()),
                static_cast<std::streamsize>(file.size()));
        }
        std::shared_ptr<imageloader::Source> source;
        std::string error;
        Check(imageloader::Source::Open(path, imageloader::kDefaultCacheBytes,
                  source, error) == IVP_STATUS_OK,
            "direct destination source opens");
        IvpLoadViewRequest rv{};
        rv.struct_size = sizeof(rv);
        rv.src_width = 4.0;
        rv.src_height = 2.0;
        rv.dst_width = 8;
        rv.dst_height = 4;
        rv.format = IVP_FORMAT_RGBA8;
        rv.filter = IVP_LOAD_FILTER_BILINEAR;
        rv.quality = IVP_LOAD_QUALITY_NORMAL;
        rv.flags = IVP_LOAD_VIEW_NO_CACHE | IVP_LOAD_VIEW_ALLOW_UPSCALE;
        imageloader::ViewPlan plan;
        Check(imageloader::PlanView(*source, rv, plan, error) == IVP_STATUS_OK,
            "direct destination plan succeeds");
        const std::function<bool()> never;

        std::vector<uint8_t> reference;
        IvpLoadViewInfo reference_meta{};
        Check(imageloader::RenderView(*source, plan, nullptr, reference,
                  reference_meta, never, never, error) == IVP_STATUS_OK,
            "direct destination reference renders");
        const size_t row_bytes = static_cast<size_t>(plan.out_width) * 4u;
        const size_t stride = row_bytes + 24u;
        std::vector<uint8_t> arena(static_cast<size_t>(plan.out_height) * stride,
            0xcd);
        IvpLoadViewInfo meta{};
        Check(imageloader::RenderView(*source, plan, nullptr, arena.data(),
                  stride, meta, never, never, error) == IVP_STATUS_OK,
            "direct destination renders into the host buffer");
        Check(meta.tiles_decoded == reference_meta.tiles_decoded &&
                meta.tiles_missing == reference_meta.tiles_missing,
            "direct destination reports the same tile counts");
        bool rows_match = true;
        bool padding_kept = true;
        for (uint32_t y = 0; y < plan.out_height; ++y)
        {
            const uint8_t* row = arena.data() + static_cast<size_t>(y) * stride;
            if (std::memcmp(row, reference.data() + static_cast<size_t>(y) *
                    row_bytes, row_bytes) != 0)
                rows_match = false;
            for (size_t i = row_bytes; i < stride; ++i)
            {
                if (row[i] != 0xcd)
                    padding_kept = false;
            }
        }
        Check(rows_match, "direct destination pixels match the vector path");
        Check(padding_kept, "direct destination leaves row padding untouched");

        // A superseded frame stops early; whatever the arena held before must not
        // leak into the rows the call never sampled.
        std::vector<uint8_t> stale(static_cast<size_t>(plan.out_height) * stride,
            0x5a);
        IvpLoadViewInfo superseded_meta{};
        const std::function<bool()> always_superseded = []() { return true; };
        Check(imageloader::RenderView(*source, plan, nullptr, stale.data(),
                  stride, superseded_meta, never, always_superseded, error) ==
                IVP_STATUS_OK,
            "superseded direct render returns");
        Check((superseded_meta.flags & IVP_LOAD_INFO_PARTIAL) != 0,
            "superseded direct render reports PARTIAL");
        bool cleared = true;
        for (size_t y = 0; y < plan.out_height; ++y)
        {
            const uint8_t* row = stale.data() + y * stride;
            for (size_t i = 0; i < row_bytes; ++i)
            {
                if (row[i] != 0)
                    cleared = false;
            }
        }
        Check(cleared, "superseded direct render clears the unsampled rows");
        source.reset();
        std::error_code direct_remove_error;
        std::filesystem::remove(path, direct_remove_error);
    }

    {
        // A viewport whose scale sits between two pyramid levels must sample both
        // and mix them, not show an upscaled coarse level. The fixture's levels
        // hold deliberately different values so the mix is observable.
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_lod_blend.tif").string();
        {
            const std::vector<uint8_t> file = MakeBigTiffPyramid();
            std::ofstream f(path, std::ios::binary);
            f.write(reinterpret_cast<const char*>(file.data()),
                static_cast<std::streamsize>(file.size()));
        }
        std::shared_ptr<imageloader::Source> source;
        std::string error;
        Check(imageloader::Source::Open(path, imageloader::kDefaultCacheBytes,
                  source, error) == IVP_STATUS_OK,
            "LOD blend source opens");
        IvpLoadViewRequest rv{};
        rv.struct_size = sizeof(rv);
        rv.src_width = 3.2;
        rv.src_height = 3.2;
        rv.dst_width = 1;
        rv.dst_height = 1;
        rv.format = IVP_FORMAT_RGB8;
        rv.quality = IVP_LOAD_QUALITY_NORMAL;
        imageloader::ViewPlan plan;
        Check(imageloader::PlanView(*source, rv, plan, error) == IVP_STATUS_OK,
            "LOD blend plan succeeds");
        Check(plan.level == 1 && plan.blend_level == 0 &&
                (plan.info_flags & IVP_LOAD_INFO_LOD_BLEND) != 0,
            "between-level scale reports LOD_BLEND");
        Check(plan.blend_weight > 0.5 && plan.blend_weight < 1.0,
            "blend weight follows log2 of the level footprint");

        const std::function<bool()> none;
        std::vector<uint8_t> blended;
        std::vector<uint8_t> coarse;
        std::vector<uint8_t> fine;
        IvpLoadViewInfo blended_meta{};
        IvpLoadViewInfo coarse_meta{};
        IvpLoadViewInfo fine_meta{};
        imageloader::ViewPlan coarse_plan = plan;
        coarse_plan.blend_level = coarse_plan.level;
        coarse_plan.blend_weight = 0.0;
        imageloader::ViewPlan fine_plan = plan;
        fine_plan.blend_weight = 1.0;
        Check(imageloader::RenderView(*source, plan, nullptr, blended,
                  blended_meta, none, none, error) == IVP_STATUS_OK,
            "blended view renders");
        Check(imageloader::RenderView(*source, coarse_plan, nullptr, coarse,
                  coarse_meta, none, none, error) == IVP_STATUS_OK,
            "coarse-only view renders");
        Check(imageloader::RenderView(*source, fine_plan, nullptr, fine,
                  fine_meta, none, none, error) == IVP_STATUS_OK,
            "fine-only view renders");
        Check((blended_meta.flags & IVP_LOAD_INFO_LOD_BLEND) != 0 &&
                (coarse_meta.flags & IVP_LOAD_INFO_LOD_BLEND) == 0,
            "LOD_BLEND flag reflects the plan");
        Check(blended.size() == 3 && coarse.size() == 3 && fine.size() == 3,
            "blended view keeps the 1x1 RGB8 geometry");
        if (blended.size() == 3 && coarse.size() == 3 && fine.size() == 3)
        {
            bool between = true;
            for (size_t i = 0; i < 3; ++i)
            {
                const int lo = std::min<int>(coarse[i], fine[i]) - 1;
                const int hi = std::max<int>(coarse[i], fine[i]) + 1;
                if (blended[i] < lo || blended[i] > hi)
                    between = false;
            }
            Check(between, "blended colour stays between the two levels");
            // The levels differ by more than rounding, so the blend must move the
            // red channel off the coarse value.
            Check(blended[0] != coarse[0] && blended[0] != fine[0],
                "blended colour mixes both levels");
        }
        source.reset();
        std::error_code remove_error;
        std::filesystem::remove(path, remove_error);
    }

    {
        // view_id is the host gesture generation: work queued for an older
        // gesture is dropped and the frame reports PARTIAL, so a pan/zoom burst
        // cannot starve the view the user is actually looking at.
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_view_generation.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, MakeRectTiff(), h, inst),
            "view generation TIFF open succeeds");
        auto render = [&session, h](uint64_t view_id,
                          std::vector<uint8_t>& pixels, IvpLoadViewInfo& meta) {
            IvpLoadViewRequest rv{};
            rv.struct_size = sizeof(rv);
            rv.handle = h;
            rv.view_id = view_id;
            rv.src_width = 4.0;
            rv.src_height = 2.0;
            rv.dst_width = 4;
            rv.dst_height = 2;
            rv.format = IVP_FORMAT_RGBA8;
            rv.filter = IVP_LOAD_FILTER_NEAREST;
            rv.quality = IVP_LOAD_QUALITY_NORMAL;
            rv.flags = IVP_LOAD_VIEW_NO_CACHE;
            pixels.assign(4 * 2 * 4, 0);
            meta = IvpLoadViewInfo{};
            IvpBuffer vb[2] = {};
            vb[0].desc.struct_size = sizeof(IvpBufferDesc);
            vb[0].desc.role = IVP_ROLE_OUTPUT;
            vb[0].desc.size = pixels.size();
            vb[0].data = pixels.data();
            vb[1].desc.struct_size = sizeof(IvpBufferDesc);
            vb[1].desc.role = IVP_ROLE_OUTPUT;
            vb[1].desc.size = sizeof(meta);
            vb[1].data = &meta;
            IvpConfigBlob cfg{};
            cfg.kind = IVP_LOAD_CONFIG_READ_VIEW;
            cfg.size = sizeof(rv);
            cfg.data = &rv;
            IvpInvokeRequest req{};
            req.struct_size = sizeof(req);
            req.request_id = 5100;
            req.opcode = IVP_LOAD_READ_VIEW;
            req.config = cfg;
            req.buffer_count = 2;
            req.buffers = vb;
            IvpInvokeResponse resp{};
            resp.struct_size = sizeof(resp);
            resp.buffer_count = 2;
            resp.buffers = vb;
            return session.Dispatch(req, resp);
        };

        std::vector<uint8_t> pixels;
        IvpLoadViewInfo meta{};
        Check(render(2, pixels, meta) == IVP_STATUS_OK &&
                (meta.flags & IVP_LOAD_INFO_PARTIAL) == 0 &&
                meta.tiles_decoded == 2,
            "newest view_id renders the whole frame");
        Check(render(1, pixels, meta) == IVP_STATUS_OK &&
                (meta.flags & IVP_LOAD_INFO_PARTIAL) != 0 &&
                meta.tiles_decoded == 0 && meta.tiles_missing == 2,
            "stale view_id drops its tiles and reports PARTIAL");
        Check(std::all_of(pixels.begin(), pixels.end(),
                  [](uint8_t v) { return v == 0; }),
            "stale view leaves the output untouched");
        Check(render(0, pixels, meta) == IVP_STATUS_OK &&
                (meta.flags & IVP_LOAD_INFO_PARTIAL) == 0 &&
                meta.tiles_decoded == 2,
            "view_id 0 is always current");
        CloseHandle(session, h);
        std::error_code remove_error;
        std::filesystem::remove(path, remove_error);
    }

    {
        // Malformed directories must stay bounded: cycles stop at the first
        // repeat, impossible grids and lying tables are rejected instead of being
        // indexed, and payloads outside the file fail the read.
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        const auto temp = [](const char* name) {
            return (std::filesystem::temp_directory_path() / name).string();
        };
        std::vector<uint8_t> pixels;
        IvpBufferDesc desc{};
        std::string error;
        std::string path;

        path = temp("imageloader_ifd_cycle.tif");
        Check(OpenTempFile(session, path, MakeIfdCycleTiff(), h, inst),
            "IFD chain cycle still opens");
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_RGB8, pixels, desc,
                  error) == IVP_STATUS_OK && pixels[0] == 7,
            "IFD cycle yields one usable level");
        CloseHandle(session, h);
        std::filesystem::remove(path);

        path = temp("imageloader_subifd_cycle.tif");
        Check(OpenTempFile(session, path, MakeSubIfdCycleTiff(), h, inst),
            "SubIFD cycle still opens");
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_RGB8, pixels, desc,
                  error) == IVP_STATUS_OK,
            "SubIFD cycle does not duplicate the level");
        CloseHandle(session, h);
        std::filesystem::remove(path);

        path = temp("imageloader_subifd_past_eof.tif");
        Check(!OpenTempFile(session, path, MakeSubIfdPastEofTiff(), h, inst),
            "SubIFD past EOF is rejected");
        std::filesystem::remove(path);

        path = temp("imageloader_huge_grid.tif");
        Check(!OpenTempFile(session, path, MakeHugeGridTiff(), h, inst),
            "impossible tile grid is rejected");
        std::filesystem::remove(path);

        path = temp("imageloader_far_tile.tif");
        Check(OpenTempFile(session, path, MakeFarTileOffsetTiff(), h, inst),
            "far tile offsets still open (offsets are read lazily)");
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_RGB8, pixels, desc,
                  error) == IVP_STATUS_IO_ERROR &&
                error.find("past end of source file") != std::string::npos,
            "tile offset past EOF fails the read");
        CloseHandle(session, h);
        std::filesystem::remove(path);

        path = temp("imageloader_lying_count.tif");
        Check(OpenTempFile(session, path, MakeLyingTileCountTiff(), h, inst),
            "lying tile byte counts still open");
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_RGB8, pixels, desc,
                  error) == IVP_STATUS_OUT_OF_MEMORY,
            "tile byte count past the payload limit is refused");
        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_huge_tile.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, MakeHugeTileTiff(), h, inst),
            "huge-tile TIFF open succeeds");
        IvpLoadTileRequest tr{};
        tr.struct_size = sizeof(tr);
        tr.handle = h;
        tr.level = 0;
        tr.tile_x = 0;
        tr.tile_y = 0;
        tr.format = IVP_FORMAT_RGB8;
        tr.max_tile_pixels = 300000000;
        IvpBuffer out[1] = {};
        out[0].desc.struct_size = sizeof(IvpBufferDesc);
        out[0].desc.role = IVP_ROLE_OUTPUT;
        out[0].desc.flags = IVP_BUFFER_FLAG_QUERY_SIZE;
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_READ_TILE;
        cfg.size = sizeof(tr);
        cfg.data = &tr;
        IvpInvokeResponse r{};
        Check(Call(session, IVP_LOAD_READ_TILE, cfg, out, 1, r) ==
                IVP_STATUS_OUT_OF_MEMORY,
            "READ_TILE enforces 256 MiB payload budget");
        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        const std::string strip_path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_strip.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, strip_path, MakeStripTiff(), h, inst),
            "strip open succeeds");
        Check(inst.width == 4 && inst.height == 4, "strip dimensions");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 1, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "strip read_tile succeeds");
        Check(d.width == 4 && d.height == 2 && d.format == IVP_FORMAT_RGB8,
            "strip tile descriptor");
        Check(out[0] == 10 && out[1] == 60 && out[2] == 30 &&
                out[9] == 70 && out[9 + 1] == 60 && out[12] == 10 &&
                out[12 + 1] == 80,
            "strip tile pixels");
        Check(ReadTileGeneric(session, h, 0, 1, 1, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_INVALID_ARGUMENT, "strip rejects tile x=1");
        CloseHandle(session, h);
        std::filesystem::remove(strip_path);
    }

    {
        // A stripped TIFF with no SubIFD chain now carries an in-memory pyramid,
        // so a zoomed-out READ_VIEW stops decoding every strip at full resolution.
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_synthetic_pyramid.tif").string();
        const std::vector<uint8_t> file = MakeSyntheticPyramidTiff();
        ProbeResult probe;
        Check(DoProbe(session, path, file, probe),
            "stripped pyramid probe succeeds");
        Check(probe.desc.level_count == 3, "stripped TIFF gains synthetic levels");
        Check(probe.levels[0].width == kSynthWidth &&
                probe.levels[0].height == kSynthHeight &&
                probe.levels[0].tile_width == kSynthWidth &&
                probe.levels[0].tile_height == 16,
            "synthetic pyramid leaves level 0 untouched");
        Check(probe.levels[1].width == 514 && probe.levels[1].height == 514 &&
                probe.levels[1].tile_width == 514 &&
                probe.levels[1].tile_height == 8 && probe.levels[1].tiles_y == 65,
            "half level geometry follows the strip height");
        Check(probe.levels[2].width == 257 && probe.levels[2].height == 257 &&
                probe.levels[2].tile_height == 4 && probe.levels[2].tiles_y == 65,
            "quarter level geometry follows the strip height");
        Check((probe.levels[1].flags & IVP_LOAD_LEVEL_NATIVE_PYRAMID) == 0 &&
                (probe.desc.flags & IVP_LOAD_SOURCE_NATIVE_PYRAMID) == 0,
            "synthetic levels are not reported as file levels");

        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, path, file, h, inst),
            "stripped pyramid open succeeds");
        std::vector<uint8_t> pixels;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 1, 0, 0, IVP_FORMAT_RGB8, pixels, d, err,
                static_cast<size_t>(514) * 8 * 3) == IVP_STATUS_OK,
            "half level tile decodes");
        Check(d.width == 514 && d.height == 8 && d.format == IVP_FORMAT_RGB8,
            "half level tile descriptor");
        Check(MaxBoxError(pixels, d, 1, 0) <= 1,
            "half level is the 2x2 box average");
        // Last tile of the half level covers three source rows and a single
        // source column, which is where the edge clipping has to be exact.
        Check(ReadTileGeneric(session, h, 1, 0, 64, IVP_FORMAT_RGB8, pixels, d,
                err, static_cast<size_t>(514) * 2 * 3) == IVP_STATUS_OK,
            "half level edge tile decodes");
        Check(d.width == 514 && d.height == 2, "half level edge tile descriptor");
        Check(MaxBoxError(pixels, d, 1, 512) <= 1,
            "half level edge tile clips instead of inventing pixels");

        Check(ReadTileGeneric(session, h, 2, 0, 0, IVP_FORMAT_RGB8, pixels, d, err,
                static_cast<size_t>(257) * 4 * 3) == IVP_STATUS_OK,
            "quarter level tile decodes");
        Check(d.width == 257 && d.height == 4, "quarter level tile descriptor");
        Check(MaxBoxError(pixels, d, 2, 0) <= 1,
            "quarter level is the 4x4 box average");
        Check(ReadTileGeneric(session, h, 2, 0, 65, IVP_FORMAT_RGB8, pixels, d,
                err) == IVP_STATUS_INVALID_ARGUMENT,
            "quarter level rejects tile past the grid");

        // End to end: a quarter-scale viewport must land on the synthesised level
        // instead of decoding level 0 at full resolution.
        IvpLoadViewRequest vr{};
        vr.struct_size = sizeof(vr);
        vr.handle = h;
        vr.view_id = 1;
        vr.src_width = static_cast<double>(kSynthWidth);
        vr.src_height = static_cast<double>(kSynthHeight);
        vr.dst_width = 257;
        vr.dst_height = 257;
        vr.format = IVP_FORMAT_RGB8;
        std::vector<uint8_t> view_pixels(
            static_cast<size_t>(vr.dst_width) * vr.dst_height * 3, 0);
        IvpLoadViewInfo vinfo{};
        IvpBuffer vb[2] = {};
        vb[0].desc.struct_size = sizeof(IvpBufferDesc);
        vb[0].desc.role = IVP_ROLE_OUTPUT;
        vb[0].desc.size = view_pixels.size();
        vb[0].data = view_pixels.data();
        vb[1].desc.struct_size = sizeof(IvpBufferDesc);
        vb[1].desc.role = IVP_ROLE_OUTPUT;
        vb[1].desc.size = sizeof(vinfo);
        vb[1].data = &vinfo;
        IvpConfigBlob vcfg{};
        vcfg.kind = IVP_LOAD_CONFIG_READ_VIEW;
        vcfg.size = sizeof(vr);
        vcfg.data = &vr;
        IvpInvokeResponse vresp{};
        Check(Call(session, IVP_LOAD_READ_VIEW, vcfg, vb, 2, vresp) ==
                IVP_STATUS_OK,
            "read_view succeeds on the synthetic pyramid");
        Check(vinfo.level == 2, "read_view picks the quarter level");
        CloseHandle(session, h);
        std::filesystem::remove(path);
    }

    {
        // A tiled file already random-accesses at tile granularity, and an image
        // below the coarse-level floor has nothing to gain, so neither gets a
        // synthesised pyramid.
        const std::string tiled_path = (std::filesystem::temp_directory_path() /
            "imageloader_no_synth_tiled.tif").string();
        ProbeResult tiled_probe;
        Check(DoProbe(session, tiled_path,
                MakeSyntheticPyramidTiff(1024, 1024, 16, true), tiled_probe),
            "tiled large TIFF probe succeeds");
        Check(tiled_probe.desc.level_count == 1,
            "tiled TIFF does not get synthetic levels");
        std::filesystem::remove(tiled_path);

        const std::string small_path = (std::filesystem::temp_directory_path() /
            "imageloader_no_synth_small.tif").string();
        ProbeResult small_probe;
        Check(DoProbe(session, small_path,
                MakeSyntheticPyramidTiff(128, 128, 16, false), small_probe),
            "small strip TIFF probe succeeds");
        Check(small_probe.desc.level_count == 1,
            "small stripped TIFF stays single level");
        std::filesystem::remove(small_path);
    }

    {
        const auto temp = [](const char* name) {
            return (std::filesystem::temp_directory_path() / name).string();
        };
        // SVS: the label and macro pages are not pyramid levels. Keeping them
        // would make the coarsest level a barcode label instead of tissue.
        ProbeResult svs;
        const std::string svs_path = temp("imageloader_svs.tif");
        Check(DoProbe(session, svs_path, MakeSvsTiff(), svs),
            "SVS probe succeeds");
        Check(svs.desc.level_count == 2, "SVS drops the label and macro pages");
        Check(svs.levels[0].width == 512 && svs.levels[0].height == 512 &&
                svs.levels[1].width == 256 && svs.levels[1].height == 256,
            "SVS keeps the baseline and the reduced page");
        Check((svs.levels[1].flags & IVP_LOAD_LEVEL_NATIVE_PYRAMID) != 0,
            "SVS reduced page is a native pyramid level");
        Check((svs.desc.flags & IVP_LOAD_SOURCE_MULTI_PAGE) != 0,
            "SVS reports multiple pages");
        uint32_t svs_handle = 0;
        IvpLoadInstanceDesc svs_inst{};
        const std::vector<uint8_t> svs_file = MakeSvsTiff();
        Check(OpenTempFile(session, svs_path, svs_file, svs_handle, svs_inst),
            "SVS open succeeds");
        std::vector<uint8_t> svs_pixels;
        IvpBufferDesc svs_desc{};
        std::string svs_err;
        Check(ReadTileGeneric(session, svs_handle, 1, 0, 0, IVP_FORMAT_RGB8,
                svs_pixels, svs_desc, svs_err,
                static_cast<size_t>(256) * 16 * 3) == IVP_STATUS_OK,
            "SVS reduced level decodes");
        const auto svs_first = SynthPatternPixel(0, 0);
        Check(svs_desc.width == 256 && svs_desc.height == 16 &&
                svs_pixels[0] == svs_first[0] && svs_pixels[1] == svs_first[1] &&
                svs_pixels[2] == svs_first[2],
            "SVS reduced level pixels");
        CloseHandle(session, svs_handle);
        std::filesystem::remove(svs_path);

        // OME-TIFF: a planed RGB image repeats every level once per channel, so
        // the pages of one geometry must collapse to a single level.
        ProbeResult ome;
        const std::string ome_path = temp("imageloader_ome.tif");
        Check(DoProbe(session, ome_path, MakeOmeTiff(), ome),
            "OME-TIFF probe succeeds");
        Check(ome.desc.level_count == 2, "OME-TIFF collapses repeated planes");
        Check(ome.levels[0].width == 512 && ome.levels[1].width == 256,
            "OME-TIFF keeps one page per level");
        Check((ome.desc.flags & IVP_LOAD_SOURCE_MULTI_PAGE) != 0,
            "OME-TIFF reports multiple pages");
        std::filesystem::remove(ome_path);

        // A plain multi-page TIFF is a document scan: every page stays a level and
        // the file is still reported as multi-page.
        ProbeResult plain;
        const std::string plain_path = temp("imageloader_multipage.tif");
        Check(DoProbe(session, plain_path, MakePlainMultiPageTiff(), plain),
            "plain multi-page probe succeeds");
        Check(plain.desc.level_count == 3, "plain multi-page keeps every page");
        Check((plain.desc.flags & IVP_LOAD_SOURCE_MULTI_PAGE) != 0,
            "plain multi-page reports multiple pages");
        std::filesystem::remove(plain_path);
    }

    {
        const std::string pal_path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_palette.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, pal_path, MakePaletteTiff(), h, inst),
            "palette open succeeds");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "palette read_tile (0,0) succeeds");
        Check(d.format == IVP_FORMAT_RGB8 && d.width == 2 && d.height == 2,
            "palette tile descriptor");
        Check(out[0] == 0 && out[1] == 255 && out[2] == 0 &&
                out[3] == 1 && out[4] == 254 && out[5] == 0,
            "palette tile pixel values");
        Check(ReadTileGeneric(session, h, 0, 1, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "palette read_tile (1,0) succeeds");
        Check(out[0] == 4 && out[1] == 251 && out[2] == 2,
            "palette tile (1,0) pixel value");
        CloseHandle(session, h);
        std::filesystem::remove(pal_path);
    }

    {
        const std::string rect_path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_rect.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, rect_path, MakeRectTiff(), h, inst),
            "rect open succeeds");
        Check(inst.width == 4 && inst.height == 2, "rect dimensions");

        IvpLoadViewRequest rv{};
        rv.struct_size = sizeof(rv);
        rv.handle = h;
        rv.src_width = 4.0;
        rv.src_height = 2.0;
        rv.dst_width = 2;
        rv.dst_height = 4;
        rv.format = IVP_FORMAT_RGBA8;
        rv.rotation = 90;
        rv.filter = IVP_LOAD_FILTER_NEAREST;
        rv.quality = IVP_LOAD_QUALITY_NORMAL;
        rv.preferred_backend = IVP_LOAD_BACKEND_AUTO;
        std::vector<uint8_t> pixels;
        IvpLoadViewInfo meta{};
        uint32_t out_w = 0;
        uint32_t out_h = 0;
        uint32_t out_fmt = 0;
        Check(view(rv, pixels, meta, &out_w, &out_h, &out_fmt) == IVP_STATUS_OK,
            "non-square rotate 90 view succeeds");
        Check(out_w == 2 && out_h == 4 && out_fmt == IVP_FORMAT_RGBA8,
            "non-square rotate 90 dimensions");
        Check((meta.flags & IVP_LOAD_INFO_UPSCALED) == 0 &&
                (meta.flags & IVP_LOAD_INFO_OUT_OF_BOUNDS) == 0,
            "non-square rotate 90 metadata");
        Check(pixels[0] == 10 && pixels[1] == 40 && pixels[2] == 30 &&
                pixels[3] == 255 && pixels[4] == 10 && pixels[5] == 20 &&
                pixels[(3 * 2) * 4 + 0] == 70 &&
                pixels[(3 * 2) * 4 + 1] == 40 &&
                pixels[(3 * 2 + 1) * 4 + 0] == 70 &&
                pixels[(3 * 2 + 1) * 4 + 1] == 20,
            "non-square rotate 90 pixels");

        rv.flags = IVP_LOAD_VIEW_NATIVE_CROP;
        rv.dst_width = 8;
        rv.dst_height = 8;
        out_w = out_h = 0;
        pixels.assign(8 * 8 * 4, 0);
        Check(view(rv, pixels, meta, &out_w, &out_h) == IVP_STATUS_OK,
            "native crop rotate 90 view succeeds");
        Check(out_w == 2 && out_h == 4, "native crop rotate 90 dimensions");
        Check(pixels[0] == 10 && pixels[1] == 40 && pixels[4] == 10 &&
                pixels[5] == 20,
            "native crop rotate 90 pixels");

        rv.flags = IVP_LOAD_VIEW_ALLOW_UPSCALE;
        rv.dst_width = 4;
        rv.dst_height = 8;
        out_w = out_h = 0;
        pixels.assign(4 * 8 * 4, 0);
        Check(view(rv, pixels, meta, &out_w, &out_h) == IVP_STATUS_OK,
            "upscale rotate 90 view succeeds");
        Check(out_w == 4 && out_h == 8, "upscale rotate 90 dimensions");
        Check((meta.flags & IVP_LOAD_INFO_UPSCALED) != 0,
            "upscale rotate 90 metadata");
        Check(pixels[0] == 10 && pixels[1] == 40 &&
                pixels[(1 * 4) * 4] == 10 && pixels[(1 * 4) * 4 + 1] == 40,
            "upscale rotate 90 pixels");

        rv.flags = 0;
        rv.dst_width = 8;
        rv.dst_height = 4;
        Check(view(rv, pixels, meta) == IVP_STATUS_UNSUPPORTED,
            "upscale without ALLOW_UPSCALE is unsupported");

        rv.rotation = 0;
        rv.dst_width = 4;
        rv.dst_height = 2;
        rv.src_x = -1.0;
        rv.src_width = 4.0;
        rv.filter = IVP_LOAD_FILTER_NEAREST;
        pixels.assign(4 * 2 * 4, 0);
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "out-of-bounds view succeeds");
        Check((meta.flags & IVP_LOAD_INFO_OUT_OF_BOUNDS) != 0,
            "out-of-bounds metadata flag");
        Check(pixels[0] == 0 && pixels[1] == 0 && pixels[2] == 0 &&
                pixels[3] == 0 && pixels[4] == 10 && pixels[5] == 20 &&
                pixels[6] == 30 && pixels[7] == 255,
            "out-of-bounds transparent and source pixels");

        rv.src_x = 0.0;
        rv.dst_width = 4;
        rv.dst_height = 2;
        rv.flags = IVP_LOAD_VIEW_FLIP_X;
        pixels.assign(4 * 2 * 4, 0);
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "flip x view succeeds");
        Check(pixels[0] == 70 && pixels[1] == 20 && pixels[2] == 30 &&
                pixels[(3 * 4)] == 10 && pixels[(3 * 4) + 1] == 20 &&
                pixels[(4 * 4)] == 70 && pixels[(4 * 4) + 1] == 40,
            "flip x pixels");

        rv.flags = IVP_LOAD_VIEW_FLIP_Y;
        pixels.assign(4 * 2 * 4, 0);
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "flip y view succeeds");
        Check(pixels[0] == 10 && pixels[1] == 40 &&
                pixels[(4 * 4)] == 10 && pixels[(4 * 4) + 1] == 20,
            "flip y pixels");

        rv.flags = 0;
        rv.dst_width = 2;
        rv.dst_height = 4;
        rv.rotation = 270;
        pixels.assign(2 * 4 * 4, 0);
        Check(view(rv, pixels, meta, &out_w, &out_h) == IVP_STATUS_OK,
            "rotate 270 view succeeds");
        Check(out_w == 2 && out_h == 4 && pixels[0] == 70 &&
                pixels[1] == 20 && pixels[2] == 30 &&
                pixels[(4)] == 70 && pixels[(4) + 1] == 40 &&
                pixels[(3 * 2 * 4)] == 10 && pixels[(3 * 2 * 4) + 1] == 20 &&
                pixels[((3 * 2 + 1) * 4)] == 10 &&
                pixels[((3 * 2 + 1) * 4) + 1] == 40,
            "rotate 270 pixels");

        rv.rotation = 0;
        rv.dst_width = 4;
        rv.dst_height = 2;
        rv.format = IVP_FORMAT_UNKNOWN;
        pixels.assign(4 * 2 * 4, 0);
        Check(view(rv, pixels, meta, &out_w, &out_h, &out_fmt) ==
                IVP_STATUS_OK, "default-format view succeeds");
        Check(out_w == 4 && out_h == 2 && out_fmt == IVP_FORMAT_RGBA8 &&
                pixels[0] == 10 && pixels[1] == 20 && pixels[2] == 30 &&
                pixels[3] == 255,
            "default-format view pixels");

        rv.format = IVP_FORMAT_RGBA8;
        rv.rotation = 45;
        Check(view(rv, pixels, meta) == IVP_STATUS_INVALID_ARGUMENT,
            "invalid rotation rejected");
        rv.rotation = 0;
        rv.filter = 99;
        Check(view(rv, pixels, meta) == IVP_STATUS_INVALID_ARGUMENT,
            "invalid filter rejected");
        rv.filter = IVP_LOAD_FILTER_NEAREST;
        rv.flags = 0x100;
        Check(view(rv, pixels, meta) == IVP_STATUS_INVALID_ARGUMENT,
            "unknown view flags rejected");
        rv.flags = 0;
        rv.dst_width = 0;
        Check(view(rv, pixels, meta) == IVP_STATUS_INVALID_ARGUMENT,
            "zero dst width rejected");
        rv.dst_width = 4;
        rv.src_width = 0.0;
        Check(view(rv, pixels, meta) == IVP_STATUS_INVALID_ARGUMENT,
            "zero source width rejected");
        rv.src_width = 4.0;
        rv.preferred_backend = 99;
        Check(view(rv, pixels, meta) == IVP_STATUS_INVALID_ARGUMENT,
            "invalid backend rejected");
        rv.preferred_backend = IVP_LOAD_BACKEND_AUTO;

        CloseHandle(session, h);
        Check(OpenTempFile(session, rect_path, MakeRectTiff(), h, inst),
            "rect cache reopen succeeds");
        rv.handle = h;
        rv.src_x = 0.0;
        rv.src_width = 4.0;
        rv.src_height = 2.0;
        rv.dst_width = 4;
        rv.dst_height = 2;
        rv.rotation = 0;
        rv.filter = IVP_LOAD_FILTER_NEAREST;
        rv.flags = 0;
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "rect first cached view succeeds");
        Check(meta.tiles_hit == 0 && meta.tiles_decoded == 2 &&
                meta.tiles_missing == 0 && meta.source_bytes > 0,
            "rect first cached view stats");
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "rect second cached view succeeds");
        Check(meta.tiles_hit == 2 && meta.tiles_decoded == 0 &&
                meta.source_bytes == 0,
            "rect second cached view stats");
        rv.flags = IVP_LOAD_VIEW_NO_CACHE;
        Check(view(rv, pixels, meta) == IVP_STATUS_OK,
            "rect no-cache view succeeds");
        Check(meta.tiles_hit == 0 && meta.tiles_decoded == 2,
            "rect no-cache view stats");

        CloseHandle(session, h);
        std::filesystem::remove(rect_path);
    }

    {
        const std::string jpeg_path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_rect.jpg").string();
        const std::vector<uint8_t> jpeg_file = MakeRectJpeg();
        ProbeResult jpeg_probe;
        Check(DoProbe(session, jpeg_path, jpeg_file, jpeg_probe),
            "JPEG probe succeeds");
        Check(jpeg_probe.desc.container == IVP_LOAD_CONTAINER_JPEG,
            "JPEG container reported");
        Check((jpeg_probe.desc.flags & IVP_LOAD_SOURCE_SINGLE_BLOCK) != 0 &&
                (jpeg_probe.desc.flags & IVP_LOAD_SOURCE_NO_RANDOM_ACCESS) != 0,
            "JPEG single-block flags");
        Check(jpeg_probe.desc.width == 4 && jpeg_probe.desc.height == 2,
            "JPEG probe dimensions");
        if (!jpeg_probe.levels.empty())
        {
            Check(jpeg_probe.levels[0].tile_width == 0 &&
                    jpeg_probe.levels[0].tile_height == 0 &&
                    jpeg_probe.levels[0].format == IVP_FORMAT_RGB8 &&
                    jpeg_probe.levels[0].compression == IVP_LOAD_CODEC_JPEG,
                "JPEG level descriptor");
        }

        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, jpeg_path, jpeg_file, h, inst),
            "JPEG open succeeds");
        Check(inst.width == 4 && inst.height == 2, "JPEG instance dimensions");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "JPEG read_tile succeeds");
        Check(d.width == 4 && d.height == 2 && d.format == IVP_FORMAT_RGB8 &&
                d.stride == 12 && d.size == 24, "JPEG tile descriptor");
        Check(std::abs(static_cast<int>(out[0]) - 10) <= 30 &&
                std::abs(static_cast<int>(out[1]) - 20) <= 30 &&
                std::abs(static_cast<int>(out[2]) - 30) <= 30 &&
                std::abs(static_cast<int>(out[21]) - 70) <= 30 &&
                std::abs(static_cast<int>(out[22]) - 40) <= 30,
            "JPEG decoded pixels");
        Check(ReadTileGeneric(session, h, 0, 1, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_INVALID_ARGUMENT,
            "JPEG rejects tile x=1");
        CloseHandle(session, h);
        std::filesystem::remove(jpeg_path);
    }

    {
        const std::string gray_jpeg_path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_gray.jpg").string();
        const std::vector<uint8_t> gray_jpeg = MakeGrayJpeg();
        ProbeResult gray_probe;
        Check(DoProbe(session, gray_jpeg_path, gray_jpeg, gray_probe),
            "grayscale JPEG probe succeeds");
        Check(gray_probe.desc.width == 2 && gray_probe.desc.height == 2 &&
                !gray_probe.levels.empty() &&
                gray_probe.levels[0].format == IVP_FORMAT_GRAY8,
            "grayscale JPEG probe metadata");
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, gray_jpeg_path, gray_jpeg, h, inst),
            "grayscale JPEG open succeeds");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "grayscale JPEG read_tile succeeds");
        Check(d.format == IVP_FORMAT_GRAY8 && d.width == 2 && d.height == 2 &&
                d.size == 4, "grayscale JPEG tile descriptor");
        const uint8_t expected[4] = {10, 100, 200, 250};
        for (size_t i = 0; i < 4; ++i)
        {
            Check(std::abs(static_cast<int>(out[i]) -
                    static_cast<int>(expected[i])) <= 24,
                "grayscale JPEG decoded pixel");
        }
        CloseHandle(session, h);
        std::filesystem::remove(gray_jpeg_path);
    }

    {
        const std::string truncated_path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_truncated.jpg").string();
        std::vector<uint8_t> truncated = MakeRectJpeg();
        truncated.resize(180);
        ProbeResult probe;
        Check(DoProbe(session, truncated_path, truncated, probe),
            "JPEG header-only probe skips entropy data");
        Check(probe.desc.width == 4 && probe.desc.height == 2,
            "truncated JPEG header dimensions");
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, truncated_path, truncated, h, inst),
            "JPEG header-only open skips entropy decode");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        (void)ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
            err);
        CloseHandle(session, h);
        std::filesystem::remove(truncated_path);
    }

    {
        const std::string jpeg_tiff_path =
            (std::filesystem::temp_directory_path() /
                "imageloader_variant_jpeg_tiff.tif").string();
        const std::vector<uint8_t> jpeg_tiff = MakeJpegTiledTiff();
        ProbeResult jpeg_probe;
        Check(DoProbe(session, jpeg_tiff_path, jpeg_tiff, jpeg_probe),
            "JPEG TIFF probe succeeds");
        Check(jpeg_probe.desc.container == IVP_LOAD_CONTAINER_TIFF,
            "JPEG TIFF container reported");
        if (!jpeg_probe.levels.empty())
        {
            Check(jpeg_probe.levels[0].format == IVP_FORMAT_RGB8 &&
                    jpeg_probe.levels[0].compression == IVP_LOAD_CODEC_JPEG,
                "JPEG TIFF level descriptor");
        }
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, jpeg_tiff_path, jpeg_tiff, h, inst),
            "JPEG TIFF open succeeds");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "JPEG TIFF read_tile (0,0) succeeds");
        Check(d.width == 2 && d.height == 2 && d.format == IVP_FORMAT_RGB8 &&
                d.stride == 6 && d.size == 12, "JPEG TIFF tile descriptor");
        Check(std::abs(static_cast<int>(out[0]) - 10) <= 30 &&
                std::abs(static_cast<int>(out[1]) - 20) <= 30 &&
                std::abs(static_cast<int>(out[2]) - 30) <= 30,
            "JPEG TIFF decoded pixels");
        Check(ReadTileGeneric(session, h, 0, 1, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "JPEG TIFF read_tile (1,0) succeeds");
        Check(d.width == 2 && d.height == 2, "JPEG TIFF edge tile");
        CloseHandle(session, h);
        std::filesystem::remove(jpeg_tiff_path);
    }

    {
        const std::string edge_path = (std::filesystem::temp_directory_path() /
            "imageloader_variant_edge.tif").string();
        uint32_t h = 0;
        IvpLoadInstanceDesc inst{};
        Check(OpenTempFile(session, edge_path, MakeNoCountsEdgeTiff(), h, inst),
            "edge tiff open succeeds");
        Check(inst.width == 3 && inst.height == 3, "edge tiff dimensions");
        std::vector<uint8_t> out;
        IvpBufferDesc d{};
        std::string err;
        Check(ReadTileGeneric(session, h, 0, 1, 1, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "edge tiff tile (1,1) succeeds");
        Check(d.width == 1 && d.height == 1 && d.format == IVP_FORMAT_RGB8 &&
                d.stride == 3 && d.size == 3 &&
                out[0] == 50 && out[1] == 60 && out[2] == 30,
            "edge tiff bottom-right tile");
        Check(ReadTileGeneric(session, h, 0, 0, 1, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "edge tiff tile (0,1) succeeds");
        Check(d.width == 2 && d.height == 1 && d.stride == 6 &&
                d.size == 6 && out[0] == 10 && out[1] == 60 && out[2] == 30,
            "edge tiff bottom-left tile");
        Check(ReadTileGeneric(session, h, 0, 1, 0, IVP_FORMAT_UNKNOWN, out, d,
                err) == IVP_STATUS_OK, "edge tiff tile (1,0) succeeds");
        Check(d.width == 1 && d.height == 2 && d.stride == 3 &&
                d.size == 6 && out[0] == 50 && out[1] == 20 && out[2] == 30 &&
                out[3] == 0,
            "edge tiff top-right tile");
        CloseHandle(session, h);
        std::filesystem::remove(edge_path);
    }

    IvpLoadViewRequest vr{};
    vr.struct_size = sizeof(vr);
    vr.handle = handle;
    vr.src_width = 4.0;
    vr.src_height = 4.0;
    vr.dst_width = 4;
    vr.dst_height = 4;
    vr.format = IVP_FORMAT_RGBA8;
    vr.rotation = 0;
    vr.filter = IVP_LOAD_FILTER_NEAREST;
    vr.quality = IVP_LOAD_QUALITY_NORMAL;
    vr.preferred_backend = IVP_LOAD_BACKEND_AUTO;
    std::vector<uint8_t> pixels;
    IvpLoadViewInfo meta{};
    Check(view(vr, pixels, meta) == IVP_STATUS_OK, "read_view 1:1 succeeds");
    Check(meta.struct_size == sizeof(meta) && meta.level == 0, "read_view meta");
    Check(pixels[0] == 10 && pixels[1] == 20 && pixels[2] == 30 && pixels[3] == 255,
        "read_view pixel (0,0)");
    Check(pixels[(3 * 4 + 3) * 4 + 0] == 70 &&
            pixels[(3 * 4 + 3) * 4 + 1] == 80 &&
            pixels[(3 * 4 + 3) * 4 + 2] == 30,
        "read_view pixel (3,3)");

    vr.rotation = 90;
    Check(view(vr, pixels, meta) == IVP_STATUS_OK, "read_view rotate 90 succeeds");
    for (uint32_t dy = 0; dy < 4; ++dy)
    {
        for (uint32_t dx = 0; dx < 4; ++dx)
        {
            const uint32_t sx = dy;
            const uint32_t sy = 3 - dx;
            const uint8_t r = static_cast<uint8_t>(10 + sx * 20);
            const uint8_t g = static_cast<uint8_t>(20 + sy * 20);
            const size_t p = (dy * 4 + dx) * 4;
            Check(pixels[p] == r && pixels[p + 1] == g && pixels[p + 2] == 30,
                "read_view rotate 90 pixel");
        }
    }

    vr.rotation = 0;
    vr.src_x = 2.0;
    vr.src_y = 2.0;
    vr.src_width = 2.0;
    vr.src_height = 2.0;
    vr.dst_width = 2;
    vr.dst_height = 2;
    pixels.assign(2 * 2 * 4, 0);
    IvpBuffer b[2] = {};
    b[0].desc.struct_size = sizeof(IvpBufferDesc);
    b[0].desc.role = IVP_ROLE_OUTPUT;
    b[0].desc.size = pixels.size();
    b[0].data = pixels.data();
    b[1].desc.struct_size = sizeof(IvpBufferDesc);
    b[1].desc.role = IVP_ROLE_OUTPUT;
    b[1].desc.size = sizeof(meta);
    b[1].data = &meta;
    IvpConfigBlob cfg{};
    cfg.kind = IVP_LOAD_CONFIG_READ_VIEW;
    cfg.size = sizeof(vr);
    cfg.data = &vr;
    IvpInvokeResponse r{};
    Check(Call(session, IVP_LOAD_READ_VIEW, cfg, b, 2, r) == IVP_STATUS_OK,
        "read_view sub-rect succeeds");
    Check(pixels[0] == 50 && pixels[1] == 60, "read_view sub-rect origin");

    {
        uint32_t h = handle;
        IvpConfigBlob close_cfg{};
        close_cfg.kind = IVP_LOAD_CONFIG_CLOSE;
        close_cfg.size = sizeof(h);
        close_cfg.data = &h;
        IvpInvokeResponse close_resp{};
        Check(Call(session, IVP_LOAD_CLOSE, close_cfg, nullptr, 0, close_resp) ==
                IVP_STATUS_OK, "close succeeds");
        IvpConfigBlob info_cfg{};
        info_cfg.kind = IVP_LOAD_CONFIG_INFO;
        info_cfg.size = sizeof(h);
        info_cfg.data = &h;
        IvpBuffer out[1] = {};
        out[0].desc.struct_size = sizeof(IvpBufferDesc);
        out[0].desc.role = IVP_ROLE_OUTPUT;
        out[0].desc.size = 256;
        std::vector<uint8_t> buf(256);
        out[0].data = buf.data();
        Check(Call(session, IVP_LOAD_INFO, info_cfg, out, 1, close_resp) ==
                IVP_STATUS_NO_INSTANCE, "info on closed handle returns NO_INSTANCE");
        Check(Call(session, IVP_LOAD_CLOSE, close_cfg, nullptr, 0, close_resp) ==
                IVP_STATUS_NO_INSTANCE, "second close returns NO_INSTANCE");
    }

    // Host-delivered budgets (contract v3): OPEN carries them, SET_BUDGET adjusts
    // a live handle, and INFO echoes what the plugin actually took.
    {
        // TileCache is exercised directly: shrinking must evict in LRU order, and
        // a synthetic tile of a few tens of KiB is enough to force it without
        // building a multi-megabyte fixture. Keep each tile under budget/8, or the
        // admission rule refuses it and the cache stays empty.
        imageloader::TileCache cache(1024u * 1024u);
        for (uint32_t i = 0; i < 4; ++i)
        {
            auto tile = std::make_shared<imageloader::DecodedTile>();
            tile->width = 128;
            tile->height = 128;
            tile->format = IVP_FORMAT_RGBA8;
            tile->stride = 128 * 4;
            tile->pixels.assign(128 * 128 * 4, static_cast<uint8_t>(i));
            cache.Put({0, i, 0, IVP_FORMAT_RGBA8}, tile, true);
        }
        Check(cache.UsedBytes() == 4u * 128u * 128u * 4u, "cache fills all four tiles");
        Check(cache.PeakBytes() == cache.UsedBytes(), "cache peak tracks the high-water mark");

        cache.SetBudget(100u * 1024u);
        Check(cache.BudgetBytes() == 100u * 1024u, "SetBudget takes the new budget");
        Check(cache.UsedBytes() <= 100u * 1024u, "shrinking evicts down to the budget");
        std::shared_ptr<const imageloader::DecodedTile> hit;
        Check(!cache.Get({0, 0, 0, IVP_FORMAT_RGBA8}, hit),
            "shrinking drops the oldest tile first");
        Check(cache.Get({0, 3, 0, IVP_FORMAT_RGBA8}, hit),
            "shrinking keeps the newest tile");
        Check(cache.PeakBytes() == 4u * 128u * 128u * 4u, "peak survives eviction");
    }

    // Recycled tile buffers: a 4K tile handed back to the pool must come out of
    // the next tile with the same capacity, and the pool must stay at two slots
    // so it cannot hoard memory (design §7.2.6). IMAGELOADER_TILE_POOL_MB=0
    // disables the recycle on purpose, so the assertions step aside for it.
    {
        imageloader::TileBufferPool& pool = imageloader::TileBufferPool::Instance();
        if (pool.LimitBytes() == 0)
        {
            std::printf("host tile pool: recycle disabled by "
                        "IMAGELOADER_TILE_POOL_MB=0, assertions skipped\n");
        }
        else
        {
            const uint64_t taken_before = pool.Taken();
            const uint64_t given_before = pool.Given();
            pool.Clear();
            Check(pool.Bytes() == 0 && pool.Slots() == 0, "pool starts empty after Clear");

            std::vector<uint8_t> first(4096, 7);
            pool.Give(std::move(first));
            Check(pool.Slots() == 1, "pool takes one buffer back");
            std::vector<uint8_t> warm = pool.Take();
            Check(warm.size() == 0 && warm.capacity() >= 4096,
                "Take hands out capacity, not size");
            Check(pool.Slots() == 0, "Take empties the slot");
            Check(pool.Taken() == taken_before + 1, "Take counts the recycle");
            Check(pool.Given() == given_before + 1, "Give counts the return");

            pool.Give(std::move(warm));
            pool.Give(std::vector<uint8_t>(4096, 1));
            pool.Give(std::vector<uint8_t>(4096, 2));
            Check(pool.Slots() == imageloader::TileBufferPool::kSlots,
                "pool caps at two slots");
            const uint64_t dropped_before = pool.Dropped();
            pool.Give(std::vector<uint8_t>(4096, 3));
            Check(pool.Dropped() == dropped_before + 1,
                "a third buffer is dropped instead of kept");
            pool.Give(std::vector<uint8_t>(
                imageloader::TileBufferPool::kMaxBufferBytes + 1, 0));
            Check(pool.Slots() == imageloader::TileBufferPool::kSlots,
                "an oversized buffer is not admitted");
            const char* pool_env = std::getenv("IMAGELOADER_TILE_POOL_MB");
            Check(pool.LimitBytes() <= imageloader::TileBufferPool::kMaxTotalBytes,
                "the resident ceiling never exceeds the default");
            if (pool_env == nullptr || pool_env[0] == '\0')
            {
                Check(pool.LimitBytes() ==
                        imageloader::TileBufferPool::kMaxTotalBytes,
                    "without IMAGELOADER_TILE_POOL_MB the ceiling is two slots");
            }
            Check(pool.Bytes() <= pool.LimitBytes(),
                "the resident bytes never exceed the ceiling");
            pool.Clear();
            Check(pool.Bytes() == 0 && pool.Slots() == 0, "Clear empties the pool again");
        }
    }

    // The recycle is scratch memory the host budget does not see, so its
    // residency has to be reported somewhere: one line, at the end, next to the
    // other counters an operator needs when a run holds more than expected.
    std::printf("host tile pool: limit %llu B, resident %llu B, slots %zu, "
                "taken %llu, given %llu, dropped %llu\n",
        static_cast<unsigned long long>(
            imageloader::TileBufferPool::Instance().LimitBytes()),
        static_cast<unsigned long long>(
            imageloader::TileBufferPool::Instance().Bytes()),
        imageloader::TileBufferPool::Instance().Slots(),
        static_cast<unsigned long long>(
            imageloader::TileBufferPool::Instance().Taken()),
        static_cast<unsigned long long>(
            imageloader::TileBufferPool::Instance().Given()),
        static_cast<unsigned long long>(
            imageloader::TileBufferPool::Instance().Dropped()));

    // Pinned tiles survive traffic-driven eviction; the host budget still wins
    // over a pin, because the contract promises cpu_cache_bytes <= budget.
    {
        const size_t tile_bytes = 128u * 128u * 4u;
        imageloader::TileCache cache(tile_bytes * 8u);
        auto make_tile = [tile_bytes](uint32_t ty) {
            auto tile = std::make_shared<imageloader::DecodedTile>();
            tile->width = 128;
            tile->height = 128;
            tile->format = IVP_FORMAT_RGBA8;
            tile->stride = 128 * 4;
            tile->pixels.assign(tile_bytes, static_cast<uint8_t>(ty));
            return tile;
        };
        for (uint32_t ty = 0; ty < 8; ++ty)
            cache.Put({0, 0, ty, IVP_FORMAT_RGBA8}, make_tile(ty), true);
        Check(cache.UsedBytes() == 8u * tile_bytes, "pin cache fills eight tiles");

        cache.Pin({0, 0, 0, IVP_FORMAT_RGBA8});
        Check(cache.PinnedBytes() == tile_bytes, "pin accounts the protected tile");

        // The ninth tile has to evict something; the pinned (and oldest) one stays.
        cache.Put({0, 0, 8, IVP_FORMAT_RGBA8}, make_tile(8), true);
        std::shared_ptr<const imageloader::DecodedTile> hit;
        Check(cache.Get({0, 0, 0, IVP_FORMAT_RGBA8}, hit),
            "pinned tile survives an eviction sweep");
        Check(!cache.Get({0, 0, 1, IVP_FORMAT_RGBA8}, hit),
            "the oldest unpinned tile is the victim instead");
        Check(cache.UsedBytes() == 8u * tile_bytes, "eviction keeps the cache at budget");

        cache.Unpin({0, 0, 0, IVP_FORMAT_RGBA8});
        Check(cache.PinnedBytes() == 0, "unpin releases the accounting");
        Check(cache.UsedBytes() == 8u * tile_bytes, "unpin does not drop the tile itself");

        // A host shrink outranks any remaining pin.
        cache.Pin({0, 0, 8, IVP_FORMAT_RGBA8});
        cache.SetBudget(tile_bytes * 2u);
        Check(cache.UsedBytes() <= tile_bytes * 2u,
            "SetBudget still reaches the requested size with pinned entries");
        Check(cache.PinnedBytes() <= cache.UsedBytes(),
            "pinned accounting follows the evicted entries");
    }

    {
        const std::string budget_path = (std::filesystem::temp_directory_path() /
            "imageloader_decode_budget.tif").string();
        {
            std::ofstream f(budget_path, std::ios::binary);
            f.write(reinterpret_cast<const char*>(file.data()),
                static_cast<std::streamsize>(file.size()));
        }
        const std::vector<uint8_t> path_bytes(budget_path.begin(), budget_path.end());
        auto open_with = [&](bool with_request, uint32_t flags,
                             uint64_t cpu_bytes, uint64_t gpu_bytes,
                             IvpLoadInstanceDesc& instance,
                             IvpInvokeResponse& response) {
            IvpLoadOpenRequest open_req{};
            open_req.struct_size = sizeof(open_req);
            open_req.flags = flags;
            open_req.cpu_budget_bytes = cpu_bytes;
            open_req.gpu_budget_bytes = gpu_bytes;
            IvpBuffer ob[2] = {};
            ob[0].desc.struct_size = sizeof(IvpBufferDesc);
            ob[0].desc.role = IVP_ROLE_INPUT;
            ob[0].desc.size = path_bytes.size();
            ob[0].data = const_cast<uint8_t*>(path_bytes.data());
            ob[1].desc.struct_size = sizeof(IvpBufferDesc);
            ob[1].desc.role = IVP_ROLE_OUTPUT;
            ob[1].desc.size = sizeof(instance);
            ob[1].data = &instance;
            IvpConfigBlob cfg{};
            cfg.kind = IVP_LOAD_CONFIG_OPEN;
            if (with_request)
            {
                cfg.size = sizeof(open_req);
                cfg.data = &open_req;
            }
            return Call(session, IVP_LOAD_OPEN, cfg, ob, 2, response);
        };

        // A budget below the floor is clamped up, not rejected.
        {
            IvpLoadInstanceDesc instance{};
            IvpInvokeResponse resp{};
            Check(open_with(true, 0, 1024u * 1024u, 0, instance, resp) ==
                    IVP_STATUS_OK,
                "OPEN with a tiny CPU budget succeeds");
            Check(instance.cpu_budget_bytes == kMinCacheBytes,
                "tiny CPU budget is clamped to the floor");
            Check((instance.capabilities & IVP_LOAD_CAP_HOST_BUDGET) != 0,
                "OPEN advertises host budgets");
            CloseHandle(session, instance.handle);
        }

        // A reasonable budget is honored as-is and echoed by INFO.
        {
            IvpLoadInstanceDesc instance{};
            IvpInvokeResponse resp{};
            Check(open_with(true, 0, 128u * 1024u * 1024u, 64u * 1024u * 1024u,
                      instance, resp) == IVP_STATUS_OK,
                "OPEN with explicit budgets succeeds");
            Check(instance.cpu_budget_bytes == 128u * 1024u * 1024u &&
                    instance.gpu_budget_bytes == 64u * 1024u * 1024u,
                "OPEN echo carries the requested budgets");

            const uint32_t h = instance.handle;
            std::vector<uint8_t> tile_pixels;
            IvpBufferDesc tdesc{};
            std::string error;
            const IvpStatus decoded = ReadTileGeneric(session, h, 0, 0, 0,
                IVP_FORMAT_RGBA8, tile_pixels, tdesc, error);
            Check(decoded == IVP_STATUS_OK, "tile decodes under a host budget");

            IvpLoadInstanceDesc info{};
            Check(ReadInstanceInfo(session, h, info), "INFO after OPEN");
            Check(info.cpu_budget_bytes == 128u * 1024u * 1024u &&
                    info.gpu_budget_bytes == 64u * 1024u * 1024u,
                "INFO keeps the OPEN budgets");
            Check(info.cpu_peak_bytes > 0 &&
                    info.cpu_peak_bytes >= info.cpu_cache_bytes,
                "INFO reports a CPU peak at least as large as the live cache");
            Check(info.gpu_peak_bytes == 0, "no GPU backend means no GPU peak");

            // Shrink through SET_BUDGET: the cache must obey immediately.
            auto set_budget = [&](uint64_t cpu_bytes, uint64_t gpu_bytes,
                                  uint32_t flags, uint32_t handle,
                                  IvpInvokeResponse& set_resp) {
                IvpLoadBudgetRequest req{};
                req.struct_size = sizeof(req);
                req.handle = handle;
                req.flags = flags;
                req.cpu_budget_bytes = cpu_bytes;
                req.gpu_budget_bytes = gpu_bytes;
                IvpConfigBlob cfg{};
                cfg.kind = IVP_LOAD_CONFIG_SET_BUDGET;
                cfg.size = sizeof(req);
                cfg.data = &req;
                return Call(session, IVP_LOAD_SET_BUDGET, cfg, nullptr, 0,
                    set_resp);
            };

            IvpInvokeResponse sr{};
            Check(set_budget(kMinCacheBytes, 0, 0, h, sr) == IVP_STATUS_OK,
                "SET_BUDGET shrinks the CPU budget");
            Check(ReadInstanceInfo(session, h, info) &&
                    info.cpu_budget_bytes == kMinCacheBytes,
                "INFO shows the shrunk budget");
            Check(info.cpu_cache_bytes <= info.cpu_budget_bytes,
                "cache stays inside the shrunk budget");
            Check(info.gpu_budget_bytes == 64u * 1024u * 1024u,
                "a zero GPU field leaves that side alone");

            Check(set_budget(0, 0, 0, h, sr) == IVP_STATUS_OK,
                "SET_BUDGET with both fields zero is a no-op");
            Check(ReadInstanceInfo(session, h, info) &&
                    info.cpu_budget_bytes == kMinCacheBytes,
                "no-op SET_BUDGET keeps the budget");

            Check(set_budget(0, 0, 1, h, sr) == IVP_STATUS_INVALID_ARGUMENT,
                "SET_BUDGET rejects non-zero flags");
            Check(set_budget(kMinCacheBytes, 0, 0, h + 100, sr) ==
                    IVP_STATUS_NO_INSTANCE,
                "SET_BUDGET rejects an unknown handle");
            CloseHandle(session, h);
        }

        // A v2 host sends OPEN without the optional request: defaults apply.
        {
            IvpLoadInstanceDesc instance{};
            IvpInvokeResponse resp{};
            Check(open_with(false, 0, 0, 0, instance, resp) == IVP_STATUS_OK,
                "OPEN without a request struct still works");
            Check(instance.cpu_budget_bytes == kDefaultCacheBytes,
                "OPEN without a request keeps the default budget");
            CloseHandle(session, instance.handle);
        }

        // Non-zero reserved flags are a caller bug, not a hint.
        {
            IvpLoadInstanceDesc instance{};
            IvpInvokeResponse resp{};
            Check(open_with(true, 4, 0, 0, instance, resp) ==
                    IVP_STATUS_INVALID_ARGUMENT,
                "OPEN rejects unknown request flags");
        }
        std::filesystem::remove(budget_path);
    }

    // Bare HEVC elementary streams: the always-built SPS reader covers
    // PROBE/OPEN and the pixel backend decodes the whole still.
    {
        auto read_fixture = [](const char* name) -> std::vector<uint8_t> {
            std::filesystem::path fixture(IMAGELOADER_TEST_DATA_DIR);
            fixture /= name;
            std::ifstream f(fixture, std::ios::binary);
            if (!f)
                return {};
            return std::vector<uint8_t>(std::istreambuf_iterator<char>(f),
                std::istreambuf_iterator<char>());
        };
        const std::vector<uint8_t> stream = read_fixture("hevc_still.265");
        const std::vector<uint8_t> yuv = read_fixture("hevc_still_yuv420.raw");
        Check(!stream.empty(), "HEVC fixture is missing");
        Check(yuv.size() == 128u * 72u * 3u / 2u,
            "HEVC reference has the wrong size");
        const std::string hevc_path = (std::filesystem::temp_directory_path() /
            "imageloader_decode_hevc.265").string();
        if (!stream.empty())
        {
            if (!HevcSoftwareDecoderAvailable())
            {
                ProbeResult rejected{};
                Check(!DoProbe(session, hevc_path, stream, rejected, true),
                    "raw HEVC without a software decoder is rejected");
            }
            else
            {
                ProbeResult hp{};
                Check(DoProbe(session, hevc_path, stream, hp),
                    "HEVC probe succeeds");
                Check(hp.desc.width == 128 && hp.desc.height == 72,
                    "HEVC probe dimensions");
                Check(hp.desc.level_count == 1, "HEVC probe one level");
                Check(hp.desc.container == IVP_LOAD_CONTAINER_UNKNOWN,
                    "raw HEVC has no container id");
                Check((hp.desc.flags & IVP_LOAD_SOURCE_SINGLE_BLOCK) != 0 &&
                        (hp.desc.flags & IVP_LOAD_SOURCE_NO_RANDOM_ACCESS) != 0,
                    "raw HEVC is a single non-random block");
                Check(!hp.levels.empty(), "HEVC probe levels present");
                if (!hp.levels.empty())
                {
                    const auto& lv = hp.levels[0];
                    Check(lv.compression == IVP_LOAD_CODEC_HEVC,
                        "HEVC level compression");
                    Check(lv.format == IVP_FORMAT_RGBA8, "HEVC level RGBA8");
                    Check((lv.flags & IVP_LOAD_LEVEL_NO_RANDOM_ACCESS) != 0,
                        "HEVC level has no random access");
                    Check(lv.tile_width == 0 && lv.tile_height == 0 &&
                            lv.tiles_x == 0 && lv.tiles_y == 0,
                        "single HEVC level has no tile grid");
                }

                // First handle: READ_TILE drives the whole-stream decode.
                uint32_t h = 0;
                IvpLoadInstanceDesc inst{};
                Check(OpenTempFile(session, hevc_path, stream, h, inst),
                    "HEVC open succeeds");
                Check(inst.width == 128 && inst.height == 72,
                    "HEVC open dimensions");
                Check(inst.backend_active == IVP_LOAD_BACKEND_CPU,
                    "HEVC open starts on CPU");
                Check(inst.hardware_fallbacks == 0, "HEVC open no fallback");
                std::vector<uint8_t> tile_pixels;
                IvpBufferDesc tdesc{};
                std::string error;
                Check(ReadTileGeneric(session, h, 0, 0, 0, IVP_FORMAT_RGBA8,
                        tile_pixels, tdesc, error, 128u * 72u * 4u) ==
                        IVP_STATUS_OK,
                    "HEVC READ_TILE decodes the still");
                Check(tdesc.width == 128 && tdesc.height == 72 &&
                        tdesc.format == IVP_FORMAT_RGBA8,
                    "HEVC READ_TILE geometry");
                Check(tdesc.size == 128u * 72u * 4u,
                    "HEVC READ_TILE byte count");

                auto limited_unit = [](int sample, int black, int span) {
                    const double unit =
                        (sample - black) / static_cast<double>(span);
                    return std::min(1.0, std::max(0.0, unit));
                };
                auto to_byte = [](double unit) {
                    return static_cast<uint8_t>(std::lround(
                        std::min(1.0, std::max(0.0, unit)) * 255.0));
                };
                if (yuv.size() == 128u * 72u * 3u / 2u)
                {
                    const uint8_t* luma = yuv.data();
                    const uint8_t* u_plane = luma + 128u * 72u;
                    const uint8_t* v_plane = u_plane + 64u * 36u;
                    double sum = 0.0;
                    int worst = 0;
                    bool alpha_ok = true;
                    for (uint32_t yy = 0; yy < 72; ++yy)
                    {
                        for (uint32_t xx = 0; xx < 128; ++xx)
                        {
                            const double lu =
                                limited_unit(luma[yy * 128 + xx], 16, 219);
                            const size_t ci = (yy / 2) * 64 + xx / 2;
                            const double cb =
                                limited_unit(u_plane[ci], 16, 224) - 0.5;
                            const double cr =
                                limited_unit(v_plane[ci], 16, 224) - 0.5;
                            const uint8_t exp[3] = {
                                to_byte(lu + 1.5748 * cr),
                                to_byte(lu - 0.1873 * cb - 0.4681 * cr),
                                to_byte(lu + 1.8556 * cb)};
                            const size_t off =
                                (static_cast<size_t>(yy) * 128 + xx) * 4;
                            for (int c = 0; c < 3; ++c)
                            {
                                const int diff = std::abs(
                                    static_cast<int>(tile_pixels[off + c]) -
                                    static_cast<int>(exp[c]));
                                sum += diff;
                                worst = std::max(worst, diff);
                            }
                            alpha_ok = alpha_ok &&
                                tile_pixels[off + 3] == 0xff;
                        }
                    }
                    const double channels = 128.0 * 72.0 * 3.0;
                    Check(worst <= 4, "HEVC READ_TILE samples differ");
                    Check(sum / channels < 0.75,
                        "HEVC READ_TILE samples off on average");
                    Check(alpha_ok, "HEVC READ_TILE alpha is opaque");
                }
                CloseHandle(session, h);

                // Second handle: READ_VIEW decodes uncached and must match.
                uint32_t hv = 0;
                IvpLoadInstanceDesc inst_view{};
                Check(OpenTempFile(session, hevc_path, stream, hv, inst_view),
                    "HEVC reopen succeeds");
                IvpLoadViewRequest vr{};
                vr.struct_size = sizeof(vr);
                vr.handle = hv;
                vr.src_width = 128.0;
                vr.src_height = 72.0;
                vr.dst_width = 128;
                vr.dst_height = 72;
                vr.format = IVP_FORMAT_RGBA8;
                vr.filter = IVP_LOAD_FILTER_NEAREST;
                vr.quality = IVP_LOAD_QUALITY_NORMAL;
                std::vector<uint8_t> view_pixels;
                IvpLoadViewInfo vmeta{};
                Check(view(vr, view_pixels, vmeta) == IVP_STATUS_OK,
                    "HEVC READ_VIEW renders the still");
                Check(vmeta.level == 0 && vmeta.tiles_decoded == 1 &&
                        vmeta.tiles_missing == 0,
                    "HEVC READ_VIEW decoded the whole-image tile");
                Check(vmeta.source_bytes == stream.size(),
                    "HEVC READ_VIEW reports the stream bytes");
                Check(view_pixels == tile_pixels,
                    "HEVC READ_VIEW matches READ_TILE at 1:1");

                IvpLoadInstanceDesc hinfo{};
                Check(ReadInstanceInfo(session, hv, hinfo),
                    "HEVC INFO succeeds");
#ifndef IMAGELOADER_D3D12_DECODE_HEVC
                Check((hinfo.capabilities & IVP_LOAD_CAP_HARDWARE_DECODE) == 0,
                    "default build advertises no HEVC hardware decode");
#endif
                Check(hinfo.hardware_fallbacks == 0,
                    "HEVC software decode counts no hardware fallback");
#ifdef IMAGELOADER_HAS_D3D12
                Check(imageloader::GpuContext::Instance().Bytes() == 0,
                    "a HEVC block leaves no GPU bytes reserved");
#endif
                if ((hinfo.capabilities & IVP_LOAD_CAP_HARDWARE_DECODE) == 0)
                {
                    Check(hinfo.backend_active == IVP_LOAD_BACKEND_CPU,
                        "unaccelerated HEVC source reports CPU");
                }
                CloseHandle(session, hv);

                // PROBE/OPEN read only the SPS: a prefix with parameter sets
                // but no slice data probes fine and fails only at READ_VIEW.
                const std::vector<uint8_t> header_only(stream.begin(),
                    stream.begin() +
                        std::min<size_t>(stream.size(), 200));
                const std::string hevc_head_path =
                    (std::filesystem::temp_directory_path() /
                        "imageloader_decode_hevc_head.265").string();
                ProbeResult hprobe{};
                Check(DoProbe(session, hevc_head_path, header_only, hprobe),
                    "HEVC header-only probe succeeds");
                Check(hprobe.desc.width == 128 && hprobe.desc.height == 72,
                    "HEVC header-only probe reads SPS dimensions");
                uint32_t hh = 0;
                IvpLoadInstanceDesc hinst{};
                Check(OpenTempFile(session, hevc_head_path, header_only, hh,
                        hinst),
                    "HEVC header-only open succeeds");
                IvpLoadViewRequest hvr{};
                hvr.struct_size = sizeof(hvr);
                hvr.handle = hh;
                hvr.src_width = 128.0;
                hvr.src_height = 72.0;
                hvr.dst_width = 128;
                hvr.dst_height = 72;
                hvr.format = IVP_FORMAT_RGBA8;
                hvr.filter = IVP_LOAD_FILTER_NEAREST;
                hvr.quality = IVP_LOAD_QUALITY_NORMAL;
                {
                    std::vector<uint8_t> hpix(128u * 72u * 4u, 0);
                    IvpLoadViewInfo hvm{};
                    IvpBuffer hb[2] = {};
                    hb[0].desc.struct_size = sizeof(IvpBufferDesc);
                    hb[0].desc.role = IVP_ROLE_OUTPUT;
                    hb[0].desc.size = hpix.size();
                    hb[0].data = hpix.data();
                    hb[1].desc.struct_size = sizeof(IvpBufferDesc);
                    hb[1].desc.role = IVP_ROLE_OUTPUT;
                    hb[1].desc.size = sizeof(hvm);
                    hb[1].data = &hvm;
                    IvpConfigBlob hcfg{};
                    hcfg.kind = IVP_LOAD_CONFIG_READ_VIEW;
                    hcfg.size = sizeof(hvr);
                    hcfg.data = &hvr;
                    IvpInvokeResponse hresp{};
                    Check(Call(session, IVP_LOAD_READ_VIEW, hcfg, hb, 2, hresp) !=
                            IVP_STATUS_OK,
                        "header-only HEVC does not decode without slices");
                }
                CloseHandle(session, hh);
                std::filesystem::remove(hevc_head_path);

                // Annex B framing with a broken SPS must be refused, not crash.
                const std::vector<uint8_t> garbage = {
                    0, 0, 0, 1, 0x42, 0x01, 0x00, 0x11};
                const std::string hevc_bad_path =
                    (std::filesystem::temp_directory_path() /
                        "imageloader_decode_hevc_bad.265").string();
                ProbeResult bad{};
                Check(!DoProbe(session, hevc_bad_path, garbage, bad, true),
                    "malformed HEVC SPS is rejected");
                std::filesystem::remove(hevc_bad_path);
            }
        }
        std::filesystem::remove(hevc_path);
    }

    std::filesystem::remove(path);
    std::filesystem::remove(big_path);
    std::filesystem::remove(png_path);

    // The resident pool (P1-4b, design §9): creating a decoder, its heap, a
    // surface and a read-back buffer costs 5~7 ms on UHD 630, and a viewer decodes
    // every tile exactly once, so that cost lands on every tile unless the objects
    // are reused. Decoding the same tile twice must therefore be served the second
    // time without creating anything, while the in-flight accounting keeps
    // returning to zero and the resident half stays inside its budget.
#ifdef IMAGELOADER_HAS_D3D12
    // P1-4b: the pool's two books are resolved when the backend is built, so this
    // reports on any machine with a D3D12 device — no decode required. A machine
    // that does decode prints the same numbers next to its hit/miss counts.
    {
        imageloader::CreateD3d12Backend();
        uint64_t device_budget = 0;
        uint64_t staging_budget = 0;
        imageloader::GpuContext::Instance().PoolBudget(device_budget, staging_budget);
        std::printf("d3d12 pool budgets: device %llu B (IMAGELOADER_D3D12_POOL_MB), "
                    "staging %llu B (IMAGELOADER_D3D12_STAGING_MB)\n",
            static_cast<unsigned long long>(device_budget),
            static_cast<unsigned long long>(staging_budget));
        Check(device_budget > 0 && staging_budget > 0,
            "the D3D12 backend resolves and reports both resident budgets");
    }
    if (imageloader::CreateD3d12Backend()->SupportsPixels(IVP_LOAD_CODEC_HEVC))
    {
        imageloader::GpuContext& gpu = imageloader::GpuContext::Instance();
        std::filesystem::path stream_path(IMAGELOADER_TEST_DATA_DIR);
        stream_path /= "hevc_still.265";
        std::ifstream stream_file(stream_path, std::ios::binary);
        std::vector<uint8_t> stream(
            (std::istreambuf_iterator<char>(stream_file)),
            std::istreambuf_iterator<char>());
        Check(!stream.empty(), "the HEVC pool fixture is missing");
        if (!stream.empty())
        {
            const std::shared_ptr<imageloader::IDecodeBackend> backend =
                imageloader::CreateD3d12Backend();
            imageloader::DecodeBlockRequest request;
            request.codec = IVP_LOAD_CODEC_HEVC;
            request.data = stream.data();
            request.size = stream.size();
            request.width = 128;
            request.height = 72;
            request.target_format = IVP_FORMAT_RGBA8;

            const uint64_t hits_before = gpu.PoolHits();
            const uint64_t misses_before = gpu.PoolMisses();
            bool served = true;
            for (int i = 0; i < 2; ++i)
            {
                imageloader::DecodedTile tile;
                std::string error;
                if (backend->DecodePixels(request, tile, error) != IVP_STATUS_OK)
                {
                    std::printf("d3d12 pool: decode failed: %s\n", error.c_str());
                    std::fflush(stdout);
                    served = false;
                }
            }
            const uint64_t hits = gpu.PoolHits() - hits_before;
            const uint64_t misses = gpu.PoolMisses() - misses_before;
            uint64_t device_budget = 0;
            uint64_t staging_budget = 0;
            gpu.PoolBudget(device_budget, staging_budget);
            std::printf("d3d12 pool: hits +%llu, misses +%llu, resident %llu B "
                        "(device budget %llu B by IMAGELOADER_D3D12_POOL_MB, "
                        "staging budget %llu B by IMAGELOADER_D3D12_STAGING_MB), "
                        "live %llu B\n",
                static_cast<unsigned long long>(hits),
                static_cast<unsigned long long>(misses),
                static_cast<unsigned long long>(gpu.ResidentBytes()),
                static_cast<unsigned long long>(device_budget),
                static_cast<unsigned long long>(staging_budget),
                static_cast<unsigned long long>(gpu.Bytes()));
            if (served)
            {
                // Four kinds are pooled (decoder pair, surface, read-back, upload),
                // so the first decode misses at most those four and the second one
                // must not miss at all.
                Check(misses <= 4,
                    "the first pooled decode creates more objects than it pools");
                Check(hits >= 4,
                    "the second decode did not take the pooled objects");
                Check(gpu.Bytes() == 0,
                    "pooling must not change the in-flight accounting");
                Check(gpu.ResidentBytes() > 0,
                    "a served tile leaves its objects resident");
                Check(gpu.ResidentBytes() <= gpu.PeakResidentBytes(),
                    "the resident peak covers what is resident");
                // P1-4b: the pool is bounded by two independent books; both exist
                // even on a machine that never gets a pooled hit.
                Check(device_budget > 0 && staging_budget > 0,
                    "the pool reports both its device and staging budgets");
            }

            // A transient tile may borrow the mapped read-back instead of copying
            // 33 MB into owned pixels (design §7.2.6). The pixels must not change,
            // the lease must ride along with the tile, and the read-back must come
            // back to the pool once the tile dies.
            {
                imageloader::DecodedTile borrowed;
                borrowed.transient = true;
                std::string error;
                const IvpStatus bs = backend->DecodePixels(request, borrowed, error);
                Check(bs == IVP_STATUS_OK, "a transient hardware decode serves the block");
                imageloader::DecodedTile owned;
                const IvpStatus os = backend->DecodePixels(request, owned, error);
                Check(os == IVP_STATUS_OK, "an owned hardware decode serves the block");
                Check(borrowed.width == owned.width && borrowed.height == owned.height &&
                        borrowed.format == owned.format &&
                        borrowed.stride == owned.stride,
                    "borrowed and owned tiles agree on geometry");
                const size_t owned_bytes = static_cast<size_t>(owned.Bytes());
                Check(borrowed.Bytes() == owned_bytes && owned_bytes != 0 &&
                        std::memcmp(borrowed.Data(), owned.Data(), owned_bytes) == 0,
                    "borrowing the read-back does not change the pixels");
                std::printf("d3d12 transient tile: %s\n",
                    borrowed.Owned() ? "owned" : "borrowed the read-back");
                if (!borrowed.Owned())
                {
                    Check(borrowed.keep_alive != nullptr && borrowed.pixels.empty(),
                        "a borrowed tile carries its read-back lease and no owned "
                        "pixels");
                }
            }
            Check(gpu.Bytes() == 0,
                "a dropped borrowed tile returns its read-back to the pool");
        }
    }
#endif // IMAGELOADER_HAS_D3D12

    // Cache admission across the two tile kinds (design §7.2.6): a tile reached
    // through GetTile owns its pixels and is cached; a transient read still uses
    // the cache when it hits, and on a miss it must not be admitted, because the
    // borrowed read-back would then be sampled at PCIe speed forever.
#ifdef IMAGELOADER_HAS_D3D12
    if (imageloader::CreateD3d12Backend()->SupportsPixels(IVP_LOAD_CODEC_HEVC))
    {
        std::filesystem::path path(IMAGELOADER_TEST_DATA_DIR);
        path /= "hevc_still.265";
        const uint64_t tile_bytes = 128ull * 72ull * 4ull;
        const std::function<bool()> no_cancel;

        std::shared_ptr<imageloader::Source> source;
        std::string error;
        Check(imageloader::Source::Open(path.string(),
                  imageloader::kDefaultCacheBytes, source, error) == IVP_STATUS_OK,
            "the HEVC source opens for the cache test");
        if (source)
        {
            std::shared_ptr<const imageloader::DecodedTile> first;
            bool hit = false;
            uint64_t bytes_read = 0;
            Check(source->GetTile(0, 0, 0, IVP_FORMAT_RGBA8, 0, false, first, hit,
                      bytes_read, error, no_cancel) == IVP_STATUS_OK,
                "a normal HEVC tile decodes");
            Check(first != nullptr && first->Owned(),
                "a tile served through GetTile owns its pixels");
            Check(!hit, "the first decode is a miss");
            Check(first != nullptr && first->pixels.size() == tile_bytes,
                "the owned tile holds a whole 128x72 block");
            Check(source->Stats().cache_bytes >= tile_bytes,
                "an owned tile is admitted to the cache");

            std::shared_ptr<const imageloader::DecodedTile> second;
            bool second_hit = false;
            Check(source->GetTile(0, 0, 0, IVP_FORMAT_RGBA8, 0, false, second,
                      second_hit, bytes_read, error, no_cancel) == IVP_STATUS_OK,
                "the second HEVC tile decodes from the cache");
            Check(second_hit && second == first,
                "a repeat request returns the cached tile itself");

            std::shared_ptr<const imageloader::DecodedTile> cached_transient;
            bool transient_hit = false;
            Check(source->GetTileTransient(0, 0, 0, IVP_FORMAT_RGBA8, 0,
                      cached_transient, transient_hit, bytes_read, error,
                      no_cancel) == IVP_STATUS_OK,
                "a transient read of a cached tile succeeds");
            Check(transient_hit && cached_transient == first &&
                    cached_transient->Owned(),
                "a transient read is served from the cache, not borrowed");
        }

        // A fresh source has an empty cache, so the transient read is a miss: the
        // hardware block hands over its read-back rows and nothing is admitted.
        std::shared_ptr<imageloader::Source> fresh;
        std::string fresh_error;
        Check(imageloader::Source::Open(path.string(),
                  imageloader::kDefaultCacheBytes, fresh, fresh_error) ==
                IVP_STATUS_OK,
            "a second HEVC source opens with an empty cache");
        if (fresh)
        {
            std::shared_ptr<const imageloader::DecodedTile> borrowed;
            bool hit = false;
            uint64_t bytes_read = 0;
            Check(fresh->GetTileTransient(0, 0, 0, IVP_FORMAT_RGBA8, 0, borrowed,
                      hit, bytes_read, fresh_error, no_cancel) == IVP_STATUS_OK,
                "a transient miss still serves the block");
            Check(!hit, "an empty cache makes the transient read a miss");
            Check(borrowed != nullptr && borrowed->Bytes() == tile_bytes,
                "the borrowed tile reports the whole block");
            if (borrowed != nullptr && !borrowed->Owned())
            {
                Check(borrowed->keep_alive != nullptr,
                    "the borrowed tile keeps its read-back alive");
            }
            Check(fresh->Stats().cache_bytes == 0,
                "a borrowed tile is never admitted to the cache");
        }

        // The order the host actually uses: render the viewport first, then read
        // the same block as a tile. The tile read has to be a cache hit, or every
        // viewport would pay one extra hardware decode (design §7.2.6).
        std::shared_ptr<imageloader::Source> rendered;
        std::string render_error;
        Check(imageloader::Source::Open(path.string(),
                  imageloader::kDefaultCacheBytes, rendered, render_error) ==
                IVP_STATUS_OK,
            "a third HEVC source opens for the render-then-tile order");
        if (rendered)
        {
            IvpLoadViewRequest rv{};
            rv.struct_size = sizeof(rv);
            rv.src_width = 128.0;
            rv.src_height = 72.0;
            rv.dst_width = 128;
            rv.dst_height = 72;
            rv.format = IVP_FORMAT_RGBA8;
            rv.filter = IVP_LOAD_FILTER_NEAREST;
            rv.quality = IVP_LOAD_QUALITY_NORMAL;
            imageloader::ViewPlan plan;
            Check(imageloader::PlanView(*rendered, rv, plan, render_error) ==
                    IVP_STATUS_OK,
                "the render-then-tile plan succeeds");
            imageloader::ThreadPool pool(1);
            std::vector<uint8_t> pixels;
            IvpLoadViewInfo meta{};
            Check(imageloader::RenderView(*rendered, plan, &pool, pixels, meta,
                      no_cancel, no_cancel, render_error) == IVP_STATUS_OK,
                "the render-then-tile view renders");
            const imageloader::SourceStats after_render = rendered->Stats();
            Check(after_render.cache_misses >= 1,
                "rendering admits the block to the cache");

            std::shared_ptr<const imageloader::DecodedTile> tile_after_render;
            bool tile_hit = false;
            uint64_t bytes_read = 0;
            Check(rendered->GetTileTransient(0, 0, 0, IVP_FORMAT_RGBA8, 0,
                      tile_after_render, tile_hit, bytes_read, render_error,
                      no_cancel) == IVP_STATUS_OK,
                "the tile read after a render succeeds");
            const imageloader::SourceStats after_tile = rendered->Stats();
            Check(tile_hit,
                "a tile read after a render hits the cache instead of decoding");
            Check(after_tile.cache_misses == after_render.cache_misses,
                "the tile read after a render decodes nothing");
            Check(after_tile.cache_hits == after_render.cache_hits + 1,
                "the tile read after a render counts as a cache hit");
            Check(tile_after_render != nullptr &&
                    tile_after_render->Owned(),
                "the cached tile handed to the read is owned");
        }
    }
#endif // IMAGELOADER_HAS_D3D12

    if (g_failures == 0)
        std::printf("imageloader decode test: OK\n");
    else
        std::printf("imageloader decode test: %d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
