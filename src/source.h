#ifndef IMAGELOADER_SOURCE_H
#define IMAGELOADER_SOURCE_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "image_types.h"
#include "tile_cache.h"

namespace imageloader
{
    struct SourceStats
    {
        uint64_t cache_hits = 0;
        uint64_t cache_misses = 0;
        uint64_t hardware_fallbacks = 0;
        uint32_t last_decode_us = 0;
        uint32_t last_view_us = 0;
        uint64_t cache_bytes = 0;
        uint64_t cache_budget_bytes = 0;
    };

    class Source
    {
    public:
        static IvpStatus Open(const std::string& utf8_path,
            std::shared_ptr<Source>& out, std::string& error);
        Source(std::unique_ptr<FormatAdapter> adapter, uint32_t container,
            uint32_t source_flags);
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

    private:
        std::unique_ptr<FormatAdapter> adapter_;
        uint32_t container_ = 0;
        uint32_t source_flags_ = 0;
        TileCache cache_;
        std::atomic<uint64_t> cache_hits_{0};
        std::atomic<uint64_t> cache_misses_{0};
        std::atomic<uint64_t> hardware_fallbacks_{0};
        std::atomic<uint32_t> last_decode_us_{0};
        std::atomic<uint32_t> last_view_us_{0};
    };
} // namespace imageloader

#endif // IMAGELOADER_SOURCE_H
