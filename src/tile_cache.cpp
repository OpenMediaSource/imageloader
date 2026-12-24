#include "tile_cache.h"

#include <algorithm>

namespace imageloader
{
    TileCache::TileCache(size_t budget_bytes) : budget_(budget_bytes) {}

    size_t TileCache::UsedBytes() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return used_;
    }

    void TileCache::Erase(std::list<Entry>::iterator it)
    {
        if (it->bytes > used_)
            used_ = 0;
        else
            used_ -= it->bytes;
        map_.erase(it->key);
        lru_.erase(it);
    }

    bool TileCache::Get(const TileKey& key,
        std::shared_ptr<const DecodedTile>& out)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = map_.find(key);
        if (it == map_.end())
            return false;
        lru_.splice(lru_.begin(), lru_, it->second);
        out = it->second->tile;
        return true;
    }

    void TileCache::Put(const TileKey& key,
        const std::shared_ptr<const DecodedTile>& tile, bool allow_cache)
    {
        if (!allow_cache || !tile)
            return;
        const size_t bytes = tile->pixels.size();
        if (bytes == 0 || budget_ == 0)
            return;
        if (bytes > budget_ / 8u)
            return;

        std::lock_guard<std::mutex> lock(mutex_);
        auto existing = map_.find(key);
        if (existing != map_.end())
            Erase(existing->second);
        while (!lru_.empty() && used_ + bytes > budget_)
            Erase(std::prev(lru_.end()));
        lru_.push_front(Entry{key, tile, bytes});
        map_.emplace(key, lru_.begin());
        used_ += bytes;
    }

    void TileCache::Clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lru_.clear();
        map_.clear();
        used_ = 0;
    }
} // namespace imageloader
