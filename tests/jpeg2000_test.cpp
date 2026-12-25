// JPEG 2000 container path (design §13.6): the SIZ/COD header and the SOT index
// are the whole of step 1, so this test pins the geometry, the DWT resolution
// level table and the tile-part map on three real codestreams, and pins the
// rejection of malformed headers. It never asks for pixels: tile decoding is a
// later step, and DecodeTile must answer UNSUPPORTED (not crash, not fake data)
// while no JPEG 2000 backend is compiled in.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

#include "backend_select.h"
#include "file_reader.h"
#include "format_jpeg2000.h"
#include "imageloader/loader_contract.h"
#include "source.h"

#ifndef IMAGELOADER_TEST_DATA_DIR
#define IMAGELOADER_TEST_DATA_DIR "tests/data"
#endif

namespace
{
    using namespace imageloader;

    int g_failures = 0;

    void Check(bool condition, const char* what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what);
        std::fflush(stdout);
        ++g_failures;
    }

    void CheckEqual(uint32_t actual, uint32_t expected, const char* what)
    {
        if (actual == expected)
            return;
        std::printf("FAIL %s (got %u, expected %u)\n", what,
            static_cast<unsigned>(actual), static_cast<unsigned>(expected));
        std::fflush(stdout);
        ++g_failures;
    }

    void CheckStatus(IvpStatus status, IvpStatus expected, const char* what,
        const std::string& error)
    {
        if (status == expected)
            return;
        std::printf("FAIL %s (status %u, expected %u, error: %s)\n", what,
            static_cast<unsigned>(status), static_cast<unsigned>(expected),
            error.c_str());
        std::fflush(stdout);
        ++g_failures;
    }

    std::filesystem::path DataDir()
    {
        return std::filesystem::path(IMAGELOADER_TEST_DATA_DIR);
    }

    std::vector<uint8_t> ReadData(const std::filesystem::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return {};
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>());
    }

    std::string TempPath(const char* name)
    {
        return (std::filesystem::temp_directory_path() / name).string();
    }

    void WriteFile(const std::string& path, const std::vector<uint8_t>& bytes)
    {
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    }

    // Offset of the first `pattern` occurrence, or npos.
    size_t FindMarker(const std::vector<uint8_t>& bytes, uint8_t a, uint8_t b,
        size_t from = 0)
    {
        for (size_t i = from; i + 1 < bytes.size(); ++i)
        {
            if (bytes[i] == a && bytes[i + 1] == b)
                return i;
        }
        return std::string::npos;
    }

    void PutU16BEAt(std::vector<uint8_t>& bytes, size_t offset, uint16_t value)
    {
        if (offset + 2 > bytes.size())
            return;
        bytes[offset] = static_cast<uint8_t>(value >> 8);
        bytes[offset + 1] = static_cast<uint8_t>(value & 0xffu);
    }

    void PutU32BEAt(std::vector<uint8_t>& bytes, size_t offset, uint32_t value)
    {
        if (offset + 4 > bytes.size())
            return;
        bytes[offset] = static_cast<uint8_t>(value >> 24);
        bytes[offset + 1] = static_cast<uint8_t>((value >> 16) & 0xffu);
        bytes[offset + 2] = static_cast<uint8_t>((value >> 8) & 0xffu);
        bytes[offset + 3] = static_cast<uint8_t>(value & 0xffu);
    }

    // Offset of a SIZ field, measured from the marker itself: Ff51, Lsiz, payload.
    size_t SizField(const std::vector<uint8_t>& bytes, size_t payload_offset)
    {
        const size_t marker = FindMarker(bytes, 0xff, 0x51);
        if (marker == std::string::npos)
            return std::string::npos;
        return marker + 4 + payload_offset;
    }

    bool ParseBytes(const std::vector<uint8_t>& bytes, Jpeg2000Header& header,
        std::string& error, const char* name)
    {
        const std::string path = TempPath(name);
        WriteFile(path, bytes);
        uint64_t file_size = 0;
        std::unique_ptr<FileReader> reader;
        if (!FileReader::Open(path, file_size, reader, error))
            return false;
        const IvpStatus status = ParseJpeg2000Header(
            std::shared_ptr<FileReader>(std::move(reader)), header, error);
        CheckStatus(status, IVP_STATUS_OK, name, error);
        return status == IVP_STATUS_OK;
    }

    IvpStatus RejectBytes(const std::vector<uint8_t>& bytes, const char* name,
        IvpStatus expected)
    {
        const std::string path = TempPath(name);
        WriteFile(path, bytes);
        uint64_t file_size = 0;
        std::unique_ptr<FileReader> reader;
        std::string error;
        if (!FileReader::Open(path, file_size, reader, error))
        {
            Check(false, "malformed fixture could not be opened");
            return IVP_STATUS_IO_ERROR;
        }
        Jpeg2000Header header;
        const IvpStatus status = ParseJpeg2000Header(
            std::shared_ptr<FileReader>(std::move(reader)), header, error);
        if (status == IVP_STATUS_OK)
        {
            Check(false, name);
            return status;
        }
        Check(!error.empty(), "rejection carries an error message");
        if (expected != IVP_STATUS_OK)
            CheckStatus(status, expected, name, error);
        return status;
    }

    void TestHeaderOfStill()
    {
        const std::vector<uint8_t> bytes = ReadData(DataDir() / "j2k_still.jp2");
        Check(!bytes.empty(), "j2k_still.jp2 is present");
        Jpeg2000Header header;
        std::string error;
        if (!ParseBytes(bytes, header, error, "j2k_still.jp2"))
            return;

        Check(header.boxed, "still: JP2 box container");
        Check(!header.ht, "still: not an HTJ2K codestream");
        CheckEqual(static_cast<uint32_t>(header.codestream_offset), 85,
            "still: codestream starts after the box header");
        CheckEqual(static_cast<uint32_t>(header.rsiz), 0, "still: Rsiz profile 0");
        CheckEqual(header.width, 256, "still: width");
        CheckEqual(header.height, 192, "still: height");
        CheckEqual(header.tile_width, 64, "still: tile width");
        CheckEqual(header.tile_height, 64, "still: tile height");
        CheckEqual(header.tiles_x, 4, "still: tiles across");
        CheckEqual(header.tiles_y, 3, "still: tiles down");
        CheckEqual(header.resolution_count, 7, "still: 6 decomposition levels");
        CheckEqual(header.transform, 1, "still: 5/3 reversible transform");
        CheckEqual(header.progression, 0, "still: LRCP progression");
        CheckEqual(header.maximum_bit_depth, 8, "still: 8 bit");
        CheckEqual(static_cast<uint32_t>(header.components.size()), 3,
            "still: three components");
        if (header.components.size() == 3)
        {
            CheckEqual(header.components[0].bit_depth, 8, "still: comp0 depth");
            CheckEqual(header.components[0].x_subsampling, 1,
                "still: comp0 horizontal sampling");
            CheckEqual(header.components[1].x_subsampling, 2,
                "still: comp1 horizontal sampling");
            CheckEqual(header.components[1].y_subsampling, 2,
                "still: comp1 vertical sampling");
        }
        CheckEqual(static_cast<uint32_t>(header.tile_parts.size()), 12,
            "still: one tile-part per tile");
        if (!header.tile_parts.empty())
        {
            CheckEqual(header.tile_parts[0].tile, 0, "still: first tile is 0");
            uint64_t coded = 0;
            for (const Jpeg2000TilePart& part : header.tile_parts)
                coded += part.size;
            // Main header + tile-parts + EOC must exactly fill the codestream: a
            // one-byte accounting error is a parsing bug, not a fixture quirk.
            Check(coded + (header.tile_parts[0].offset - header.codestream_offset) +
                    2 == header.codestream_size,
                "still: tile-parts tile the whole codestream");
            for (size_t i = 0; i < header.tile_parts.size(); ++i)
            {
                const Jpeg2000TilePart& part = header.tile_parts[i];
                CheckEqual(part.tile, static_cast<uint32_t>(i),
                    "still: tile-parts are in tile order");
                Check(part.offset + part.size <=
                        header.codestream_offset + header.codestream_size,
                    "still: tile-part stays inside the codestream");
                if (i > 0)
                {
                    Check(part.offset == header.tile_parts[i - 1].offset +
                            header.tile_parts[i - 1].size,
                        "still: tile-parts are contiguous");
                }
            }
        }
    }

    void TestRawCodestream()
    {
        const std::vector<uint8_t> bytes = ReadData(DataDir() / "j2k_raw.j2k");
        Check(!bytes.empty(), "j2k_raw.j2k is present");
        Jpeg2000Header header;
        std::string error;
        if (!ParseBytes(bytes, header, error, "j2k_raw.j2k"))
            return;

        Check(!header.boxed, "raw: not boxed");
        CheckEqual(static_cast<uint32_t>(header.codestream_offset), 0,
            "raw: codestream at offset 0");
        CheckEqual(static_cast<uint32_t>(header.codestream_size),
            static_cast<uint32_t>(bytes.size()), "raw: whole file is the codestream");
        CheckEqual(header.width, 256, "raw: width");
        CheckEqual(header.height, 192, "raw: height");
        CheckEqual(header.resolution_count, 7, "raw: resolution levels");
        CheckEqual(static_cast<uint32_t>(header.tile_parts.size()), 12,
            "raw: tile-part count");
    }

    void TestRgb16()
    {
        const std::vector<uint8_t> bytes = ReadData(DataDir() / "j2k_rgb16.jp2");
        Check(!bytes.empty(), "j2k_rgb16.jp2 is present");
        Jpeg2000Header header;
        std::string error;
        if (!ParseBytes(bytes, header, error, "j2k_rgb16.jp2"))
            return;

        Check(header.boxed, "rgb16: JP2 box container");
        CheckEqual(header.width, 128, "rgb16: width");
        CheckEqual(header.height, 96, "rgb16: height");
        CheckEqual(header.tile_width, 32, "rgb16: tile width");
        CheckEqual(header.tiles_x, 4, "rgb16: tiles across");
        CheckEqual(header.tiles_y, 3, "rgb16: tiles down");
        CheckEqual(header.maximum_bit_depth, 16, "rgb16: 16 bit");
        CheckEqual(static_cast<uint32_t>(header.components.size()), 3,
            "rgb16: three components");
        for (const Jpeg2000Component& component : header.components)
        {
            CheckEqual(component.bit_depth, 16, "rgb16: component depth");
            CheckEqual(component.x_subsampling, 1,
                "rgb16: component horizontal sampling");
            CheckEqual(component.y_subsampling, 1,
                "rgb16: component vertical sampling");
        }
        CheckEqual(static_cast<uint32_t>(header.tile_parts.size()), 12,
            "rgb16: tile-part count");
    }

    void TestLevelMapping()
    {
        const std::string path = (DataDir() / "j2k_still.jp2").string();
        uint64_t file_size = 0;
        std::unique_ptr<FileReader> reader;
        std::string error;
        if (!FileReader::Open(path, file_size, reader, error))
        {
            Check(false, "j2k_still.jp2 could not be opened");
            return;
        }
        BackendSet backends;
        std::unique_ptr<FormatAdapter> adapter;
        const IvpStatus status = CreateJpeg2000Adapter(
            std::shared_ptr<FileReader>(std::move(reader)), &backends, adapter,
            error);
        CheckStatus(status, IVP_STATUS_OK, "still: adapter", error);
        if (status != IVP_STATUS_OK || !adapter)
            return;

        CheckEqual(adapter->Container(), IVP_LOAD_CONTAINER_JPEG2000,
            "adapter: container");
        Check(adapter->SourceFlags() & IVP_LOAD_SOURCE_NATIVE_PYRAMID,
            "adapter: reports a native pyramid");
        Check(!adapter->IsSingleBlock(), "adapter: tiled source");
        CheckEqual(adapter->LevelCount(), 7, "adapter: one level per resolution");

        const LevelInfo& full = adapter->Level(0);
        CheckEqual(full.width, 256, "level0: width");
        CheckEqual(full.height, 192, "level0: height");
        CheckEqual(full.tile_width, 64, "level0: tile width");
        CheckEqual(full.tiles_x, 4, "level0: tiles across");
        CheckEqual(full.tiles_y, 3, "level0: tiles down");
        CheckEqual(full.format, IVP_FORMAT_RGBA8, "level0: RGBA8 for 8-bit source");
        CheckEqual(full.compression, IVP_LOAD_CODEC_JPEG2000,
            "level0: J2K codec");
        Check(full.flags & IVP_LOAD_LEVEL_RESOLUTION_LEVELS,
            "level0: level is a DWT resolution level");

        // Each level halves both axes and halves its tile extent with them.
        const uint32_t expected_width[7] = { 256, 128, 64, 32, 16, 8, 4 };
        const uint32_t expected_height[7] = { 192, 96, 48, 24, 12, 6, 3 };
        for (uint32_t level = 0; level < adapter->LevelCount(); ++level)
        {
            const LevelInfo& info = adapter->Level(level);
            CheckEqual(info.width, expected_width[level], "level: width");
            CheckEqual(info.height, expected_height[level], "level: height");
            CheckEqual(info.tile_width, 64u >> level, "level: tile width");
            CheckEqual(info.tiles_x, 4, "level: tiles across");
            CheckEqual(info.tiles_y, 3, "level: tiles down");
        }

        // Tile locations resolve to the codestream spans of step 1, and the
        // index rejects coordinates outside the grid instead of clamping.
        TileLocation location;
        Check(adapter->EnsureTileIndex(0, error), "adapter: tile index is available");
        Check(adapter->GetTileLocation(0, 0, 0, 0, location, error),
            "adapter: tile (0,0) location");
        Check(location.size > 14, "adapter: tile (0,0) has a payload");
        Check(adapter->GetTileLocation(0, 0, 3, 2, location, error),
            "adapter: last tile location");
        Check(!adapter->GetTileLocation(0, 0, 4, 0, location, error),
            "adapter: tile beyond the grid is rejected");

        // Step 1 ships no pixel path: the answer must be a clean UNSUPPORTED.
        if (!backends.CanDecodePixels(IVP_LOAD_CODEC_JPEG2000))
        {
            DecodedTile tile;
            const IvpStatus decode = adapter->DecodeTile(0, 0, 0,
                IVP_FORMAT_RGBA8, kDefaultMaxTilePixels, tile, error);
            CheckStatus(decode, IVP_STATUS_UNSUPPORTED, "adapter: decode without backend",
                error);
            Check(!error.empty(), "adapter: decode failure carries a message");
            Check(tile.pixels.empty(), "adapter: no pixels fabricated");
        }
    }

    bool OpenAdapter(const char* name, BackendSet& backends,
        std::unique_ptr<FormatAdapter>& adapter, std::string& error)
    {
        const std::string path = (DataDir() / name).string();
        uint64_t file_size = 0;
        std::unique_ptr<FileReader> reader;
        if (!FileReader::Open(path, file_size, reader, error))
            return false;
        const IvpStatus status = CreateJpeg2000Adapter(
            std::shared_ptr<FileReader>(std::move(reader)), &backends, adapter,
            error);
        return status == IVP_STATUS_OK;
    }

    uint16_t Be16At(const std::vector<uint8_t>& bytes, size_t offset)
    {
        return static_cast<uint16_t>((bytes[offset] << 8) | bytes[offset + 1]);
    }

    // The 16-bit fixture is 4:4:4 with the reversible 5/3 transform, so a correct
    // decoder reproduces ffmpeg's decode of the same codestream: this is the only
    // test that can catch a tile placed one pixel off or a channel swapped.
    void TestDecode16Bit()
    {
        BackendSet backends;
        std::unique_ptr<FormatAdapter> adapter;
        std::string error;
        if (!OpenAdapter("j2k_rgb16.jp2", backends, adapter, error))
        {
            CheckStatus(IVP_STATUS_PLUGIN_ERROR, IVP_STATUS_OK,
                "rgb16: adapter for decoding", error);
            return;
        }
        if (!backends.CanDecodePixels(IVP_LOAD_CODEC_JPEG2000))
        {
            std::printf("skip rgb16 decode: no JPEG 2000 backend in this build\n");
            return;
        }
        const std::vector<uint8_t> reference =
            ReadData(DataDir() / "j2k_rgb16_rgb48.raw");
        Check(reference.size() == 128ull * 96ull * 3ull * 2ull,
            "rgb16: reference raw is present");
        if (reference.size() != 128ull * 96ull * 3ull * 2ull)
            return;

        // The decoded tile is asked for RGBA16: the cache holds one format per
        // source, so this is what the viewport path requests too.
        const LevelInfo& info = adapter->Level(0);
        CheckEqual(info.format, IVP_FORMAT_RGBA16, "rgb16: level0 is 16 bit");
        std::vector<uint16_t> image(
            static_cast<size_t>(info.width) * info.height * 3, 0);
        for (uint32_t ty = 0; ty < info.tiles_y; ++ty)
        {
            for (uint32_t tx = 0; tx < info.tiles_x; ++tx)
            {
                DecodedTile tile;
                const IvpStatus status = adapter->DecodeTile(0, tx, ty,
                    IVP_FORMAT_RGBA16, kDefaultMaxTilePixels, tile, error);
                CheckStatus(status, IVP_STATUS_OK, "rgb16: tile decodes", error);
                if (status != IVP_STATUS_OK)
                    return;
                CheckEqual(tile.width, info.tile_width, "rgb16: tile width");
                CheckEqual(tile.height, info.tile_height, "rgb16: tile height");
                CheckEqual(tile.format, IVP_FORMAT_RGBA16, "rgb16: tile format");
                for (uint32_t y = 0; y < tile.height; ++y)
                {
                    const uint16_t* row = reinterpret_cast<const uint16_t*>(
                        tile.pixels.data() + static_cast<size_t>(y) * tile.stride);
                    for (uint32_t x = 0; x < tile.width; ++x)
                    {
                        const uint32_t dx = tx * info.tile_width + x;
                        const uint32_t dy = ty * info.tile_height + y;
                        uint16_t* dst = &image[
                            (static_cast<size_t>(dy) * info.width + dx) * 3];
                        dst[0] = row[x * 4 + 0];
                        dst[1] = row[x * 4 + 1];
                        dst[2] = row[x * 4 + 2];
                    }
                }
            }
        }

        uint32_t max_difference = 0;
        uint64_t total_difference = 0;
        size_t samples = 0;
        for (uint32_t y = 0; y < info.height; ++y)
        {
            for (uint32_t x = 0; x < info.width; ++x)
            {
                const size_t base =
                    (static_cast<size_t>(y) * info.width + x) * 3;
                for (uint32_t channel = 0; channel < 3; ++channel)
                {
                    const uint16_t want =
                        Be16At(reference, base * 2 + channel * 2);
                    const uint16_t got = image[base + channel];
                    const uint32_t difference = want > got
                        ? static_cast<uint32_t>(want - got)
                        : static_cast<uint32_t>(got - want);
                    max_difference = std::max(max_difference, difference);
                    total_difference += difference;
                    ++samples;
                }
            }
        }
        if (max_difference > 2)
        {
            std::printf(
                "rgb16: decode differs from the reference (max %u, mean %.3f)\n",
                max_difference,
                static_cast<double>(total_difference) /
                    static_cast<double>(samples == 0 ? 1 : samples));
        }
        Check(max_difference <= 2,
            "rgb16: decode matches the reference within 2 LSB");
    }

    // Coarse levels must decode straight from the reduced-resolution data: the
    // tile comes back at the level's own size, and repeating a decode is stable
    // (the cache relies on that).
    void TestDecodeLevels()
    {
        BackendSet backends;
        std::unique_ptr<FormatAdapter> adapter;
        std::string error;
        if (!OpenAdapter("j2k_still.jp2", backends, adapter, error))
        {
            CheckStatus(IVP_STATUS_PLUGIN_ERROR, IVP_STATUS_OK,
                "levels: adapter", error);
            return;
        }
        if (!backends.CanDecodePixels(IVP_LOAD_CODEC_JPEG2000))
        {
            std::printf("skip level decode: no JPEG 2000 backend in this build\n");
            return;
        }

        const LevelInfo& finest = adapter->Level(0);
        DecodedTile full;
        CheckStatus(adapter->DecodeTile(0, 0, 0, IVP_FORMAT_RGBA8,
                        kDefaultMaxTilePixels, full, error),
            IVP_STATUS_OK, "levels: level0 tile decodes", error);
        CheckEqual(full.width, finest.tile_width, "levels: level0 tile width");
        CheckEqual(full.height, finest.tile_height, "levels: level0 tile height");
        Check(full.pixels.size() >=
                static_cast<size_t>(full.stride) * full.height,
            "levels: level0 tile has a full payload");

        DecodedTile repeat;
        CheckStatus(adapter->DecodeTile(0, 0, 0, IVP_FORMAT_RGBA8,
                        kDefaultMaxTilePixels, repeat, error),
            IVP_STATUS_OK, "levels: level0 tile decodes again", error);
        Check(repeat.pixels == full.pixels, "levels: repeated decode is identical");

        const LevelInfo& coarse = adapter->Level(3);
        DecodedTile reduced;
        CheckStatus(adapter->DecodeTile(3, 1, 1, IVP_FORMAT_RGBA8,
                        kDefaultMaxTilePixels, reduced, error),
            IVP_STATUS_OK, "levels: level3 tile decodes", error);
        CheckEqual(reduced.width, coarse.tile_width, "levels: level3 tile width");
        CheckEqual(reduced.height, coarse.tile_height, "levels: level3 tile height");
        Check(reduced.source_bytes < full.source_bytes,
            "levels: a coarse tile reads less data than a full one");

        // The coarsest level is a handful of pixels; each tile shrinks to a single
        // sample there (64 >> 6), so it must still decode rather than be stubbed.
        const LevelInfo& coarsest = adapter->Level(6);
        CheckEqual(coarsest.width, 4, "levels: coarsest width");
        CheckEqual(coarsest.height, 3, "levels: coarsest height");
        CheckEqual(coarsest.tile_width, 1, "levels: coarsest tile width");
        CheckEqual(coarsest.tiles_x, 4, "levels: coarsest tile columns");
        DecodedTile tiny;
        CheckStatus(adapter->DecodeTile(6, 0, 0, IVP_FORMAT_RGBA8,
                        kDefaultMaxTilePixels, tiny, error),
            IVP_STATUS_OK, "levels: coarsest tile decodes", error);
        CheckEqual(tiny.width, 1, "levels: coarsest tile pixel width");
        CheckEqual(tiny.height, 1, "levels: coarsest tile pixel height");
    }

    // HTJ2K pins a different contract: OpenJPH cannot select a tile, so the adapter
    // decodes the whole reduced level once and crops each tile out of it. The
    // crop offsets, the level reuse and the budget refusal are what this test
    // checks, against the 8-bit source the fixture was compressed from.
    void TestHtJ2k()
    {
        const std::vector<uint8_t> bytes = ReadData(DataDir() / "j2k_ht.jph");
        Check(!bytes.empty(), "j2k_ht.jph is present");
        Jpeg2000Header header;
        std::string error;
        if (!ParseBytes(bytes, header, error, "j2k_ht.jph"))
            return;
        Check(!header.boxed, "ht: bare codestream fixture");
        Check(header.ht, "ht: Rsiz reports Part 15");
        CheckEqual(header.width, 256, "ht: width");
        CheckEqual(header.height, 192, "ht: height");
        CheckEqual(header.tiles_x, 4, "ht: tiles across");
        CheckEqual(header.tiles_y, 3, "ht: tiles down");

        BackendSet backends;
        std::unique_ptr<FormatAdapter> adapter;
        if (!OpenAdapter("j2k_ht.jph", backends, adapter, error))
        {
            CheckStatus(IVP_STATUS_PLUGIN_ERROR, IVP_STATUS_OK, "ht: adapter",
                error);
            return;
        }
        Check(std::strcmp(adapter->FormatName(), "HTJ2K") == 0,
            "ht: adapter reports the HTJ2K format");
        CheckEqual(adapter->Level(0).compression, IVP_LOAD_CODEC_HTJ2K,
            "ht: level codec is HTJ2K");
        CheckEqual(adapter->LevelCount(), 7, "ht: one level per resolution");

        if (!backends.CanDecodePixels(IVP_LOAD_CODEC_HTJ2K))
        {
            DecodedTile tile;
            const IvpStatus status = adapter->DecodeTile(0, 0, 0,
                IVP_FORMAT_RGBA16, kDefaultMaxTilePixels, tile, error);
            CheckStatus(status, IVP_STATUS_UNSUPPORTED,
                "ht: decode without an OpenJPH backend", error);
            Check(tile.pixels.empty(), "ht: no pixels fabricated");
            return;
        }

        const std::vector<uint8_t> reference = ReadData(DataDir() /
            "j2k_ht_rgb8.raw");
        Check(reference.size() == 256ull * 192ull * 3ull,
            "ht: reference raw is present");
        if (reference.size() != 256ull * 192ull * 3ull)
            return;

        // The source was compressed with the reversible transform, so a correct
        // decoder reproduces the original samples exactly on the 16-bit grid.
        const LevelInfo& info = adapter->Level(0);
        std::vector<uint16_t> image(
            static_cast<size_t>(info.width) * info.height * 3, 0);
        for (uint32_t ty = 0; ty < info.tiles_y; ++ty)
        {
            for (uint32_t tx = 0; tx < info.tiles_x; ++tx)
            {
                DecodedTile tile;
                const IvpStatus status = adapter->DecodeTile(0, tx, ty,
                    IVP_FORMAT_RGBA16, kDefaultMaxTilePixels, tile, error);
                CheckStatus(status, IVP_STATUS_OK, "ht: tile decodes", error);
                if (status != IVP_STATUS_OK)
                    return;
                CheckEqual(tile.width, info.tile_width, "ht: tile width");
                CheckEqual(tile.height, info.tile_height, "ht: tile height");
                for (uint32_t y = 0; y < tile.height; ++y)
                {
                    const uint16_t* row = reinterpret_cast<const uint16_t*>(
                        tile.pixels.data() + static_cast<size_t>(y) * tile.stride);
                    for (uint32_t x = 0; x < tile.width; ++x)
                    {
                        const uint32_t dx = tx * info.tile_width + x;
                        const uint32_t dy = ty * info.tile_height + y;
                        uint16_t* dst = &image[
                            (static_cast<size_t>(dy) * info.width + dx) * 3];
                        dst[0] = row[x * 4 + 0];
                        dst[1] = row[x * 4 + 1];
                        dst[2] = row[x * 4 + 2];
                    }
                }
            }
        }

        uint32_t max_difference = 0;
        for (uint32_t y = 0; y < info.height; ++y)
        {
            for (uint32_t x = 0; x < info.width; ++x)
            {
                const size_t base =
                    (static_cast<size_t>(y) * info.width + x) * 3;
                for (uint32_t channel = 0; channel < 3; ++channel)
                {
                    // 8-bit sample to the 16-bit grid the backend writes.
                    const uint16_t want = static_cast<uint16_t>(
                        reference[base + channel] * 257u);
                    const uint16_t got = image[base + channel];
                    const uint32_t difference = want > got
                        ? static_cast<uint32_t>(want - got)
                        : static_cast<uint32_t>(got - want);
                    max_difference = std::max(max_difference, difference);
                }
            }
        }
        if (max_difference != 0)
            std::printf("ht: decode differs from the source by %u\n",
                max_difference);
        CheckEqual(max_difference, 0,
            "ht: reversible decode reproduces the source");

        // A coarser level reuses the cached level image only while it is the same
        // level; a new level replaces it and still crops correctly.
        const LevelInfo& coarse = adapter->Level(2);
        DecodedTile reduced;
        CheckStatus(adapter->DecodeTile(2, 1, 2, IVP_FORMAT_RGBA16,
                        kDefaultMaxTilePixels, reduced, error),
            IVP_STATUS_OK, "ht: level2 tile decodes", error);
        CheckEqual(reduced.width, coarse.tile_width, "ht: level2 tile width");
        CheckEqual(reduced.height, coarse.tile_height, "ht: level2 tile height");

        // The level image is the whole level, so a budget that fits the tile but
        // not the level must be refused instead of silently decoded.
        const uint64_t tile_only =
            static_cast<uint64_t>(info.tile_width) * info.tile_height;
        DecodedTile refused;
        const IvpStatus budget = adapter->DecodeTile(0, 0, 0, IVP_FORMAT_RGBA16,
            tile_only, refused, error);
        CheckStatus(budget, IVP_STATUS_OUT_OF_MEMORY,
            "ht: level cannot be decoded inside a tile-sized budget", error);
        Check(!error.empty(), "ht: budget refusal carries a message");
    }

    // WSI-style TIFF (Aperio 33005 / TIFF 34712): each tile is a complete JP2 file,
    // so the adapter has to find the codestream inside the payload before the
    // backend is asked for pixels. 33003 is the sYCC variant and must be refused
    // until colour handling exists, not decoded as if it were RGB.
    void TestTiffEmbeddedJ2k()
    {
        const std::vector<uint8_t> reference = ReadData(DataDir() /
            "tiff_j2k_rgb8.raw");
        Check(reference.size() == 256ull * 192ull * 3ull,
            "tiff j2k: reference raw is present");
        if (reference.size() != 256ull * 192ull * 3ull)
            return;

        const std::string path = (DataDir() / "tiff_j2k.tif").string();
        std::shared_ptr<Source> source;
        std::string error;
        const IvpStatus opened =
            Source::Open(path, kDefaultCacheBytes, source, error);
        CheckStatus(opened, IVP_STATUS_OK, "tiff j2k: source opens", error);
        if (opened != IVP_STATUS_OK || !source)
            return;
        CheckEqual(source->Container(), IVP_LOAD_CONTAINER_TIFF,
            "tiff j2k: container is TIFF");
        CheckEqual(source->Level(0).compression, IVP_LOAD_CODEC_JPEG2000,
            "tiff j2k: level codec is JPEG 2000");
        CheckEqual(source->Level(0).format, IVP_FORMAT_RGB8,
            "tiff j2k: level format is RGB8");
        CheckEqual(source->Level(0).tile_width, 64, "tiff j2k: tile width");

        BackendSet available;
        if (!available.CanDecodePixels(IVP_LOAD_CODEC_JPEG2000))
        {
            const std::function<bool()> never;
            std::shared_ptr<const DecodedTile> tile;
            bool cache_hit = false;
            uint64_t bytes_read = 0;
            const IvpStatus status = source->GetTile(0, 0, 0, IVP_FORMAT_RGBA8,
                kDefaultMaxTilePixels, true, tile, cache_hit, bytes_read, error,
                never);
            CheckStatus(status, IVP_STATUS_UNSUPPORTED,
                "tiff j2k: decode without a JPEG 2000 backend", error);
            return;
        }

        const std::function<bool()> never;
        std::vector<uint16_t> image(
            static_cast<size_t>(256) * 192 * 3, 0);
        for (uint32_t ty = 0; ty < 3; ++ty)
        {
            for (uint32_t tx = 0; tx < 4; ++tx)
            {
                std::shared_ptr<const DecodedTile> tile;
                bool cache_hit = false;
                uint64_t bytes_read = 0;
                const IvpStatus status = source->GetTile(0, tx, ty,
                    IVP_FORMAT_RGBA16, kDefaultMaxTilePixels, true, tile,
                    cache_hit, bytes_read, error, never);
                CheckStatus(status, IVP_STATUS_OK, "tiff j2k: tile decodes",
                    error);
                if (status != IVP_STATUS_OK)
                    return;
                CheckEqual(tile->width, 64, "tiff j2k: tile pixel width");
                CheckEqual(tile->height, 64, "tiff j2k: tile pixel height");
                for (uint32_t y = 0; y < tile->height; ++y)
                {
                    const uint16_t* row = reinterpret_cast<const uint16_t*>(
                        tile->pixels.data() + static_cast<size_t>(y) * tile->stride);
                    for (uint32_t x = 0; x < tile->width; ++x)
                    {
                        const uint32_t dx = tx * 64 + x;
                        const uint32_t dy = ty * 64 + y;
                        uint16_t* dst = &image[
                            (static_cast<size_t>(dy) * 256 + dx) * 3];
                        dst[0] = row[x * 4 + 0];
                        dst[1] = row[x * 4 + 1];
                        dst[2] = row[x * 4 + 2];
                    }
                }
            }
        }

        uint32_t max_difference = 0;
        for (uint32_t y = 0; y < 192; ++y)
        {
            for (uint32_t x = 0; x < 256; ++x)
            {
                const size_t base = (static_cast<size_t>(y) * 256 + x) * 3;
                for (uint32_t channel = 0; channel < 3; ++channel)
                {
                    const uint16_t want = static_cast<uint16_t>(
                        reference[base + channel] * 257u);
                    const uint16_t got = image[base + channel];
                    const uint32_t difference = want > got
                        ? static_cast<uint32_t>(want - got)
                        : static_cast<uint32_t>(got - want);
                    max_difference = std::max(max_difference, difference);
                }
            }
        }
        if (max_difference != 0)
            std::printf("tiff j2k: decode differs from the source by %u\n",
                max_difference);
        CheckEqual(max_difference, 0,
            "tiff j2k: reversible tiles reproduce the source");

        // 33003 stores sYCC; decoding it as RGB would silently shift colours.
        const std::string ycbcr = (DataDir() / "tiff_j2k_ycbcr.tif").string();
        std::shared_ptr<Source> ycbcr_source;
        error.clear();
        const IvpStatus ycbcr_open =
            Source::Open(ycbcr, kDefaultCacheBytes, ycbcr_source, error);
        CheckStatus(ycbcr_open, IVP_STATUS_OK, "tiff ycbcr: source opens",
            error);
        if (ycbcr_open == IVP_STATUS_OK && ycbcr_source)
        {
            std::shared_ptr<const DecodedTile> tile;
            bool cache_hit = false;
            uint64_t bytes_read = 0;
            const IvpStatus status = ycbcr_source->GetTile(0, 0, 0,
                IVP_FORMAT_RGBA8, kDefaultMaxTilePixels, true, tile, cache_hit,
                bytes_read, error, never);
            CheckStatus(status, IVP_STATUS_UNSUPPORTED,
                "tiff ycbcr: 33003 is refused until sYCC exists", error);
            Check(!error.empty(), "tiff ycbcr: refusal carries a message");
        }
    }

    void TestSourceOpen()
    {
        const std::string path = (DataDir() / "j2k_raw.j2k").string();
        std::shared_ptr<Source> source;
        std::string error;
        const IvpStatus status =
            Source::Open(path, kDefaultCacheBytes, source, error);
        CheckStatus(status, IVP_STATUS_OK, "source: open raw codestream", error);
        if (status != IVP_STATUS_OK || !source)
            return;
        CheckEqual(source->Container(), IVP_LOAD_CONTAINER_JPEG2000,
            "source: container is JPEG 2000");
        CheckEqual(source->LevelCount(), 7, "source: resolution level count");
    }

    void TestRejections()
    {
        const std::vector<uint8_t> still = ReadData(DataDir() / "j2k_still.jp2");
        if (still.empty())
        {
            Check(false, "rejection fixtures need j2k_still.jp2");
            return;
        }

        {
            std::vector<uint8_t> bytes = still;
            const size_t field = SizField(bytes, 34);
            Check(field != std::string::npos, "reject: SIZ marker found");
            PutU16BEAt(bytes, field, 0);
            RejectBytes(bytes, "j2k_bad_components.jp2", IVP_STATUS_PLUGIN_ERROR);
        }
        {
            std::vector<uint8_t> bytes = still;
            const size_t field = SizField(bytes, 18);
            Check(field != std::string::npos, "reject: SIZ marker found");
            PutU32BEAt(bytes, field, 0);
            RejectBytes(bytes, "j2k_zero_tile.jp2", IVP_STATUS_PLUGIN_ERROR);
        }
        {
            std::vector<uint8_t> bytes = still;
            const size_t field = SizField(bytes, 2);
            Check(field != std::string::npos, "reject: SIZ marker found");
            PutU32BEAt(bytes, field, 1u << 30);
            RejectBytes(bytes, "j2k_huge_image.jp2", IVP_STATUS_PLUGIN_ERROR);
        }
        {
            // Tile index beyond the declared grid must be refused, not wrapped.
            std::vector<uint8_t> bytes = still;
            const size_t sot = FindMarker(bytes, 0xff, 0x90);
            Check(sot != std::string::npos, "reject: SOT marker found");
            PutU16BEAt(bytes, sot + 4, 0x00ff);
            RejectBytes(bytes, "j2k_bad_tile_index.jp2", IVP_STATUS_PLUGIN_ERROR);
        }
        {
            // A tile-part whose Psot runs past the codestream must be refused.
            std::vector<uint8_t> bytes = still;
            const size_t sot = FindMarker(bytes, 0xff, 0x90);
            Check(sot != std::string::npos, "reject: SOT marker found");
            PutU32BEAt(bytes, sot + 6, 0x7fffffffu);
            RejectBytes(bytes, "j2k_bad_psot.jp2", IVP_STATUS_PLUGIN_ERROR);
        }
        {
            const std::vector<uint8_t> garbage = { 0x00, 0x00, 0x00, 0x0c, 'j',
                'P', ' ', ' ', 0x0d, 0x0a, 0x87, 0x0a, 0x00, 0x00 };
            RejectBytes(garbage, "j2k_no_codestream.jp2", IVP_STATUS_UNSUPPORTED);
        }
        {
            const std::vector<uint8_t> not_j2k = { 0x89, 'P', 'N', 'G', 0x0d,
                0x0a, 0x1a, 0x0a, 0, 0, 0, 0x0d };
            RejectBytes(not_j2k, "j2k_not_a_codestream.bin", IVP_STATUS_UNSUPPORTED);
        }
    }
} // namespace

int main()
{
    TestHeaderOfStill();
    TestRawCodestream();
    TestRgb16();
    TestLevelMapping();
    TestDecode16Bit();
    TestDecodeLevels();
    TestHtJ2k();
    TestTiffEmbeddedJ2k();
    TestSourceOpen();
    TestRejections();

    if (g_failures != 0)
    {
        std::printf("imageloader jpeg2000 test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("imageloader jpeg2000 test: OK\n");
    return 0;
}
