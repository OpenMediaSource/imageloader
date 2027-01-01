// Viewport benchmark for the loading plugin: writes a synthetic tiled BigTIFF
// (32K x 32K by default), then measures first-frame latency, steady-state
// viewport cost, tile hit ratio and bytes pulled from the file.
//
// This is deliberately not a unit test: it writes a multi-gigabyte temp file and
// takes seconds, so it is only built with -DIMAGELOADER_BUILD_BENCH=ON and is
// never registered with CTest.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "imageloader/loader_contract.h"
#include "loader_session.h"
#include "view_compose.h"

namespace
{
    using Clock = std::chrono::steady_clock;

    struct Options
    {
        uint32_t width = 32768;
        uint32_t height = 32768;
        uint32_t tile = 256;
        uint32_t views = 24;
        uint32_t dst_width = 1920;
        uint32_t dst_height = 1080;
        uint64_t seed = 1;
        uint64_t budget_mib = 0;
        bool keep = false;
        bool reuse = false;
        bool no_cache = false;
        // The fixed compose item: the whole image shrunk into each of these
        // frames, measured with the GPU sampler off and on. Opt-in, since it is
        // the only item here that flips an env var mid-run, and a list because
        // the point is the taper -- the same source pixels cost the CPU one
        // pass per tap whatever the output size, so shrinking further does not
        // make the kernel cheaper, only the frame smaller.
        std::vector<std::pair<uint32_t, uint32_t>> compose_sizes;
        // 1:1 windows instead of the whole image. Unlike the sizes above, the
        // bytes moved here scale with the window and not with the source, which
        // makes this the item that answers the cache-hit budget in §15.
        std::vector<std::pair<uint32_t, uint32_t>> compose_crops;
        // Repeats per frame, reported as a median: one cold sample on this GPU
        // swings by several ms, so a single number is not a baseline.
        uint32_t compose_reps = 1;
        // Keep the tile cache while composing. The frames then measure sampling
        // only -- decode is out of the number -- which is the steady state a
        // panned 1:1 view runs at.
        bool compose_cache = false;
        // Write the two frames of a mismatching compose item as raw RGBA8 so the
        // disagreement can be looked at instead of guessed at. Only used when the
        // frames differ, so it costs nothing on a passing run.
        std::string compose_dump;
        std::string file;
    };

    void Put16(std::vector<uint8_t>& out, uint16_t value)
    {
        out.push_back(static_cast<uint8_t>(value));
        out.push_back(static_cast<uint8_t>(value >> 8));
    }

    void Put32(std::vector<uint8_t>& out, uint32_t value)
    {
        for (int i = 0; i < 4; ++i)
            out.push_back(static_cast<uint8_t>(value >> (i * 8)));
    }

    void Put64(std::vector<uint8_t>& out, uint64_t value)
    {
        for (int i = 0; i < 8; ++i)
            out.push_back(static_cast<uint8_t>(value >> (i * 8)));
    }

    // Deterministic content so a rendered pixel can be checked against the
    // generator without keeping the image in memory.
    uint8_t PixelValue(uint32_t x, uint32_t y, uint32_t channel)
    {
        switch (channel)
        {
        case 0: return static_cast<uint8_t>((x * 7u + y * 3u) & 0xFFu);
        case 1: return static_cast<uint8_t>((x * 5u + y * 11u + 64u) & 0xFFu);
        default: return static_cast<uint8_t>((x * 13u + y * 2u + 128u) & 0xFFu);
        }
    }

    uint64_t TilePayloadBytes(const Options& opts)
    {
        return static_cast<uint64_t>(opts.tile) * opts.tile * 3;
    }

    bool Generate(const Options& opts, const std::string& path, std::string& error)
    {
        const uint64_t tile = opts.tile;
        const uint64_t tiles_x = (static_cast<uint64_t>(opts.width) + tile - 1) / tile;
        const uint64_t tiles_y = (static_cast<uint64_t>(opts.height) + tile - 1) / tile;
        const uint64_t tiles = tiles_x * tiles_y;
        const uint64_t payload = TilePayloadBytes(opts);
        const uint64_t needed = 16 + tiles * payload + tiles * 16 + 8192;

        std::error_code ec;
        const auto space = std::filesystem::space(
            std::filesystem::path(path).parent_path(), ec);
        if (!ec && space.available < needed)
        {
            char message[256] = {};
            std::snprintf(message, sizeof(message),
                "not enough free space for %.1f MiB (available %.1f MiB); "
                "pass --size to shrink the image",
                static_cast<double>(needed) / (1024.0 * 1024.0),
                static_cast<double>(space.available) / (1024.0 * 1024.0));
            error = message;
            return false;
        }

        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            error = "cannot open " + path + " for writing";
            return false;
        }

        std::vector<uint8_t> header;
        header.push_back('I');
        header.push_back('I');
        Put16(header, 43);
        Put16(header, 8);
        Put16(header, 0);
        Put64(header, 0); // first directory offset, patched at the end
        out.write(reinterpret_cast<const char*>(header.data()),
            static_cast<std::streamsize>(header.size()));

        std::vector<uint8_t> tile_bytes(static_cast<size_t>(payload));
        std::vector<uint64_t> offsets(static_cast<size_t>(tiles));
        for (uint64_t ty = 0; ty < tiles_y; ++ty)
        {
            for (uint64_t tx = 0; tx < tiles_x; ++tx)
            {
                const uint64_t index = ty * tiles_x + tx;
                offsets[static_cast<size_t>(index)] =
                    static_cast<uint64_t>(out.tellp());
                size_t cursor = 0;
                const uint64_t x0 = tx * tile;
                const uint64_t y0 = ty * tile;
                for (uint64_t y = 0; y < tile; ++y)
                {
                    for (uint64_t x = 0; x < tile; ++x)
                    {
                        // Edge tiles are padded to the full tile size, which is
                        // what an uncompressed tiled TIFF requires.
                        const uint64_t gx = std::min<uint64_t>(
                            x0 + x, static_cast<uint64_t>(opts.width) - 1);
                        const uint64_t gy = std::min<uint64_t>(
                            y0 + y, static_cast<uint64_t>(opts.height) - 1);
                        for (uint32_t c = 0; c < 3; ++c)
                        {
                            tile_bytes[cursor++] = PixelValue(
                                static_cast<uint32_t>(gx),
                                static_cast<uint32_t>(gy), c);
                        }
                    }
                }
                out.write(reinterpret_cast<const char*>(tile_bytes.data()),
                    static_cast<std::streamsize>(tile_bytes.size()));
            }
        }
        if (!out)
        {
            error = "write failed while emitting tile payloads";
            return false;
        }

        const uint64_t offsets_at = static_cast<uint64_t>(out.tellp());
        std::vector<uint8_t> array;
        array.reserve(static_cast<size_t>(tiles * 16));
        for (uint64_t offset : offsets)
            Put64(array, offset);
        out.write(reinterpret_cast<const char*>(array.data()),
            static_cast<std::streamsize>(array.size()));

        const uint64_t counts_at = static_cast<uint64_t>(out.tellp());
        array.clear();
        for (uint64_t i = 0; i < tiles; ++i)
            Put64(array, payload);
        out.write(reinterpret_cast<const char*>(array.data()),
            static_cast<std::streamsize>(array.size()));

        const uint64_t ifd_at = static_cast<uint64_t>(out.tellp());
        struct Entry
        {
            uint16_t tag;
            uint16_t type;
            uint64_t count;
            uint64_t value;
        };
        const std::vector<Entry> entries = {
            {256, 4, 1, opts.width},
            {257, 4, 1, opts.height},
            {258, 3, 3, 0x0000000800080008ull}, // three shorts, 8 bits each
            {259, 3, 1, 1},   // none
            {262, 3, 1, 2},   // RGB
            {277, 3, 1, 3},
            {284, 3, 1, 1},   // chunky
            {322, 4, 1, tile},
            {323, 4, 1, tile},
            {324, 16, tiles, offsets_at},
            {325, 16, tiles, counts_at},
        };
        std::vector<uint8_t> ifd;
        Put64(ifd, entries.size());
        for (const Entry& entry : entries)
        {
            Put16(ifd, entry.tag);
            Put16(ifd, entry.type);
            Put64(ifd, entry.count);
            Put64(ifd, entry.value);
        }
        Put64(ifd, 0); // no next directory
        out.write(reinterpret_cast<const char*>(ifd.data()),
            static_cast<std::streamsize>(ifd.size()));
        out.seekp(8, std::ios::beg);
        std::vector<uint8_t> patch;
        Put64(patch, ifd_at);
        out.write(reinterpret_cast<const char*>(patch.data()),
            static_cast<std::streamsize>(patch.size()));
        out.close();
        if (!out)
        {
            error = "write failed while emitting the directory";
            return false;
        }
        return true;
    }

    IvpStatus Call(imageloader::Session& session, uint32_t opcode,
        const IvpConfigBlob& config, IvpBuffer* buffers, uint32_t buffer_count,
        IvpInvokeResponse& response, uint32_t request_id)
    {
        IvpInvokeRequest request{};
        request.struct_size = sizeof(request);
        request.request_id = request_id;
        request.opcode = opcode;
        request.config = config;
        request.buffer_count = buffer_count;
        request.buffers = buffers;
        response = IvpInvokeResponse{};
        response.struct_size = sizeof(response);
        response.buffer_count = buffer_count;
        response.buffers = buffers;
        return session.Dispatch(request, response);
    }

    bool Open(imageloader::Session& session, const std::string& path,
        const Options& opts, uint32_t& handle, IvpLoadInstanceDesc& instance,
        std::string& error)
    {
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
        // --budget sends the contract v3 OPEN request; without it the plugin keeps
        // its own default, which is what a v2 host would do.
        IvpLoadOpenRequest open_req{};
        open_req.struct_size = sizeof(open_req);
        open_req.cpu_budget_bytes = opts.budget_mib * 1024ull * 1024ull;
        IvpConfigBlob config{};
        config.kind = IVP_LOAD_CONFIG_OPEN;
        if (opts.budget_mib != 0)
        {
            config.size = sizeof(open_req);
            config.data = &open_req;
        }
        IvpInvokeResponse response{};
        const IvpStatus status = Call(session, IVP_LOAD_OPEN, config, buffers, 2,
            response, 1);
        if (status != IVP_STATUS_OK)
        {
            error = response.error_text;
            return false;
        }
        handle = instance.handle;
        return handle != 0;
    }

    struct ViewResult
    {
        uint64_t micros = 0;
        IvpLoadViewInfo info{};
        IvpStatus status = IVP_STATUS_OK;
        std::string error;
    };

    ViewResult RenderView(imageloader::Session& session, uint32_t handle,
        const Options& opts, uint32_t request_id, double src_x, double src_y,
        double src_width, double src_height, std::vector<uint8_t>& pixels)
    {
        IvpLoadViewRequest request{};
        request.struct_size = sizeof(request);
        request.handle = handle;
        request.src_x = src_x;
        request.src_y = src_y;
        request.src_width = src_width;
        request.src_height = src_height;
        request.dst_width = opts.dst_width;
        request.dst_height = opts.dst_height;
        request.format = IVP_FORMAT_RGBA8;
        request.filter = IVP_LOAD_FILTER_AUTO;
        request.quality = IVP_LOAD_QUALITY_NORMAL;
        request.flags = opts.no_cache ? IVP_LOAD_VIEW_NO_CACHE : 0u;
        pixels.assign(static_cast<size_t>(request.dst_width) *
                request.dst_height * 4,
            0);
        IvpLoadViewInfo info{};
        IvpBuffer buffers[2] = {};
        buffers[0].desc.struct_size = sizeof(IvpBufferDesc);
        buffers[0].desc.role = IVP_ROLE_OUTPUT;
        buffers[0].desc.size = pixels.size();
        buffers[0].data = pixels.data();
        buffers[1].desc.struct_size = sizeof(IvpBufferDesc);
        buffers[1].desc.role = IVP_ROLE_OUTPUT;
        buffers[1].desc.size = sizeof(info);
        buffers[1].data = &info;
        IvpConfigBlob config{};
        config.kind = IVP_LOAD_CONFIG_READ_VIEW;
        config.size = sizeof(request);
        config.data = &request;
        const Clock::time_point start = Clock::now();
        IvpInvokeResponse response{};
        ViewResult result;
        result.status = Call(session, IVP_LOAD_READ_VIEW, config, buffers, 2,
            response, request_id);
        result.micros = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                Clock::now() - start).count());
        result.info = info;
        if (result.status != IVP_STATUS_OK)
            result.error = response.error_text;
        return result;
    }

    void Usage()
    {
        std::printf(
            "usage: imageloader_bench [options]\n"
            "  --size N        square image edge (default 32768)\n"
            "  --width N       explicit width, overrides --size\n"
            "  --height N      explicit height, overrides --size\n"
            "  --tile N        tile edge (default 256)\n"
            "  --views N       viewport count (default 24)\n"
            "  --dst WxH       on-screen viewport (default 1920x1080)\n"
            "  --seed N        viewport placement seed (default 1)\n"
            "  --budget MiB    CPU cache budget to request from the plugin\n"
            "  --compose WxH[,WxH..]  also measure the whole image rendered into each\n"
            "                  frame, once with the GPU sampler off and once on\n"
            "  --compose-crop WxH[,WxH..]  also measure a 1:1 window of each size at the\n"
            "                  centre: the shape a panner runs at, move cost per window\n"
            "  --compose-reps N  repeat every compose frame N times, report the median\n"
            "  --compose-cache keep the tile cache while composing, dropping one warm\n"
            "                  frame: measures the sampling stage alone (steady state)\n"
            "  --compose-dump DIR  write both frames of a mismatching compose item\n"
            "  --file PATH     image path (default: temp)\n"
            "  --reuse         keep an existing image at --file\n"
            "  --keep          keep the generated image\n"
            "  --no-cache      pass IVP_LOAD_VIEW_NO_CACHE\n");
    }

    bool ParseArgs(int argc, char** argv, Options& opts)
    {
        for (int i = 1; i < argc; ++i)
        {
            const std::string arg = argv[i];
            auto next = [&](const char* name) -> const char* {
                if (i + 1 >= argc)
                {
                    std::printf("%s needs a value\n", name);
                    return nullptr;
                }
                return argv[++i];
            };
            if (arg == "--help" || arg == "-h")
            {
                Usage();
                return false;
            }
            if (arg == "--size")
            {
                const char* value = next("--size");
                if (value == nullptr)
                    return false;
                opts.width = opts.height = static_cast<uint32_t>(std::atoi(value));
            }
            else if (arg == "--width")
            {
                const char* value = next("--width");
                if (value == nullptr)
                    return false;
                opts.width = static_cast<uint32_t>(std::atoi(value));
            }
            else if (arg == "--height")
            {
                const char* value = next("--height");
                if (value == nullptr)
                    return false;
                opts.height = static_cast<uint32_t>(std::atoi(value));
            }
            else if (arg == "--tile")
            {
                const char* value = next("--tile");
                if (value == nullptr)
                    return false;
                opts.tile = static_cast<uint32_t>(std::atoi(value));
            }
            else if (arg == "--views")
            {
                const char* value = next("--views");
                if (value == nullptr)
                    return false;
                opts.views = static_cast<uint32_t>(std::atoi(value));
            }
            else if (arg == "--dst")
            {
                const char* value = next("--dst");
                if (value == nullptr)
                    return false;
                if (std::sscanf(value, "%ux%u", &opts.dst_width,
                        &opts.dst_height) != 2)
                {
                    std::printf("--dst expects WxH\n");
                    return false;
                }
            }
            else if (arg == "--seed")
            {
                const char* value = next("--seed");
                if (value == nullptr)
                    return false;
                opts.seed = std::strtoull(value, nullptr, 10);
            }
            else if (arg == "--budget")
            {
                const char* value = next("--budget");
                if (value == nullptr)
                    return false;
                opts.budget_mib = std::strtoull(value, nullptr, 10);
            }
            else if (arg == "--file")
            {
                const char* value = next("--file");
                if (value == nullptr)
                    return false;
                opts.file = value;
            }
            else if (arg == "--reuse")
                opts.reuse = true;
            else if (arg == "--compose" || arg == "--compose-crop")
            {
                const bool crop = arg == "--compose-crop";
                const char* value = next(crop ? "--compose-crop" : "--compose");
                if (value == nullptr)
                    return false;
                const std::string list = value;
                size_t at = 0;
                while (at <= list.size())
                {
                    const size_t comma = list.find(',', at);
                    const std::string item = list.substr(at,
                        comma == std::string::npos ? std::string::npos : comma - at);
                    uint32_t w = 0;
                    uint32_t h = 0;
                    if (std::sscanf(item.c_str(), "%ux%u", &w, &h) != 2 || w == 0 ||
                        h == 0)
                    {
                        std::printf("%s expects WxH[,WxH..]\n", crop
                            ? "--compose-crop" : "--compose");
                        return false;
                    }
                    (crop ? opts.compose_crops : opts.compose_sizes).emplace_back(w, h);
                    if (comma == std::string::npos)
                        break;
                    at = comma + 1;
                }
            }
            else if (arg == "--compose-reps")
            {
                const char* value = next("--compose-reps");
                if (value == nullptr)
                    return false;
                const int reps = std::atoi(value);
                if (reps < 1 || reps > 1000)
                {
                    std::printf("--compose-reps expects 1..1000\n");
                    return false;
                }
                opts.compose_reps = static_cast<uint32_t>(reps);
            }
            else if (arg == "--compose-cache")
                opts.compose_cache = true;
            else if (arg == "--compose-dump")
            {
                const char* value = next("--compose-dump");
                if (value == nullptr)
                    return false;
                opts.compose_dump = value;
            }
            else if (arg == "--keep")
                opts.keep = true;
            else if (arg == "--no-cache")
                opts.no_cache = true;
            else
            {
                std::printf("unknown argument %s\n", arg.c_str());
                Usage();
                return false;
            }
        }
        if (opts.width == 0 || opts.height == 0 || opts.tile < 16 ||
            opts.dst_width == 0 || opts.dst_height == 0)
        {
            std::printf("image, tile and viewport sizes must be positive\n");
            return false;
        }
        return true;
    }
} // namespace

int main(int argc, char** argv)
{
    Options opts;
    if (!ParseArgs(argc, argv, opts))
        return 2;

    std::string path = opts.file;
    if (path.empty())
    {
        path = (std::filesystem::temp_directory_path() /
            ("imageloader_bench_" + std::to_string(opts.width) + "x" +
                std::to_string(opts.height) + "_t" + std::to_string(opts.tile) +
                ".tif"))
                   .string();
    }

    std::string error;
    const bool exists = std::filesystem::exists(path);
    if (!(opts.reuse && exists))
    {
        std::printf("generating %s (%ux%u, tile %u) ...\n", path.c_str(),
            opts.width, opts.height, opts.tile);
        const Clock::time_point start = Clock::now();
        if (!Generate(opts, path, error))
        {
            std::printf("generation failed: %s\n", error.c_str());
            return 1;
        }
        const double seconds = std::chrono::duration<double>(
            Clock::now() - start).count();
        const auto size = std::filesystem::file_size(path);
        std::printf("generated %.1f MiB in %.2f s (%.0f MiB/s)\n",
            static_cast<double>(size) / (1024.0 * 1024.0), seconds,
            static_cast<double>(size) / (1024.0 * 1024.0) /
                std::max(1e-6, seconds));
    }

    imageloader::Session session;
    uint32_t handle = 0;
    IvpLoadInstanceDesc instance{};
    const Clock::time_point open_start = Clock::now();
    if (!Open(session, path, opts, handle, instance, error))
    {
        std::printf("open failed: %s\n", error.c_str());
        return 1;
    }
    const double open_ms = std::chrono::duration<double, std::milli>(
        Clock::now() - open_start).count();
    std::printf("open: %.2f ms, %llu x %llu, %.1f MiB source\n", open_ms,
        static_cast<unsigned long long>(instance.width),
        static_cast<unsigned long long>(instance.height),
        static_cast<double>(instance.pixel_count) * 3.0 / (1024.0 * 1024.0));

    std::vector<uint8_t> pixels;
    std::vector<double> latencies_ms;
    latencies_ms.reserve(opts.views);
    uint64_t total_read_bytes = 0;
    uint64_t total_hit = 0;
    uint64_t total_decoded = 0;
    uint64_t total_missing = 0;
    uint32_t failures = 0;

    std::printf("\n%-4s %-6s %-24s %8s %6s %7s %8s %9s\n", "#", "zoom",
        "source rect", "ms", "hit", "decode", "miss", "read MiB");
    for (uint32_t i = 0; i < opts.views; ++i)
    {
        // The first few views stay at 1:1 (the worst case: a full-resolution
        // window), then step through coarser zooms so both paths are measured.
        const uint32_t zoom = (i < 4) ? 1u : (1u << ((i / 3) % 6));
        const double src_w = std::min<double>(
            static_cast<double>(opts.dst_width) * zoom, opts.width);
        const double src_h = std::min<double>(
            static_cast<double>(opts.dst_height) * zoom, opts.height);
        uint64_t h = opts.seed * 0x9E3779B97F4A7C15ull +
            static_cast<uint64_t>(i) * 0xBF58476D1CE4E5B9ull;
        h ^= h >> 30;
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= h >> 27;
        const double fx = static_cast<double>(h & 0xFFFFFFull) / 16777216.0;
        const double fy = static_cast<double>((h >> 24) & 0xFFFFFFull) / 16777216.0;
        const double src_x = fx * (opts.width - src_w);
        const double src_y = fy * (opts.height - src_h);

        const ViewResult result = RenderView(session, handle, opts, 100 + i,
            src_x, src_y, src_w, src_h, pixels);
        if (result.status != IVP_STATUS_OK)
        {
            ++failures;
            std::printf("%-4u view failed: %s\n", i, result.error.c_str());
            continue;
        }
        latencies_ms.push_back(static_cast<double>(result.micros) / 1000.0);
        total_read_bytes += result.info.source_bytes;
        total_hit += result.info.tiles_hit;
        total_decoded += result.info.tiles_decoded;
        total_missing += result.info.tiles_missing;
        char rect[64] = {};
        std::snprintf(rect, sizeof(rect), "%.0f,%.0f %.0fx%.0f", src_x, src_y,
            src_w, src_h);
        std::printf("%-4u %-6u %-24s %8.2f %6llu %7llu %8llu %9.2f\n", i, zoom,
            rect, static_cast<double>(result.micros) / 1000.0,
            static_cast<unsigned long long>(result.info.tiles_hit),
            static_cast<unsigned long long>(result.info.tiles_decoded),
            static_cast<unsigned long long>(result.info.tiles_missing),
            static_cast<double>(result.info.source_bytes) / (1024.0 * 1024.0));
    }

    if (!latencies_ms.empty())
    {
        std::vector<double> sorted = latencies_ms;
        std::sort(sorted.begin(), sorted.end());
        const auto pick = [&sorted](double q) {
            const size_t index = static_cast<size_t>(
                std::min<double>(1.0, std::max(0.0, q)) * (sorted.size() - 1));
            return sorted[index];
        };
        double sum = 0.0;
        for (double value : latencies_ms)
            sum += value;
        const uint64_t tiles = total_hit + total_decoded;
        std::printf("\nviewport summary (%zu views, %ux%u output)\n",
            latencies_ms.size(), opts.dst_width, opts.dst_height);
        std::printf("  first frame      %8.2f ms\n", latencies_ms.front());
        std::printf("  mean             %8.2f ms\n", sum / latencies_ms.size());
        std::printf("  p50 / p95 / max  %8.2f / %.2f / %.2f ms\n", pick(0.5),
            pick(0.95), pick(1.0));
        std::printf("  tiles            %8llu hit, %llu decoded, %llu missing\n",
            static_cast<unsigned long long>(total_hit),
            static_cast<unsigned long long>(total_decoded),
            static_cast<unsigned long long>(total_missing));
        std::printf("  hit ratio        %8.1f %%\n",
            tiles == 0 ? 0.0 : 100.0 * static_cast<double>(total_hit) /
                    static_cast<double>(tiles));
        std::printf("  read from file   %8.2f MiB\n",
            static_cast<double>(total_read_bytes) / (1024.0 * 1024.0));
        const double total_ms = sum;
        std::printf("  read throughput  %8.1f MiB/s\n",
            total_ms <= 0.0 ? 0.0
                            : static_cast<double>(total_read_bytes) /
                    (1024.0 * 1024.0) / (total_ms / 1000.0));
    }

    // Spot check: a 1:1 NEAREST window must reproduce the generator's pixels, so
    // a fast-but-wrong tile mapping cannot hide behind the timings.
    {
        Options check = opts;
        check.dst_width = 128;
        check.dst_height = 128;
        check.no_cache = true;
        std::vector<uint8_t> probe;
        const ViewResult result = RenderView(session, handle, check, 9000,
            512.0, 768.0, 128.0, 128.0, probe);
        bool ok = result.status == IVP_STATUS_OK && probe.size() == 128u * 128u * 4u;
        if (ok)
        {
            for (uint32_t y = 0; y < 8 && ok; ++y)
            {
                for (uint32_t x = 0; x < 8 && ok; ++x)
                {
                    const size_t at = (static_cast<size_t>(y) * 128 + x) * 4;
                    for (uint32_t c = 0; c < 3; ++c)
                    {
                        const uint8_t want = PixelValue(512 + x, 768 + y, c);
                        if (probe[at + c] != want)
                            ok = false;
                    }
                }
            }
        }
        std::printf("\ncorrectness spot check: %s\n", ok ? "ok" : "MISMATCH");
        if (!ok && !result.error.empty())
            std::printf("  view error: %s\n", result.error.c_str());
        if (!ok)
            ++failures;
    }

    // The fixed compose items (design §8.4.1): one frame rendered once with the
    // GPU sampler off and once with it on. Fixed rather than part of the random
    // sweep so two runs are comparable, and meant for a source of at least 4K --
    // below that the CPU kernel is not the cost worth measuring.
    //
    // Two shapes, because they answer different questions. --compose renders the
    // whole image into a frame: the interesting axis there is the taper, since a
    // whole-image shrink costs the CPU one pass per source pixel whatever the
    // output size, so a deeper zoom buys a smaller frame, not a cheaper kernel.
    // --compose-crop renders a 1:1 window at the centre: that is the shape a
    // panner actually runs at, and its move cost scales with the window rather
    // than with the image, which is the whole of §15's cache-hit budget.
    //
    // Two knobs turn a single cold sample into a steady-state one: reps, to take
    // a median instead of one number, and the tile cache, which strips the decode
    // out and leaves only the sampling stage -- that is what a panned 1:1 view
    // runs at, and it is the number to compare across kernel changes, whereas the
    // cold number is the honest end-to-end figure.
    if (!opts.compose_sizes.empty() || !opts.compose_crops.empty())
    {
        const double w = static_cast<double>(opts.width);
        const double h = static_cast<double>(opts.height);
        std::printf("\ncompose items: %ux%u, %u rep%s, %s\n", opts.width, opts.height,
            opts.compose_reps, opts.compose_reps == 1 ? "" : "s",
            opts.compose_cache ? "tile cache on (steady state)"
                               : "no cache (cold, decode included)");
        std::printf("%-10s %9s %9s %8s %6s %6s\n", "dst", "cpu ms", "gpu ms",
            "speedup", "frames", "worst");

        auto median_of = [](std::vector<double> samples) {
            if (samples.empty())
                return 0.0;
            std::sort(samples.begin(), samples.end());
            return samples[samples.size() / 2];
        };

        uint32_t request_id = 9210;

        // One frame with the GPU on, thrown away: it pays for the device, the PSO
        // and the D3DCompile, and with the cache on it also fills the cache.
        // Neither belongs to a steady-state number, and neither depends on the
        // frame size, so warming on the first item covers the rest.
        {
            Options warm = opts;
            const bool crop = opts.compose_sizes.empty();
            const auto first = crop ? opts.compose_crops.front()
                                    : opts.compose_sizes.front();
            warm.dst_width = first.first;
            warm.dst_height = first.second;
            warm.no_cache = !opts.compose_cache;
            const double src_x = crop ? std::floor((w - first.first) / 2.0) : 0.0;
            const double src_y = crop ? std::floor((h - first.second) / 2.0) : 0.0;
            _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "1");
            std::vector<uint8_t> warm_frame;
            RenderView(session, handle, warm, request_id++, src_x, src_y,
                crop ? static_cast<double>(first.first) : w,
                crop ? static_cast<double>(first.second) : h, warm_frame);
        }

        // crop == false renders the whole image into the frame; crop == true
        // renders a 1:1 window of that size, centred.
        auto measure_item = [&](uint32_t dw, uint32_t dh, bool crop) {
            Options item = opts;
            item.dst_width = dw;
            item.dst_height = dh;
            // With the cache on, the tiles survive between frames and a repeat
            // measures the sampling; with it off every frame also re-decodes,
            // which is why a repeat there is only worth it for the median.
            item.no_cache = !opts.compose_cache;
            const double src_x = crop ? std::floor((w - dw) / 2.0) : 0.0;
            const double src_y = crop ? std::floor((h - dh) / 2.0) : 0.0;
            const double src_w = crop ? static_cast<double>(dw) : w;
            const double src_h = crop ? static_cast<double>(dh) : h;

            _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "0");
            std::vector<double> cpu_ms;
            std::vector<double> cpu_decode_ms;
            ViewResult cpu_view;
            std::vector<uint8_t> cpu_frame;
            for (uint32_t r = 0; r < opts.compose_reps; ++r)
            {
                cpu_view = RenderView(session, handle, item, request_id++, src_x,
                    src_y, src_w, src_h, cpu_frame);
                if (cpu_view.status != IVP_STATUS_OK)
                    break;
                cpu_ms.push_back(static_cast<double>(cpu_view.micros) / 1000.0);
                cpu_decode_ms.push_back(
                    static_cast<double>(cpu_view.info.decode_us) / 1000.0);
            }

            _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "1");
            const imageloader::view_compose::Stats before =
                imageloader::view_compose::GetStats();
            std::vector<double> gpu_ms;
            std::vector<double> gpu_decode_ms;
            ViewResult gpu_view;
            std::vector<uint8_t> gpu_frame;
            for (uint32_t r = 0; r < opts.compose_reps; ++r)
            {
                gpu_view = RenderView(session, handle, item, request_id++, src_x,
                    src_y, src_w, src_h, gpu_frame);
                if (gpu_view.status != IVP_STATUS_OK)
                    break;
                gpu_ms.push_back(static_cast<double>(gpu_view.micros) / 1000.0);
                gpu_decode_ms.push_back(
                    static_cast<double>(gpu_view.info.decode_us) / 1000.0);
            }
            const imageloader::view_compose::Stats after =
                imageloader::view_compose::GetStats();

            int worst = 0;
            size_t differing = 0;
            // Where the mismatch sits, when there is one: a shift shows up as
            // "every row, every column", a level or atlas origin error shows up
            // as a band. Without this a byte count says nothing actionable.
            uint32_t first_x = 0;
            uint32_t first_y = 0;
            std::vector<uint8_t> row_hit(dh, 0);
            std::vector<uint8_t> col_hit(dw, 0);
            if (cpu_view.status == IVP_STATUS_OK &&
                gpu_view.status == IVP_STATUS_OK &&
                !cpu_frame.empty() && cpu_frame.size() == gpu_frame.size())
            {
                for (size_t i = 0; i < cpu_frame.size(); ++i)
                {
                    const int step = std::abs(static_cast<int>(cpu_frame[i]) -
                        static_cast<int>(gpu_frame[i]));
                    if (step == 0)
                        continue;
                    if (differing == 0)
                    {
                        const size_t pixel = i / 4u;
                        first_x = static_cast<uint32_t>(pixel % dw);
                        first_y = static_cast<uint32_t>(pixel / dw);
                    }
                    ++differing;
                    row_hit[static_cast<size_t>(i / 4u / dw)] = 1;
                    col_hit[static_cast<size_t>((i / 4u) % dw)] = 1;
                    worst = std::max(worst, step);
                }
            }
            else
            {
                ++failures;
                worst = -1;
                if (!cpu_view.error.empty() || !gpu_view.error.empty())
                {
                    std::printf("  view error: %s%s\n", cpu_view.error.c_str(),
                        gpu_view.error.c_str());
                }
            }
            // median_of took copies, so the samples survive: sorting them in place
            // makes front()/back() the spread the median came out of.
            std::sort(cpu_ms.begin(), cpu_ms.end());
            std::sort(gpu_ms.begin(), gpu_ms.end());
            const double cpu_dec = median_of(cpu_decode_ms);
            const double gpu_dec = median_of(gpu_decode_ms);
            const double cpu_med = median_of(cpu_ms);
            const double gpu_med = median_of(gpu_ms);
            char label[32] = {};
            std::snprintf(label, sizeof(label), "%ux%u%s", dw, dh,
                crop ? " crop" : " all");
            std::printf("%-10s %9.2f %9.2f %7.2fx %6llu %6d  (%zu B differ%s%s)\n",
                label, cpu_med, gpu_med, gpu_med > 0.0 ? cpu_med / gpu_med : 0.0,
                static_cast<unsigned long long>(after.frames - before.frames),
                worst, differing, after.fallbacks > before.fallbacks ? ", " : "",
                after.fallbacks > before.fallbacks ? "fell back" : "");
            if (differing != 0)
            {
                uint32_t rows = 0;
                uint32_t cols = 0;
                uint32_t col_lo = dw;
                uint32_t col_hi = 0;
                for (uint32_t c = 0; c < dw; ++c)
                {
                    if (col_hit[c] == 0)
                        continue;
                    ++cols;
                    col_lo = std::min(col_lo, c);
                    col_hi = std::max(col_hi, c);
                }
                for (uint8_t hit : row_hit)
                    rows += hit;
                std::printf("  diff: first at (%u,%u), %u/%u rows, %u/%u cols "
                            "touched, cols %u..%u\n",
                    first_x, first_y, rows, dh, cols, dw, col_lo, col_hi);
                // A one-pixel disagreement is either a rounding rule or a shift.
                // Comparing the two frames under candidate offsets says which,
                // and a shift of n pixels is the usual shape of an origin bug.
                for (int shift = -2; shift <= 2; ++shift)
                {
                    size_t moved = 0;
                    for (uint32_t y = 0; y < dh; ++y)
                    {
                        for (uint32_t x = 0; x < dw; ++x)
                        {
                            const long other = static_cast<long>(x) + shift;
                            if (other < 0 || other >= static_cast<long>(dw))
                                continue;
                            const size_t a =
                                (static_cast<size_t>(y) * dw + x) * 4u;
                            const size_t b =
                                (static_cast<size_t>(y) * dw +
                                    static_cast<uint32_t>(other)) * 4u;
                            for (size_t c = 0; c < 4; ++c)
                                if (cpu_frame[a + c] != gpu_frame[b + c])
                                    ++moved;
                        }
                    }
                    std::printf("  shift %+d: %zu B differ\n", shift, moved);
                }
                if (!opts.compose_dump.empty())
                {
                    std::string name = label;
                    for (char& ch : name)
                        if (ch == ' ')
                            ch = '_';
                    const std::string stem = opts.compose_dump + "\\" + name;
                    if (FILE* out = std::fopen((stem + "_cpu.raw").c_str(), "wb"))
                    {
                        std::fwrite(cpu_frame.data(), 1, cpu_frame.size(), out);
                        std::fclose(out);
                    }
                    if (FILE* out = std::fopen((stem + "_gpu.raw").c_str(), "wb"))
                    {
                        std::fwrite(gpu_frame.data(), 1, gpu_frame.size(), out);
                        std::fclose(out);
                    }
                    std::printf("  dumped %s_cpu.raw and _gpu.raw\n", stem.c_str());
                }
            }

            if (opts.compose_reps > 1 && !cpu_ms.empty() && !gpu_ms.empty())
                std::printf("  spread (n=%u): cpu %.2f .. %.2f, gpu %.2f .. %.2f ms\n",
                    opts.compose_reps, cpu_ms.front(), cpu_ms.back(), gpu_ms.front(),
                    gpu_ms.back());
            // decode_us is the tile-acquisition phase as the plugin reports it, so
            // the remainder is sampling; a negative remainder would mean the two
            // clocks disagree, hence the clamp rather than a signed number.
            std::printf("  split: cpu decode %.2f + sample %.2f, gpu decode %.2f + "
                        "sample %.2f ms\n",
                cpu_dec, std::max(0.0, cpu_med - cpu_dec), gpu_dec,
                std::max(0.0, gpu_med - gpu_dec));
        };

        for (const auto& size : opts.compose_sizes)
            measure_item(size.first, size.second, false);
        for (const auto& size : opts.compose_crops)
            measure_item(size.first, size.second, true);
        _putenv_s("IMAGELOADER_D3D12_GPU_VIEW", "");
    }

    {
        uint32_t queried = handle;
        IvpConfigBlob config{};
        config.kind = IVP_LOAD_CONFIG_INFO;
        config.size = sizeof(queried);
        config.data = &queried;
        IvpLoadInstanceDesc info{};
        IvpBuffer buffer[1] = {};
        buffer[0].desc.struct_size = sizeof(IvpBufferDesc);
        buffer[0].desc.role = IVP_ROLE_OUTPUT;
        buffer[0].desc.size = sizeof(info);
        buffer[0].data = &info;
        IvpInvokeResponse response{};
        if (Call(session, IVP_LOAD_INFO, config, buffer, 1, response, 9100) ==
            IVP_STATUS_OK)
        {
            std::printf(
                "instance: cache %.1f MiB / budget %.1f MiB, %llu hits, "
                "%llu misses, last view %u us\n",
                static_cast<double>(info.cpu_cache_bytes) / (1024.0 * 1024.0),
                static_cast<double>(info.cpu_budget_bytes) / (1024.0 * 1024.0),
                static_cast<unsigned long long>(info.cache_hits),
                static_cast<unsigned long long>(info.cache_misses),
                info.last_view_us);
        }
    }

    {
        IvpConfigBlob config{};
        config.kind = IVP_LOAD_CONFIG_CLOSE;
        config.size = sizeof(handle);
        config.data = &handle;
        IvpInvokeResponse response{};
        Call(session, IVP_LOAD_CLOSE, config, nullptr, 0, response, 9200);
    }

    // A second OPEN on the same file separates cold page-in from the plugin's own
    // index build; only the latter belongs to the loading path.
    {
        IvpLoadInstanceDesc again{};
        uint32_t again_handle = 0;
        const Clock::time_point start = Clock::now();
        if (Open(session, path, opts, again_handle, again, error))
        {
            const double warm_ms = std::chrono::duration<double, std::milli>(
                Clock::now() - start).count();
            std::printf("reopen (warm pages): %.2f ms\n", warm_ms);
            IvpConfigBlob config{};
            config.kind = IVP_LOAD_CONFIG_CLOSE;
            config.size = sizeof(again_handle);
            config.data = &again_handle;
            IvpInvokeResponse response{};
            Call(session, IVP_LOAD_CLOSE, config, nullptr, 0, response, 9300);
        }
    }

    if (!opts.keep && opts.file.empty())
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    if (failures != 0)
    {
        std::printf("\n%d failure(s)\n", failures);
        return 1;
    }
    std::printf("\nbench: OK\n");
    return 0;
}
