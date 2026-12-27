// DICOM WSI adapter: Part 10 element parsing, frame-to-tile mapping for
// TILED_FULL and TILED_SPARSE, uncompressed frames, and encapsulated JPEG 2000 /
// HTJ2K frames routed through the existing decode backends.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "imageloader/loader_contract.h"
#include "loader_session.h"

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

    void CheckEqual(uint64_t actual, uint64_t expected, const char* what)
    {
        if (actual == expected)
            return;
        std::printf("FAIL %s: got %llu, expected %llu\n", what,
            static_cast<unsigned long long>(actual),
            static_cast<unsigned long long>(expected));
        std::fflush(stdout);
        ++g_failures;
    }

    void Put16(std::vector<uint8_t>& out, uint32_t v)
    {
        out.push_back(static_cast<uint8_t>(v & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
    }

    void Put32(std::vector<uint8_t>& out, uint32_t v)
    {
        out.push_back(static_cast<uint8_t>(v & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
    }

    // Character strings are padded to an even length before the length field is
    // written, which is what lets the parser treat the declared length as the
    // whole value.
    std::vector<uint8_t> Text(const std::string& text, char pad)
    {
        std::vector<uint8_t> value(text.begin(), text.end());
        if (value.size() % 2 != 0)
            value.push_back(static_cast<uint8_t>(pad));
        return value;
    }

    std::vector<uint8_t> U16Value(uint32_t v)
    {
        std::vector<uint8_t> value;
        Put16(value, v);
        return value;
    }

    std::vector<uint8_t> U32Value(uint32_t v)
    {
        std::vector<uint8_t> value;
        Put32(value, v);
        return value;
    }

    void AppendShortElement(std::vector<uint8_t>& out, uint16_t group,
        uint16_t element, const char* vr, const std::vector<uint8_t>& value)
    {
        Put16(out, group);
        Put16(out, element);
        out.push_back(static_cast<uint8_t>(vr[0]));
        out.push_back(static_cast<uint8_t>(vr[1]));
        Put16(out, static_cast<uint32_t>(value.size()));
        out.insert(out.end(), value.begin(), value.end());
    }

    void BeginLongElement(std::vector<uint8_t>& out, uint16_t group,
        uint16_t element, const char* vr, uint32_t length)
    {
        Put16(out, group);
        Put16(out, element);
        out.push_back(static_cast<uint8_t>(vr[0]));
        out.push_back(static_cast<uint8_t>(vr[1]));
        out.push_back(0);
        out.push_back(0);
        Put32(out, length);
    }

    void AppendItem(std::vector<uint8_t>& out, const std::vector<uint8_t>& body)
    {
        Put16(out, 0xfffe);
        Put16(out, 0xe000);
        Put32(out, static_cast<uint32_t>(body.size()));
        out.insert(out.end(), body.begin(), body.end());
    }

    void AppendSequenceEnd(std::vector<uint8_t>& out)
    {
        Put16(out, 0xfffe);
        Put16(out, 0xe0dd);
        Put32(out, 0);
    }

    // Part 10 wrapper: preamble, DICM, the file meta group with the transfer
    // syntax, then the dataset.
    std::vector<uint8_t> MakePart10(const std::string& transfer_uid,
        const std::vector<uint8_t>& dataset)
    {
        std::vector<uint8_t> meta;
        AppendShortElement(meta, 0x0002, 0x0010, "UI",
            Text(transfer_uid, '\0'));
        std::vector<uint8_t> file(128, 0);
        file.push_back('D');
        file.push_back('I');
        file.push_back('C');
        file.push_back('M');
        AppendShortElement(file, 0x0002, 0x0000, "UL", U32Value(
            static_cast<uint32_t>(meta.size())));
        file.insert(file.end(), meta.begin(), meta.end());
        file.insert(file.end(), dataset.begin(), dataset.end());
        return file;
    }

    // Pixels of an uncompressed fixture tile, so a decoded tile can be compared
    // against the formula it was generated from instead of a stored blob.
    uint8_t TilePixel(uint32_t tx, uint32_t ty, uint32_t x, uint32_t y,
        uint32_t channel)
    {
        const uint32_t seed = tx * 40u + ty * 23u + x * 3u + y * 5u;
        if (channel == 0)
            return static_cast<uint8_t>((seed + 7u) & 0xffu);
        if (channel == 1)
            return static_cast<uint8_t>((seed * 3u + 11u) & 0xffu);
        return static_cast<uint8_t>((seed * 5u + 19u) & 0xffu);
    }

    struct SlideSpec
    {
        uint32_t rows = 64;
        uint32_t columns = 64;
        uint32_t total_columns = 128;
        uint32_t total_rows = 192;
        uint32_t frames = 6;
        uint32_t samples = 3;
        uint32_t bits = 8;
        std::string photometric = "RGB";
        std::string transfer_uid = "1.2.840.10008.1.2.1";
        std::string organization = "TILED_FULL";
        // TILED_SPARSE only: (column, row) of each frame, in frame order.
        std::vector<std::pair<uint32_t, uint32_t>> positions;
        // Encapsulated only: one codestream per frame.
        std::vector<std::vector<uint8_t>> fragments;
    };

    void AppendPixelModule(std::vector<uint8_t>& out, const SlideSpec& spec)
    {
        AppendShortElement(out, 0x0028, 0x0002, "US", U16Value(spec.samples));
        AppendShortElement(out, 0x0028, 0x0004, "CS",
            Text(spec.photometric, ' '));
        AppendShortElement(out, 0x0028, 0x0006, "US", U16Value(0));
        AppendShortElement(out, 0x0028, 0x0008, "IS",
            Text(std::to_string(spec.frames), ' '));
        AppendShortElement(out, 0x0028, 0x0010, "US", U16Value(spec.rows));
        AppendShortElement(out, 0x0028, 0x0011, "US", U16Value(spec.columns));
        AppendShortElement(out, 0x0028, 0x0100, "US", U16Value(spec.bits));
        AppendShortElement(out, 0x0028, 0x0101, "US", U16Value(spec.bits));
        AppendShortElement(out, 0x0028, 0x0103, "US", U16Value(0));
        AppendShortElement(out, 0x0048, 0x0006, "UL",
            U32Value(spec.total_columns));
        AppendShortElement(out, 0x0048, 0x0007, "UL", U32Value(spec.total_rows));
        AppendShortElement(out, 0x0020, 0x9311, "CS",
            Text(spec.organization, ' '));
    }

    // Per-Frame Functional Groups Sequence with Plane Position (Slide) nested one
    // level deeper, which is how a real TILED_SPARSE writer lays it out.
    void AppendFramePositions(std::vector<uint8_t>& out, const SlideSpec& spec)
    {
        std::vector<uint8_t> items;
        for (const std::pair<uint32_t, uint32_t>& position : spec.positions)
        {
            std::vector<uint8_t> slide_item;
            AppendShortElement(slide_item, 0x0048, 0x021e, "UL",
                U32Value(position.first));
            AppendShortElement(slide_item, 0x0048, 0x021f, "UL",
                U32Value(position.second));

            std::vector<uint8_t> slide_sequence;
            AppendItem(slide_sequence, slide_item);
            AppendSequenceEnd(slide_sequence);

            std::vector<uint8_t> frame_item;
            BeginLongElement(frame_item, 0x0048, 0x021a, "SQ", 0xffffffffu);
            frame_item.insert(frame_item.end(), slide_sequence.begin(),
                slide_sequence.end());
            AppendItem(items, frame_item);
        }
        BeginLongElement(out, 0x5200, 0x9230, "SQ", 0xffffffffu);
        out.insert(out.end(), items.begin(), items.end());
        AppendSequenceEnd(out);
    }

    // Pixel Data is a long-VR element and routinely past the 16-bit length limit,
    // so it is always written in the 12-byte explicit-VR form.
    void AppendPixelData(std::vector<uint8_t>& out, const char* vr,
        const std::vector<uint8_t>& value)
    {
        BeginLongElement(out, 0x7fe0, 0x0010, vr,
            static_cast<uint32_t>(value.size()));
        out.insert(out.end(), value.begin(), value.end());
    }

    std::vector<uint8_t> MakeUncompressedSlide(const SlideSpec& spec)
    {
        std::vector<uint8_t> dataset;
        AppendPixelModule(dataset, spec);
        if (!spec.positions.empty())
            AppendFramePositions(dataset, spec);

        std::vector<uint8_t> pixels;
        const uint32_t bytes_per_sample = spec.bits / 8u;
        for (uint32_t frame = 0; frame < spec.frames; ++frame)
        {
            uint32_t tx = frame % (spec.total_columns / spec.columns);
            uint32_t ty = frame / (spec.total_columns / spec.columns);
            if (!spec.positions.empty())
            {
                tx = spec.positions[frame].first / spec.columns;
                ty = spec.positions[frame].second / spec.rows;
            }
            for (uint32_t y = 0; y < spec.rows; ++y)
            {
                for (uint32_t x = 0; x < spec.columns; ++x)
                {
                    for (uint32_t c = 0; c < spec.samples; ++c)
                    {
                        const uint8_t v = TilePixel(tx, ty, x, y, c);
                        if (bytes_per_sample == 1)
                        {
                            pixels.push_back(v);
                        }
                        else
                        {
                            Put16(pixels, static_cast<uint32_t>(v) * 257u);
                        }
                    }
                }
            }
        }
        AppendPixelData(dataset, spec.bits == 8 ? "OB" : "OW", pixels);
        return MakePart10(spec.transfer_uid, dataset);
    }

    std::vector<uint8_t> MakeEncapsulatedSlide(const SlideSpec& spec)
    {
        std::vector<uint8_t> dataset;
        AppendPixelModule(dataset, spec);

        BeginLongElement(dataset, 0x7fe0, 0x0010, "OB", 0xffffffffu);
        AppendItem(dataset, std::vector<uint8_t>()); // empty Basic Offset Table
        for (const std::vector<uint8_t>& fragment : spec.fragments)
        {
            std::vector<uint8_t> body = fragment;
            if (body.size() % 2 != 0)
                body.push_back(0);
            AppendItem(dataset, body);
        }
        AppendSequenceEnd(dataset);
        return MakePart10(spec.transfer_uid, dataset);
    }

    std::vector<uint8_t> ReadData(const std::filesystem::path& path)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f)
            return {};
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(f),
            std::istreambuf_iterator<char>());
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

    struct ProbeResult
    {
        IvpLoadSourceDesc desc{};
        std::vector<IvpLoadLevelDesc> levels;
    };

    bool DoProbe(imageloader::Session& session, const std::string& path,
        const std::vector<uint8_t>& file, ProbeResult& result)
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
        std::vector<uint8_t> out(4096);
        buffers[1].desc.struct_size = sizeof(IvpBufferDesc);
        buffers[1].desc.role = IVP_ROLE_OUTPUT;
        buffers[1].desc.size = out.size();
        buffers[1].data = out.data();
        IvpInvokeRequest req{};
        req.struct_size = sizeof(req);
        req.opcode = IVP_LOAD_PROBE;
        req.config.kind = IVP_LOAD_CONFIG_PROBE;
        req.buffer_count = 2;
        req.buffers = buffers;
        IvpInvokeResponse resp{};
        resp.struct_size = sizeof(resp);
        resp.buffer_count = 2;
        resp.buffers = buffers;
        if (session.Dispatch(req, resp) != IVP_STATUS_OK)
        {
            std::fprintf(stderr, "probe failed: %s\n", resp.error_text);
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

    IvpStatus OpenFile(imageloader::Session& session, const std::string& path,
        const std::vector<uint8_t>& file, IvpLoadInstanceDesc& instance,
        std::string& error)
    {
        {
            std::ofstream f(path, std::ios::binary);
            f.write(reinterpret_cast<const char*>(file.data()),
                static_cast<std::streamsize>(file.size()));
        }
        std::vector<uint8_t> path_bytes(path.begin(), path.end());
        IvpBuffer buffers[2] = {};
        buffers[0].desc.struct_size = sizeof(IvpBufferDesc);
        buffers[0].desc.role = IVP_ROLE_INPUT;
        buffers[0].desc.size = path_bytes.size();
        buffers[0].data = path_bytes.data();
        buffers[1].desc.struct_size = sizeof(IvpBufferDesc);
        buffers[1].desc.role = IVP_ROLE_OUTPUT;
        buffers[1].desc.size = sizeof(instance);
        buffers[1].data = &instance;
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_OPEN;
        IvpInvokeResponse resp{};
        const IvpStatus status = Call(session, IVP_LOAD_OPEN, cfg, buffers, 2,
            resp);
        error = resp.error_text;
        return status;
    }

    IvpStatus ReadTile(imageloader::Session& session, uint32_t handle,
        uint32_t tx, uint32_t ty, std::vector<uint8_t>& pixels,
        IvpBufferDesc& desc, std::string& error)
    {
        IvpLoadTileRequest request{};
        request.struct_size = sizeof(request);
        request.handle = handle;
        request.level = 0;
        request.tile_x = tx;
        request.tile_y = ty;
        request.format = IVP_FORMAT_UNKNOWN;
        pixels.assign(256u * 1024u, 0);
        IvpBuffer buffer[1] = {};
        buffer[0].desc.struct_size = sizeof(IvpBufferDesc);
        buffer[0].desc.role = IVP_ROLE_OUTPUT;
        buffer[0].desc.size = pixels.size();
        buffer[0].data = pixels.data();
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_READ_TILE;
        cfg.size = sizeof(request);
        cfg.data = &request;
        IvpInvokeResponse resp{};
        const IvpStatus status = Call(session, IVP_LOAD_READ_TILE, cfg, buffer, 1,
            resp);
        desc = buffer[0].desc;
        if (status != IVP_STATUS_OK)
            error = resp.error_text;
        return status;
    }

    void CloseHandle(imageloader::Session& session, uint32_t handle)
    {
        IvpConfigBlob cfg{};
        cfg.kind = IVP_LOAD_CONFIG_CLOSE;
        cfg.size = sizeof(handle);
        cfg.data = &handle;
        IvpInvokeResponse resp{};
        Call(session, IVP_LOAD_CLOSE, cfg, nullptr, 0, resp);
    }

    void CheckTilePixels(const std::vector<uint8_t>& pixels,
        const IvpBufferDesc& desc, uint32_t tx, uint32_t ty, const char* what)
    {
        Check(desc.format == IVP_FORMAT_RGBA8, what);
        if (desc.format != IVP_FORMAT_RGBA8 || desc.stride <= 0 || desc.width <= 0 ||
            desc.height <= 0)
            return;
        const uint32_t width = static_cast<uint32_t>(desc.width);
        const uint32_t height = static_cast<uint32_t>(desc.height);
        const size_t stride = static_cast<size_t>(desc.stride);
        bool matches = true;
        for (uint32_t y = 0; y < height && matches; ++y)
        {
            const uint8_t* row = pixels.data() + static_cast<size_t>(y) * stride;
            for (uint32_t x = 0; x < width; ++x)
            {
                for (uint32_t c = 0; c < 3; ++c)
                {
                    if (row[x * 4 + c] != TilePixel(tx, ty, x, y, c))
                    {
                        matches = false;
                        break;
                    }
                }
                if (!matches)
                    break;
            }
        }
        Check(matches, what);
    }

    // Builds a one-frame, one-tile source whose pixel bytes are supplied verbatim,
    // which is the only way to control a YCbCr layout: the generic builder writes
    // whatever TilePixel returns, independently per sample.
    std::vector<uint8_t> MakeRawFrameSlide(const SlideSpec& spec,
        const std::vector<uint8_t>& frame)
    {
        std::vector<uint8_t> dataset;
        AppendPixelModule(dataset, spec);
        std::vector<uint8_t> pixels = frame;
        if (pixels.size() % 2 != 0)
            pixels.push_back(0);
        AppendPixelData(dataset, spec.bits == 8 ? "OB" : "OW", pixels);
        return MakePart10(spec.transfer_uid, dataset);
    }

    struct Rgb8
    {
        double r = 0;
        double g = 0;
        double b = 0;
    };

    // The full-range BT.601 matrix written out independently, in floating point, so
    // the expectations below do not just repeat the adapter's integer arithmetic.
    Rgb8 YbrExpected(uint32_t y, uint32_t cb, uint32_t cr)
    {
        const double cb_delta = static_cast<double>(cb) - 128.0;
        const double cr_delta = static_cast<double>(cr) - 128.0;
        Rgb8 rgb;
        rgb.r = static_cast<double>(y) + 1.402 * cr_delta;
        rgb.g = static_cast<double>(y) - 0.344136 * cb_delta - 0.714136 * cr_delta;
        rgb.b = static_cast<double>(y) + 1.772 * cb_delta;
        return rgb;
    }

    // The conversion rounds per channel, so a two-step tolerance keeps the check
    // meaningful without pinning one rounding rule.
    void CheckPixelNear(const std::vector<uint8_t>& pixels,
        const IvpBufferDesc& desc, uint32_t x, uint32_t y, const Rgb8& expected,
        const char* what)
    {
        if (desc.format != IVP_FORMAT_RGBA8)
        {
            Check(false, what);
            return;
        }
        const uint8_t* row = pixels.data() + static_cast<size_t>(y) * desc.stride;
        const double actual[3] = { static_cast<double>(row[x * 4 + 0]),
            static_cast<double>(row[x * 4 + 1]),
            static_cast<double>(row[x * 4 + 2]) };
        const double want[3] = { expected.r, expected.g, expected.b };
        bool matches = true;
        for (int c = 0; c < 3; ++c)
        {
            const double clamped = std::clamp(want[c], 0.0, 255.0);
            if (std::abs(actual[c] - clamped) > 2.0)
            {
                std::printf("  pixel (%u,%u) channel %d: got %.0f, expected %.1f\n",
                    x, y, c, actual[c], clamped);
                matches = false;
            }
        }
        Check(matches, what);
    }

    void TestUncompressedFull()
    {
        SlideSpec spec;
        const std::vector<uint8_t> file = MakeUncompressedSlide(spec);
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_dicom_full.dcm").string();
        imageloader::Session session;

        ProbeResult probe;
        Check(DoProbe(session, path, file, probe), "full: probe succeeds");
        CheckEqual(probe.desc.container, IVP_LOAD_CONTAINER_UNKNOWN,
            "full: container is unknown");
        // One file is one level: no native pyramid, no multi-page flag, and the
        // frames are tiles rather than pages.
        CheckEqual(probe.desc.flags, 0, "full: no source flags");
        CheckEqual(probe.desc.level_count, 1, "full: one level");
        CheckEqual(probe.desc.width, 128, "full: matrix width");
        CheckEqual(probe.desc.height, 192, "full: matrix height");
        CheckEqual(probe.desc.pixel_count, 128u * 192u, "full: pixel count");
        if (!probe.levels.empty())
        {
            const IvpLoadLevelDesc& level = probe.levels[0];
            CheckEqual(level.tile_width, 64, "full: tile width");
            CheckEqual(level.tile_height, 64, "full: tile height");
            CheckEqual(level.tiles_x, 2, "full: tiles_x");
            CheckEqual(level.tiles_y, 3, "full: tiles_y");
            CheckEqual(level.format, IVP_FORMAT_RGBA8, "full: level format");
            CheckEqual(level.compression, IVP_LOAD_CODEC_TIFF_NONE,
                "full: uncompressed codec");
        }

        IvpLoadInstanceDesc instance{};
        std::string error;
        Check(OpenFile(session, path, file, instance, error) == IVP_STATUS_OK,
            "full: open succeeds");
        if (instance.handle == 0)
            return;
        std::vector<uint8_t> pixels;
        IvpBufferDesc desc{};
        Check(ReadTile(session, instance.handle, 1, 1, pixels, desc, error) ==
                IVP_STATUS_OK, "full: read middle tile");
        CheckEqual(desc.width, 64, "full: tile width decoded");
        CheckEqual(desc.height, 64, "full: tile height decoded");
        CheckEqual(desc.size, 64u * 64u * 4u, "full: tile byte size");
        CheckTilePixels(pixels, desc, 1, 1, "full: middle tile pixels");

        Check(ReadTile(session, instance.handle, 1, 2, pixels, desc, error) ==
                IVP_STATUS_OK, "full: read last row tile");
        CheckTilePixels(pixels, desc, 1, 2, "full: last row tile pixels");

        Check(ReadTile(session, instance.handle, 2, 0, pixels, desc, error) ==
                IVP_STATUS_INVALID_ARGUMENT, "full: tile outside the grid");
        CloseHandle(session, instance.handle);
    }

    // YBR_FULL is one Y Cb Cr triple per pixel; the adapter has to run the BT.601
    // matrix back to RGB on the way out because every backend and the host expect
    // RGB tiles.
    void TestYbrFull()
    {
        SlideSpec spec;
        spec.rows = 2;
        spec.columns = 4;
        spec.total_columns = 4;
        spec.total_rows = 2;
        spec.frames = 1;
        spec.photometric = "YBR_FULL";
        const std::vector<uint8_t> frame = {
            128, 128, 128, 235, 128, 128, 16, 128, 128, 128, 164, 128,
            128, 128, 164, 100, 180, 90, 255, 128, 128, 0, 128, 128,
        };
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_dicom_ybr444.dcm").string();
        imageloader::Session session;

        ProbeResult probe;
        Check(DoProbe(session, path, MakeRawFrameSlide(spec, frame), probe),
            "ybr444: probe succeeds");
        CheckEqual(probe.desc.level_count, 1, "ybr444: one level");
        CheckEqual(probe.desc.width, 4, "ybr444: width");
        CheckEqual(probe.desc.height, 2, "ybr444: height");
        if (!probe.levels.empty())
        {
            CheckEqual(probe.levels[0].format, IVP_FORMAT_RGBA8,
                "ybr444: level format is RGB");
            CheckEqual(probe.levels[0].compression, IVP_LOAD_CODEC_TIFF_NONE,
                "ybr444: codec is uncompressed");
        }

        IvpLoadInstanceDesc instance{};
        std::string error;
        Check(OpenFile(session, path, MakeRawFrameSlide(spec, frame), instance,
                  error) == IVP_STATUS_OK, "ybr444: open succeeds");
        if (instance.handle == 0)
            return;
        std::vector<uint8_t> pixels;
        IvpBufferDesc desc{};
        Check(ReadTile(session, instance.handle, 0, 0, pixels, desc, error) ==
                IVP_STATUS_OK, "ybr444: read tile");
        CheckEqual(desc.width, 4, "ybr444: tile width");
        CheckEqual(desc.height, 2, "ybr444: tile height");
        // The four left pixels carry no chroma offset, so they must come back as
        // exact greys; the right ones exercise each matrix term.
        CheckPixelNear(pixels, desc, 0, 0, YbrExpected(128, 128, 128),
            "ybr444: neutral grey");
        CheckPixelNear(pixels, desc, 1, 0, YbrExpected(235, 128, 128),
            "ybr444: white level");
        CheckPixelNear(pixels, desc, 2, 0, YbrExpected(16, 128, 128),
            "ybr444: black level");
        CheckPixelNear(pixels, desc, 3, 0, YbrExpected(128, 164, 128),
            "ybr444: Cb pushes blue");
        CheckPixelNear(pixels, desc, 0, 1, YbrExpected(128, 128, 164),
            "ybr444: Cr pushes red");
        CheckPixelNear(pixels, desc, 1, 1, YbrExpected(100, 180, 90),
            "ybr444: combined offsets");
        CheckPixelNear(pixels, desc, 2, 1, YbrExpected(255, 128, 128),
            "ybr444: clipped white");
        CheckPixelNear(pixels, desc, 3, 1, YbrExpected(0, 128, 128),
            "ybr444: clipped black");
        CloseHandle(session, instance.handle);
    }

    // YBR_FULL_422 is the 4:2:2 layout real scanners write: each pair of adjacent
    // pixels shares one Cb/Cr pair stored after both luma samples, so a row takes
    // two bytes per pixel rather than three.
    void TestYbrFull422()
    {
        SlideSpec spec;
        spec.rows = 2;
        spec.columns = 4;
        spec.total_columns = 4;
        spec.total_rows = 2;
        spec.frames = 1;
        spec.photometric = "YBR_FULL_422";
        const std::vector<uint8_t> frame = {
            // Row 0: a grey pair, then a pair that shares one blue offset.
            100, 200, 128, 128, 128, 128, 164, 128,
            // Row 1: a pair that shares one red offset, then black next to white.
            128, 128, 128, 164, 16, 235, 128, 128,
        };
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_dicom_ybr422.dcm").string();
        imageloader::Session session;

        ProbeResult probe;
        Check(DoProbe(session, path, MakeRawFrameSlide(spec, frame), probe),
            "ybr422: probe succeeds");
        CheckEqual(probe.desc.level_count, 1, "ybr422: one level");
        // Four columns, two rows, two bytes per pixel: the frame is 16 bytes, so
        // the parser must not expect the three samples SamplesPerPixel reports.
        CheckEqual(probe.desc.pixel_count, 8, "ybr422: pixel count");

        IvpLoadInstanceDesc instance{};
        std::string error;
        Check(OpenFile(session, path, MakeRawFrameSlide(spec, frame), instance,
                  error) == IVP_STATUS_OK, "ybr422: open succeeds");
        if (instance.handle == 0)
            return;
        std::vector<uint8_t> pixels;
        IvpBufferDesc desc{};
        Check(ReadTile(session, instance.handle, 0, 0, pixels, desc, error) ==
                IVP_STATUS_OK, "ybr422: read tile");
        CheckEqual(desc.size, 4u * 2u * 4u, "ybr422: tile byte size");
        CheckPixelNear(pixels, desc, 0, 0, YbrExpected(100, 128, 128),
            "ybr422: first luma of the pair");
        CheckPixelNear(pixels, desc, 1, 0, YbrExpected(200, 128, 128),
            "ybr422: second luma of the pair");
        CheckPixelNear(pixels, desc, 2, 0, YbrExpected(128, 164, 128),
            "ybr422: shared Cb on pixel 2");
        CheckPixelNear(pixels, desc, 3, 0, YbrExpected(128, 164, 128),
            "ybr422: shared Cb on pixel 3");
        CheckPixelNear(pixels, desc, 0, 1, YbrExpected(128, 128, 164),
            "ybr422: shared Cr on pixel 0");
        CheckPixelNear(pixels, desc, 1, 1, YbrExpected(128, 128, 164),
            "ybr422: shared Cr on pixel 1");
        CheckPixelNear(pixels, desc, 2, 1, YbrExpected(16, 128, 128),
            "ybr422: black of the last pair");
        CheckPixelNear(pixels, desc, 3, 1, YbrExpected(235, 128, 128),
            "ybr422: white of the last pair");
        CloseHandle(session, instance.handle);
    }

    void TestSparse()
    {
        SlideSpec spec;
        spec.organization = "TILED_SPARSE";
        // Frame order deliberately differs from tile order, and tile (1, 1) is
        // never scanned.
        spec.positions = { { 64, 0 }, { 0, 128 }, { 64, 128 }, { 0, 64 },
            { 0, 0 } };
        spec.frames = static_cast<uint32_t>(spec.positions.size());
        const std::vector<uint8_t> file = MakeUncompressedSlide(spec);
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_dicom_sparse.dcm").string();
        imageloader::Session session;

        ProbeResult probe;
        Check(DoProbe(session, path, file, probe), "sparse: probe succeeds");
        CheckEqual(probe.desc.level_count, 1, "sparse: one level");
        CheckEqual(probe.desc.flags, 0, "sparse: no source flags");

        IvpLoadInstanceDesc instance{};
        std::string error;
        Check(OpenFile(session, path, file, instance, error) == IVP_STATUS_OK,
            "sparse: open succeeds");
        if (instance.handle == 0)
            return;

        std::vector<uint8_t> pixels;
        IvpBufferDesc desc{};
        Check(ReadTile(session, instance.handle, 0, 0, pixels, desc, error) ==
                IVP_STATUS_OK, "sparse: read tile (0,0)");
        CheckTilePixels(pixels, desc, 0, 0, "sparse: tile (0,0) pixels");

        Check(ReadTile(session, instance.handle, 1, 2, pixels, desc, error) ==
                IVP_STATUS_OK, "sparse: read tile (1,2)");
        CheckTilePixels(pixels, desc, 1, 2, "sparse: tile (1,2) pixels");

        Check(ReadTile(session, instance.handle, 1, 1, pixels, desc, error) ==
                IVP_STATUS_OK, "sparse: unscanned tile still decodes");
        bool black = desc.size > 0;
        for (size_t i = 0; i < desc.size && black; ++i)
        {
            if (pixels[i] != 0)
                black = false;
        }
        Check(black, "sparse: unscanned tile is black");
        CloseHandle(session, instance.handle);
    }

    void TestHtJ2k()
    {
        const std::filesystem::path data_dir = IMAGELOADER_TEST_DATA_DIR;
        const std::vector<uint8_t> codestream = ReadData(data_dir / "j2k_ht.jph");
        const std::vector<uint8_t> reference = ReadData(data_dir /
            "j2k_ht_rgb8.raw");
        Check(!codestream.empty(), "ht: fixture present");
        Check(reference.size() == 256ull * 192ull * 3ull,
            "ht: reference raw present");
        if (codestream.empty() || reference.size() != 256ull * 192ull * 3ull)
            return;

        SlideSpec spec;
        spec.rows = 192;
        spec.columns = 256;
        spec.total_columns = 512;
        spec.total_rows = 192;
        spec.frames = 2;
        spec.transfer_uid = "1.2.840.10008.1.2.4.201";
        spec.fragments = { codestream, codestream };
        const std::vector<uint8_t> file = MakeEncapsulatedSlide(spec);
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_dicom_htj2k.dcm").string();
        imageloader::Session session;

        ProbeResult probe;
        Check(DoProbe(session, path, file, probe), "ht: probe succeeds");
        CheckEqual(probe.desc.width, 512, "ht: matrix width");
        CheckEqual(probe.desc.height, 192, "ht: matrix height");
        if (!probe.levels.empty())
        {
            CheckEqual(probe.levels[0].tiles_x, 2, "ht: tiles_x");
            CheckEqual(probe.levels[0].tiles_y, 1, "ht: tiles_y");
            CheckEqual(probe.levels[0].compression, IVP_LOAD_CODEC_HTJ2K,
                "ht: codec is HTJ2K");
        }

        IvpLoadInstanceDesc instance{};
        std::string error;
        Check(OpenFile(session, path, file, instance, error) == IVP_STATUS_OK,
            "ht: open succeeds");
        if (instance.handle == 0)
            return;
        std::vector<uint8_t> pixels;
        IvpBufferDesc desc{};
        Check(ReadTile(session, instance.handle, 0, 0, pixels, desc, error) ==
                IVP_STATUS_OK, "ht: read frame 0");
        CheckEqual(desc.width, 256, "ht: frame width");
        CheckEqual(desc.height, 192, "ht: frame height");
        // The fixture was compressed with the reversible transform, so a correct
        // decode reproduces the source exactly.
        bool matches = desc.format == IVP_FORMAT_RGBA8 && desc.width == 256 &&
            desc.height == 192 && desc.stride > 0;
        if (matches)
        {
            const size_t stride = static_cast<size_t>(desc.stride);
            for (uint32_t y = 0; y < 192u && matches; ++y)
            {
                const uint8_t* row = pixels.data() + static_cast<size_t>(y) * stride;
                for (uint32_t x = 0; x < 256u; ++x)
                {
                    const uint8_t* expected = reference.data() +
                        (static_cast<size_t>(y) * 256u + x) * 3u;
                    for (uint32_t c = 0; c < 3; ++c)
                    {
                        if (row[x * 4 + c] != expected[c])
                        {
                            matches = false;
                            break;
                        }
                    }
                    if (!matches)
                        break;
                }
            }
        }
        Check(matches, "ht: frame 0 matches the reference raw");
        CloseHandle(session, instance.handle);
    }

    void TestJpeg2000()
    {
        const std::filesystem::path data_dir = IMAGELOADER_TEST_DATA_DIR;
        const std::vector<uint8_t> jp2 = ReadData(data_dir / "j2k_still.jp2");
        Check(!jp2.empty(), "j2k: fixture present");
        if (jp2.empty())
            return;

        SlideSpec spec;
        spec.rows = 192;
        spec.columns = 256;
        spec.total_columns = 256;
        spec.total_rows = 192;
        spec.frames = 1;
        spec.transfer_uid = "1.2.840.10008.1.2.4.90";
        spec.fragments = { jp2 };
        const std::vector<uint8_t> file = MakeEncapsulatedSlide(spec);
        const std::string path = (std::filesystem::temp_directory_path() /
            "imageloader_dicom_j2k.dcm").string();
        imageloader::Session session;

        ProbeResult probe;
        Check(DoProbe(session, path, file, probe), "j2k: probe succeeds");
        if (!probe.levels.empty())
        {
            CheckEqual(probe.levels[0].tiles_x, 1, "j2k: tiles_x");
            CheckEqual(probe.levels[0].compression, IVP_LOAD_CODEC_JPEG2000,
                "j2k: codec is JPEG 2000");
        }

        IvpLoadInstanceDesc instance{};
        std::string error;
        Check(OpenFile(session, path, file, instance, error) == IVP_STATUS_OK,
            "j2k: open succeeds");
        if (instance.handle == 0)
            return;
        std::vector<uint8_t> pixels;
        IvpBufferDesc desc{};
        Check(ReadTile(session, instance.handle, 0, 0, pixels, desc, error) ==
                IVP_STATUS_OK, "j2k: read the only tile");
        CheckEqual(desc.width, 256, "j2k: tile width");
        CheckEqual(desc.height, 192, "j2k: tile height");
        bool any_pixel = false;
        for (size_t i = 0; i + 2 < desc.size && !any_pixel; i += 4)
        {
            if (pixels[i] != 0 || pixels[i + 1] != 0 || pixels[i + 2] != 0)
                any_pixel = true;
        }
        Check(any_pixel, "j2k: decode produced pixels");
        CloseHandle(session, instance.handle);
    }

    void TestRejections()
    {
        imageloader::Session session;
        const std::filesystem::path temp = std::filesystem::temp_directory_path();

        struct Case
        {
            const char* name;
            std::vector<uint8_t> file;
        };
        std::vector<Case> cases;

        {
            // Explicit VR big endian: parsed far enough to name the syntax, then
            // refused instead of guessed at.
            SlideSpec spec;
            spec.transfer_uid = "1.2.840.10008.1.2.2";
            cases.push_back(Case{ "big endian transfer syntax",
                MakeUncompressedSlide(spec) });
        }
        {
            // The chroma pair spans two adjacent columns, so an odd tile width has
            // no row boundary to read a pair off.
            SlideSpec spec;
            spec.rows = 2;
            spec.columns = 3;
            spec.total_columns = 3;
            spec.total_rows = 2;
            spec.frames = 1;
            spec.photometric = "YBR_FULL_422";
            cases.push_back(Case{ "uncompressed YBR_FULL_422 with odd columns",
                MakeRawFrameSlide(spec, std::vector<uint8_t>(2u * 2u * 4u, 128)) });
        }
        {
            // RCT and ICT name a codestream's own transform and carry no meaning
            // in an uncompressed frame.
            SlideSpec spec;
            spec.photometric = "YBR_RCT";
            cases.push_back(Case{ "uncompressed YBR_RCT",
                MakeUncompressedSlide(spec) });
        }
        {
            // SamplesPerPixel has to agree with the photometric interpretation.
            SlideSpec spec;
            spec.samples = 1;
            spec.photometric = "YBR_FULL";
            cases.push_back(Case{ "YBR_FULL with SamplesPerPixel 1",
                MakeUncompressedSlide(spec) });
        }
        {
            SlideSpec spec;
            spec.photometric = "MONOCHROME1";
            cases.push_back(Case{ "MONOCHROME1", MakeUncompressedSlide(spec) });
        }
        {
            SlideSpec spec;
            spec.bits = 32;
            cases.push_back(Case{ "BitsAllocated 32",
                MakeUncompressedSlide(spec) });
        }
        {
            // One fragment, two frames: multi-fragment frames need the extended
            // offset table, which this adapter does not read.
            SlideSpec spec;
            spec.rows = 192;
            spec.columns = 256;
            spec.total_columns = 512;
            spec.total_rows = 192;
            spec.frames = 2;
            spec.transfer_uid = "1.2.840.10008.1.2.4.201";
            spec.fragments = { std::vector<uint8_t>(64, 0x5a) };
            cases.push_back(Case{ "fragment count below frame count",
                MakeEncapsulatedSlide(spec) });
        }
        {
            // A tile grid larger than the frame ceiling must be refused before
            // anything is allocated for it.
            SlideSpec spec;
            spec.total_columns = 0xffffffffu;
            spec.total_rows = 64;
            spec.frames = 1;
            cases.push_back(Case{ "tile grid above the frame limit",
                MakeUncompressedSlide(spec) });
        }
        {
            std::vector<uint8_t> not_dicom(512, 0x11);
            cases.push_back(Case{ "no DICM marker", not_dicom });
        }

        for (const Case& test : cases)
        {
            const std::string path = (temp /
                "imageloader_dicom_reject.dcm").string();
            IvpLoadInstanceDesc instance{};
            std::string error;
            const IvpStatus status = OpenFile(session, path, test.file, instance,
                error);
            if (status == IVP_STATUS_OK)
            {
                std::printf("FAIL reject %s: open succeeded\n", test.name);
                std::fflush(stdout);
                ++g_failures;
                CloseHandle(session, instance.handle);
                continue;
            }
            Check(!error.empty(), test.name);
        }
    }
} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    TestUncompressedFull();
    TestYbrFull();
    TestYbrFull422();
    TestSparse();
    TestHtJ2k();
    TestJpeg2000();
    TestRejections();
    if (g_failures != 0)
    {
        std::printf("%d DICOM checks failed\n", g_failures);
        return 1;
    }
    std::printf("dicom tests passed\n");
    return 0;
}
