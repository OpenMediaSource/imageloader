// Copyright (c) 2026 Open Media Source
// SPDX-License-Identifier: MIT
//
// Recycling for decoded-tile pixel buffers.
//
// A hardware block hands back a 33 MB RGBA buffer for every 4K tile. Allocating
// that from scratch each time costs about half of the copy that fills it: the
// fresh pages are faulted in while the copy runs (measured 7~9 ms against
// 3.95 ms into a warm buffer, design §7.2.6). Keeping the last two buffers alive
// lets the next tile reuse them, so the plugin pays for the pages once instead
// of once per tile.
//
// The pool is deliberately tiny and lossy: it is a cache of memory, not a
// requirement. Running out of slots, or a buffer larger than the cap, simply
// means the next tile allocates as before. `IMAGELOADER_TILE_POOL_MB` caps the
// resident bytes (default 2 x kMaxBufferBytes; 0 turns recycling off), because
// this memory is scratch the host budget does not see.

#ifndef IMAGELOADER_TILE_BUFFER_POOL_H
#define IMAGELOADER_TILE_BUFFER_POOL_H

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace imageloader
{
    class TileBufferPool
    {
    public:
        // Two slots, so a tile being filled and the tile the caller is still
        // reading do not fight over one buffer (the caller picked this cap).
        static constexpr size_t kSlots = 2;
        // Anything bigger than this is not worth pinning for a decoder tile;
        // the largest block the contract allows is 256 MiB, and a buffer that
        // came from one such request would otherwise hold that memory forever.
        static constexpr size_t kMaxBufferBytes = 64ull * 1024ull * 1024ull;
        // Resident ceiling with the default slots: two buffers of the largest
        // block that fits, i.e. the 2 x 33 MB the recycle was sized for.
        static constexpr size_t kMaxTotalBytes = kMaxBufferBytes * kSlots;

        static TileBufferPool& Instance()
        {
            static TileBufferPool pool;
            return pool;
        }

        // Hands out a warm buffer (empty when the pool has none). The capacity
        // is what matters: a caller that resizes to the same size then writes
        // into pages that are already mapped.
        std::vector<uint8_t> Take()
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (slots_.empty())
                return {};
            std::vector<uint8_t> buffer = std::move(slots_.back());
            slots_.pop_back();
            bytes_ -= buffer.capacity();
            ++taken_;
            // Size zero, capacity intact: the caller must fill it (and a tile
            // that only ever holds a recycled buffer doesn't look decoded).
            buffer.clear();
            return buffer;
        }

        // Takes a buffer back, dropping it when the pool is full or the buffer
        // is larger than the cap.
        void Give(std::vector<uint8_t>&& buffer)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (buffer.capacity() == 0)
                return;
            if (buffer.capacity() > kMaxBufferBytes ||
                slots_.size() >= kSlots ||
                bytes_ + buffer.capacity() > limit_bytes_)
            {
                ++dropped_;
                return;
            }
            bytes_ += buffer.capacity();
            slots_.push_back(std::move(buffer));
            ++given_;
        }

        size_t Slots() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return slots_.size();
        }

        uint64_t Bytes() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return bytes_;
        }

        // Resident ceiling actually in force: kMaxTotalBytes unless the operator
        // set IMAGELOADER_TILE_POOL_MB (0 disables the recycle entirely).
        size_t LimitBytes() const { return limit_bytes_; }

        // Test-only counters: how often the recycle actually helped.
        uint64_t Taken() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return taken_;
        }

        uint64_t Given() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return given_;
        }

        uint64_t Dropped() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return dropped_;
        }

        // Drops everything (tests, and a way to release the memory on request).
        void Clear()
        {
            std::lock_guard<std::mutex> lock(mutex_);
            slots_.clear();
            bytes_ = 0;
        }

    private:
        TileBufferPool() : limit_bytes_(ReadLimitBytes()) {}

        // The resident ceiling comes from the environment so a run can trade the
        // recycle away for memory without a rebuild; the value is latched once,
        // before any thread can hand a buffer in.
        static size_t ReadLimitBytes()
        {
            const char* text = std::getenv("IMAGELOADER_TILE_POOL_MB");
            if (text == nullptr || text[0] == '\0')
                return kMaxTotalBytes;
            const long megabytes = std::strtol(text, nullptr, 10);
            if (megabytes <= 0)
                return 0;
            const uint64_t bytes = static_cast<uint64_t>(megabytes) *
                (1024ull * 1024ull);
            return bytes > kMaxTotalBytes ? kMaxTotalBytes
                                          : static_cast<size_t>(bytes);
        }

        mutable std::mutex mutex_;
        const size_t limit_bytes_;
        std::vector<std::vector<uint8_t>> slots_;
        uint64_t bytes_ = 0;
        uint64_t taken_ = 0;
        uint64_t given_ = 0;
        uint64_t dropped_ = 0;
    };
} // namespace imageloader

#endif // IMAGELOADER_TILE_BUFFER_POOL_H
