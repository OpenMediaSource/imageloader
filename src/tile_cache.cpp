#include "tile_cache.h"

#include <algorithm>

namespace imageloader
{
    TileCache::TileCache(size_t budget_bytes) : budget_(budget_bytes) {}

    size_t TileCache::BudgetBytes() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return budget_;
    }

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
        if (it->pins != 0)
        {
            const size_t pinned = static_cast<size_t>(it->pins) * it->bytes;
            pinned_ = pinned > pinned_ ? 0 : pinned_ - pinned;
        }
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

    bool TileCache::MakeRoom(size_t bytes)
    {
        // Walk the LRU tail for a victim nobody protects. Pinned entries are
        // skipped rather than moved, so repeated overflow cannot reorder the LRU
        // away from the access pattern that produced it. When everything left is
        // pinned the loop gives up and Put overflows by the pinned working set,
        // which is exactly the set the host is about to sample.
        for (auto it = lru_.end(); it != lru_.begin() && used_ + bytes > budget_;)
        {
            auto victim = std::prev(it);
            if (victim->pins != 0)
            {
                it = victim;
                continue;
            }
            Erase(victim);
        }
        return used_ + bytes <= budget_;
    }

    void TileCache::Put(const TileKey& key,
        const std::shared_ptr<const DecodedTile>& tile, bool allow_cache)
    {
        if (!allow_cache || !tile)
            return;
        const size_t bytes = tile->pixels.size();
        if (bytes == 0)
            return;

        std::lock_guard<std::mutex> lock(mutex_);
        if (budget_ == 0 || bytes > budget_ / 8u)
            return;
        auto existing = map_.find(key);
        if (existing != map_.end())
            Erase(existing->second);
        MakeRoom(bytes);
        lru_.push_front(Entry{key, tile, bytes, 0});
        map_.emplace(key, lru_.begin());
        used_ += bytes;
        if (used_ > peak_)
            peak_ = used_;
    }

    void TileCache::Pin(const TileKey& key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = map_.find(key);
        if (it == map_.end())
            return;
        Entry& entry = *it->second;
        if (entry.pins == 0)
            pinned_ += entry.bytes;
        ++entry.pins;
        lru_.splice(lru_.begin(), lru_, it->second);
    }

    void TileCache::Unpin(const TileKey& key)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = map_.find(key);
        if (it == map_.end())
            return;
        Entry& entry = *it->second;
        if (entry.pins == 0)
            return;
        --entry.pins;
        if (entry.pins == 0)
            pinned_ = entry.bytes > pinned_ ? 0 : pinned_ - entry.bytes;
    }

    size_t TileCache::PinnedBytes() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return pinned_;
    }

    void TileCache::SetBudget(size_t bytes)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        budget_ = bytes;
        // The host statement wins over pins: the contract promises
        // cpu_cache_bytes <= budget once this returns.
        while (!lru_.empty() && used_ > budget_)
            Erase(std::prev(lru_.end()));
    }

    size_t TileCache::PeakBytes() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return peak_;
    }

    void TileCache::Clear()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lru_.clear();
        map_.clear();
        used_ = 0;
        pinned_ = 0;
    }
} // namespace imageloader
