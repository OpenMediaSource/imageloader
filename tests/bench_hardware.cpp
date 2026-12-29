// Hardware tile benchmark (opt-in, not a CTest entry).
//
// One hardware HEVC block costs what the backend spends plus what the host
// spends copying it out. Three modes split that total, so a change to either
// side can be attributed instead of guessed (design §7.2.4/§7.2.6):
//
//   fresh    a new 33 MB tile every round -- the state before the recycle pool,
//            paying first-touch page faults on every block
//   warm     one tile reused with its metadata cleared -- scheme A: the recycle
//            pool hands a warm buffer to every decode
//   borrow   a transient tile plus one row copy into a warm host arena -- scheme
//            B end to end, i.e. exactly what READ_TILE does on a cache miss
//
// All three hash their pixels, so a speedup is only reported next to evidence
// that the bytes did not change. The hardware path is compared against libde265
// for scale. Sizes below 4K are meaningless here: the pool and the read-back
// borrow only matter once a block is tens of megabytes (AGENTS.md).
//
// Usage: imageloader_hw_bench <stream.265> <width> <height> [repeat] [threads]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "decoder_backend.h"
#include "decoder_d3d12.h"
#include "decoder_hevc_cpu.h"
#include "gpu_context.h"

namespace
{
    std::vector<uint8_t> ReadFile(const char* path)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
            return {};
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
            std::istreambuf_iterator<char>());
    }

    uint64_t Fnv1a(const uint8_t* data, size_t size)
    {
        uint64_t hash = 1469598103934665603ull;
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= data[i];
            hash *= 1099511628211ull;
        }
        return hash;
    }

    enum class Mode
    {
        Fresh,
        Warm,
        Borrow,
    };

    // Returns the mean milliseconds per block, or 0 when the backend refused.
    double MeasureMs(imageloader::IDecodeBackend& backend,
        const imageloader::DecodeBlockRequest& request, int repeat, Mode mode,
        imageloader::DecodedTile& last, std::string& error,
        std::vector<uint8_t>& arena)
    {
        const size_t bytes =
            static_cast<size_t>(request.width) * request.height * 4;
        if (mode != Mode::Fresh && arena.capacity() < bytes)
            arena.reserve(bytes);
        imageloader::DecodedTile reused;
        double total = 0.0;
        int ok = 0;
        for (int i = 0; i < repeat; ++i)
        {
            imageloader::DecodedTile fresh;
            imageloader::DecodedTile& tile =
                mode == Mode::Fresh ? fresh : reused;
            if (mode != Mode::Fresh)
                tile.ClearMeta();
            tile.transient = mode == Mode::Borrow;
            const auto start = std::chrono::steady_clock::now();
            const IvpStatus status = backend.DecodePixels(request, tile, error);
            if (status == IVP_STATUS_OK && mode == Mode::Borrow)
            {
                const uint8_t* src = tile.Data();
                if (src == nullptr)
                {
                    error = "transient decode returned no rows";
                    break;
                }
                std::memcpy(arena.data(), src, bytes);
            }
            const auto stop = std::chrono::steady_clock::now();
            const double ms =
                std::chrono::duration<double, std::milli>(stop - start).count();
            if (status != IVP_STATUS_OK)
                break;
            total += ms;
            ++ok;
            if (mode == Mode::Fresh)
                last = std::move(tile);
        }
        if (mode != Mode::Fresh)
            last = std::move(reused);
        return ok > 0 ? total / ok : 0.0;
    }

    void PrintMode(const char* label, double ms, uint64_t hash, double fresh_ms,
        const std::string& error)
    {
        std::printf("%s: %.2f ms/block", label, ms);
        if (ms > 0.0)
            std::printf(" (%.1f blocks/s)", 1000.0 / ms);
        if (fresh_ms > 0.0 && ms > 0.0)
            std::printf(", %+.0f%% vs fresh", (ms / fresh_ms - 1.0) * 100.0);
        std::printf(" fnv1a %016llx", static_cast<unsigned long long>(hash));
        if (!error.empty())
            std::printf(", error '%s'", error.c_str());
        std::printf("\n");
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc < 4)
    {
        std::printf("usage: %s <stream.265> <width> <height> [repeat] [threads]\n",
            argv[0]);
        return 1;
    }
    const char* path = argv[1];
    const int repeat = argc > 4 ? std::atoi(argv[4]) : 20;
    const int threads = argc > 5 ? std::atoi(argv[5]) : 0;
    const std::vector<uint8_t> bytes = ReadFile(path);
    if (bytes.empty())
    {
        std::printf("cannot read %s\n", path);
        return 1;
    }

    imageloader::DecodeBlockRequest request;
    request.codec = IVP_LOAD_CODEC_HEVC;
    request.data = bytes.data();
    request.size = bytes.size();
    request.width = static_cast<uint32_t>(std::atoi(argv[2]));
    request.height = static_cast<uint32_t>(std::atoi(argv[3]));
    request.target_format = IVP_FORMAT_RGBA8;
    const uint64_t block_bytes =
        static_cast<uint64_t>(request.width) * request.height * 4ull;

    std::printf("stream %s, %ux%u (%llu MB RGBA), %d repetitions\n", path,
        request.width, request.height,
        static_cast<unsigned long long>(block_bytes >> 20), repeat);
    if (block_bytes < 3840ull * 2160ull * 4ull)
        std::printf("note: below 4K this benchmark measures nothing useful "
                    "(AGENTS.md)\n");

    const std::shared_ptr<imageloader::IDecodeBackend> hardware =
        imageloader::CreateD3d12Backend();
    std::vector<uint8_t> arena;
    double fresh_ms = 0.0;
    if (hardware->SupportsPixels(IVP_LOAD_CODEC_HEVC))
    {
        imageloader::DecodedTile fresh_tile;
        std::string fresh_error;
        fresh_ms = MeasureMs(*hardware, request, repeat, Mode::Fresh, fresh_tile,
            fresh_error, arena);
        PrintMode("d3d12 fresh tile", fresh_ms,
            Fnv1a(fresh_tile.pixels.data(), fresh_tile.pixels.size()), 0.0,
            fresh_error);
        std::printf("  hw tile: %ux%u stride %u format %u bytes %zu\n",
            fresh_tile.width, fresh_tile.height, fresh_tile.stride,
            fresh_tile.format, fresh_tile.pixels.size());

        imageloader::DecodedTile warm_tile;
        std::string warm_error;
        const double warm_ms = MeasureMs(*hardware, request, repeat, Mode::Warm,
            warm_tile, warm_error, arena);
        PrintMode("d3d12 warm buffer", warm_ms,
            Fnv1a(warm_tile.pixels.data(), warm_tile.pixels.size()), fresh_ms,
            warm_error);

        arena.resize(static_cast<size_t>(block_bytes));
        imageloader::DecodedTile borrow_tile;
        std::string borrow_error;
        const double borrow_ms = MeasureMs(*hardware, request, repeat,
            Mode::Borrow, borrow_tile, borrow_error, arena);
        PrintMode("d3d12 borrow + host copy", borrow_ms,
            Fnv1a(arena.data(), arena.size()), fresh_ms, borrow_error);

        if (warm_ms > 0.0 && borrow_ms > 0.0 && fresh_ms > 0.0)
            std::printf("scheme A %.0f%% of fresh, scheme B %.0f%% of fresh\n",
                warm_ms / fresh_ms * 100.0, borrow_ms / fresh_ms * 100.0);

        if (threads > 1)
        {
            // The viewer decodes blocks from a worker pool, so throughput over
            // several workers is the number that matters there.
            std::vector<std::thread> workers;
            std::atomic<int> ok{0};
            std::mutex error_mutex;
            std::vector<std::string> failures;
            const auto start = std::chrono::steady_clock::now();
            for (int t = 0; t < threads; ++t)
            {
                workers.emplace_back([&]() {
                    for (int i = 0; i < repeat; ++i)
                    {
                        imageloader::DecodedTile tile;
                        std::string error;
                        if (hardware->DecodePixels(request, tile, error) ==
                            IVP_STATUS_OK)
                            ++ok;
                        else
                        {
                            std::lock_guard<std::mutex> lock(error_mutex);
                            if (failures.size() < 4)
                                failures.push_back(error);
                        }
                    }
                });
            }
            for (std::thread& worker : workers)
                worker.join();
            for (const std::string& failure : failures)
                std::printf("  failure: %s\n", failure.c_str());
            const auto stop = std::chrono::steady_clock::now();
            const double wall = std::chrono::duration<double, std::milli>(
                stop - start).count();
            const int done = ok.load();
            std::printf(
                "d3d12 x%d threads: %d blocks in %.0f ms -> %.1f blocks/s, "
                "%.2f ms/block effective\n",
                threads, done, wall, done > 0 ? done * 1000.0 / wall : 0.0,
                done > 0 ? wall / done : 0.0);
        }
    }
    else
        std::printf("d3d12: does not claim HEVC in this build\n");

    const std::shared_ptr<imageloader::IDecodeBackend> cpu =
        imageloader::CreateHevcCpuBackend();
    imageloader::DecodedTile cpu_tile;
    std::string cpu_error;
    const double cpu_ms = MeasureMs(*cpu, request, repeat, Mode::Fresh, cpu_tile,
        cpu_error, arena);
    PrintMode("libde265", cpu_ms,
        Fnv1a(cpu_tile.pixels.data(), cpu_tile.pixels.size()), 0.0, cpu_error);
    if (fresh_ms > 0.0 && cpu_ms > 0.0)
        std::printf("hardware is %.1fx the software decoder\n",
            cpu_ms / fresh_ms);

    std::printf("gpu: decodes %llu, warnings %u, peak bytes %llu, live bytes %llu\n",
        static_cast<unsigned long long>(imageloader::GpuContext::Instance().Decodes()),
        imageloader::GpuContext::Instance().WarningCount(),
        static_cast<unsigned long long>(imageloader::GpuContext::Instance().PeakBytes()),
        static_cast<unsigned long long>(imageloader::GpuContext::Instance().Bytes()));
    return 0;
}
