#ifndef IMAGELOADER_TILE_CACHE_H
#define IMAGELOADER_TILE_CACHE_H

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "image_types.h"

namespace imageloader
{
    struct TileKey
    {
        uint32_t level = 0;
        uint32_t tx = 0;
        uint32_t ty = 0;
        uint32_t format = 0;

        bool operator==(const TileKey& other) const
        {
            return level == other.level && tx == other.tx && ty == other.ty &&
                format == other.format;
        }
    };

    struct TileKeyHash
    {
        size_t operator()(const TileKey& k) const noexcept
        {
            uint64_t h = 1469598103934665603ull;
            const uint32_t values[4] = {k.level, k.tx, k.ty, k.format};
            for (uint32_t v : values)
            {
                h ^= v;
                h *= 1099511628211ull;
            }
            return static_cast<size_t>(h);
        }
    };

    class TileCache
    {
    public:
        explicit TileCache(size_t budget_bytes);
        ~TileCache() = default;

        TileCache(const TileCache&) = delete;
        TileCache& operator=(const TileCache&) = delete;

        bool Get(const TileKey& key, std::shared_ptr<const DecodedTile>& out);
        void Put(const TileKey& key, const std::shared_ptr<const DecodedTile>& tile,
            bool allow_cache);
        void Clear();

        // Applies a host budget. Shrinking evicts immediately, in LRU order, so
        // UsedBytes() never exceeds the new budget once this returns.
        void SetBudget(size_t bytes);

        size_t BudgetBytes() const;
        size_t UsedBytes() const;
        // High-water mark of UsedBytes(); INFO reports it as part of the peak.
        size_t PeakBytes() const;

    private:
        struct Entry
        {
            TileKey key;
            std::shared_ptr<const DecodedTile> tile;
            size_t bytes = 0;
        };

        void Erase(std::list<Entry>::iterator it);

        size_t budget_ = 0;
        size_t used_ = 0;
        size_t peak_ = 0;
        mutable std::mutex mutex_;
        std::list<Entry> lru_;
        std::unordered_map<TileKey, std::list<Entry>::iterator, TileKeyHash> map_;
    };
} // namespace imageloader

#endif // IMAGELOADER_TILE_CACHE_H
