#ifndef IMAGELOADER_SOURCE_H
#define IMAGELOADER_SOURCE_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "image_types.h"
#include "backend_select.h"
#include "tile_cache.h"

namespace imageloader
{
    struct SourceStats
    {
        uint64_t cache_hits = 0;
        uint64_t cache_misses = 0;
        uint64_t hardware_fallbacks = 0;
        // IVP_LOAD_BACKEND_* that served the last successful block decode; CPU on
        // a fresh source, because the reference path always exists.
        uint32_t last_backend = IVP_LOAD_BACKEND_CPU;
        uint32_t last_decode_us = 0;
        uint32_t last_view_us = 0;
        uint64_t cache_bytes = 0;
        uint64_t cache_budget_bytes = 0;
        // Peak cache occupancy plus the largest decode scratch seen, which is the
        // closest the plugin can report to a real CPU peak without instrumenting
        // every decoder allocation.
        uint64_t cpu_peak_bytes = 0;
    };

    class Source
    {
    public:
        // `cpu_budget_bytes` is only clamped up to kMinCacheBytes: the host's
        // number is a statement of what it can spare, and INFO echoes what the
        // plugin actually took.
        static IvpStatus Open(const std::string& utf8_path,
            uint64_t cpu_budget_bytes, std::shared_ptr<Source>& out,
            std::string& error);
        Source(std::unique_ptr<FormatAdapter> adapter, uint32_t container,
            uint32_t source_flags, uint64_t cpu_budget_bytes,
            std::shared_ptr<BackendSet> backends);
        ~Source() = default;

        Source(const Source&) = delete;
        Source& operator=(const Source&) = delete;

        uint32_t Container() const { return container_; }
        uint32_t SourceFlags() const { return source_flags_; }
        uint32_t LevelCount() const { return adapter_->LevelCount(); }
        const LevelInfo& Level(uint32_t index) const { return adapter_->Level(index); }
        bool IsSingleBlock() const { return adapter_->IsSingleBlock(); }
        const char* FormatName() const { return adapter_->FormatName(); }
        uint64_t FileSize() const { return adapter_->FileSize(); }
        uint64_t Width() const { return adapter_->Level(0).width; }
        uint64_t Height() const { return adapter_->Level(0).height; }
        uint64_t PixelCount() const
        {
            return static_cast<uint64_t>(adapter_->Level(0).width) *
                adapter_->Level(0).height;
        }
        bool HasNativePyramid() const
        {
            return adapter_->LevelCount() > 1;
        }

        // Thread-safe: the tile cache, the file reader and each format adapter
        // guard their own mutable state, so several pool workers may decode
        // different tiles of the same source concurrently.
        IvpStatus GetTile(uint32_t level, uint32_t tx, uint32_t ty,
            uint32_t format, uint64_t max_pixels, bool no_cache,
            std::shared_ptr<const DecodedTile>& out, bool& cache_hit,
            uint64_t& bytes_read, std::string& error,
            const std::function<bool()>& cancelled);

        SourceStats Stats() const;
        void SetLastViewUs(uint64_t us);

        // IVP_LOAD_SET_BUDGET / OPEN. Clamped to kMinCacheBytes; shrinking evicts
        // before returning, so Stats().cache_bytes respects the new budget.
        void SetCpuBudget(uint64_t bytes);
        uint64_t CpuBudget() const { return cache_.BudgetBytes(); }

        // Session-level decode preference (IvpLoad*Request.preferred_backend).
        // The set keeps CPU as the last resort, so AUTO is always decodable.
        void SetPreferredBackend(uint32_t backend) { backends_->SetPreferred(backend); }
        uint32_t LastBackend() const { return backends_->LastBackend(); }
        // True when a backend that runs on the GPU is registered; INFO turns this
        // into IVP_LOAD_CAP_HARDWARE_DECODE instead of assuming a build has one.
        bool HasHardwareBackend() const
        {
            return backends_->HasKind(IVP_LOAD_BACKEND_HARDWARE) ||
                backends_->HasKind(IVP_LOAD_BACKEND_GPU_COMPUTE);
        }

    private:
        std::unique_ptr<FormatAdapter> adapter_;
        uint32_t container_ = 0;
        uint32_t source_flags_ = 0;
        std::shared_ptr<BackendSet> backends_;
        TileCache cache_;
        std::atomic<uint64_t> cache_hits_{0};
        std::atomic<uint64_t> cache_misses_{0};
        std::atomic<uint32_t> last_decode_us_{0};
        std::atomic<uint32_t> last_view_us_{0};
        std::atomic<uint64_t> peak_decode_bytes_{0};
    };
} // namespace imageloader

#endif // IMAGELOADER_SOURCE_H
