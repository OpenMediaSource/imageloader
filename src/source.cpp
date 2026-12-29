#include "source.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#include "decoder_backend.h"
#include "format_dicom.h"
#include "format_hevc.h"
#include "format_isobmff.h"
#include "format_jpeg2000.h"
#include "format_jpegxl.h"
#include "format_single.h"
#include "format_tiff.h"
#include "imageloader/loader_contract.h"
#include "tile_buffer_pool.h"
#ifdef IMAGELOADER_HAS_D3D12
#include "gpu_context.h"
#endif

namespace imageloader
{
    namespace
    {
        bool StartsWith(const uint8_t* data, size_t size, const uint8_t* sig,
            size_t sig_size)
        {
            return size >= sig_size && std::memcmp(data, sig, sig_size) == 0;
        }

        // A tile that starts life with a recycled pixel buffer, and gives it
        // back when the last reference dies (design §7.2.6). Only the tiles the
        // cache owns go through here; stack tiles in tests and format adapters
        // are plain objects.
        std::shared_ptr<DecodedTile> MakeTile()
        {
            DecodedTile* tile = new DecodedTile();
            tile->pixels = TileBufferPool::Instance().Take();
            return std::shared_ptr<DecodedTile>(tile, [](DecodedTile* dying) {
                if (dying->pixels.capacity() != 0)
                    TileBufferPool::Instance().Give(std::move(dying->pixels));
                delete dying;
            });
        }
    } // namespace

    Source::Source(std::unique_ptr<FormatAdapter> adapter, uint32_t container,
        uint32_t source_flags, uint64_t cpu_budget_bytes,
        std::shared_ptr<BackendSet> backends)
        : adapter_(std::move(adapter)), container_(container),
          source_flags_(source_flags), backends_(std::move(backends)),
          cache_(static_cast<size_t>(std::max<uint64_t>(
              kMinCacheBytes, cpu_budget_bytes)))
    {
    }

    IvpStatus Source::Open(const std::string& utf8_path,
        uint64_t cpu_budget_bytes, std::shared_ptr<Source>& out,
        std::string& error)
    {
        uint64_t file_size = 0;
        std::unique_ptr<FileReader> reader;
        if (!FileReader::Open(utf8_path, file_size, reader, error))
            return IVP_STATUS_IO_ERROR;
        if (file_size < 4)
        {
            error = "source file is too small to identify a container";
            return IVP_STATUS_UNSUPPORTED;
        }
        uint8_t head[132] = {};
        const size_t head_size = static_cast<size_t>(std::min<uint64_t>(
            file_size, sizeof(head)));
        if (!reader->ReadAt(0, head, head_size, error))
            return IVP_STATUS_IO_ERROR;

        std::shared_ptr<FileReader> shared(std::move(reader));
        std::unique_ptr<FormatAdapter> adapter;
        uint32_t container = IVP_LOAD_CONTAINER_UNKNOWN;
        IvpStatus status = IVP_STATUS_OK;
        // Created before the adapter because tiled formats decode through it and
        // only borrow the pointer; the Source keeps it alive afterwards.
        std::shared_ptr<BackendSet> backends = std::make_shared<BackendSet>();

        const bool tiff_le = StartsWith(head, head_size,
            reinterpret_cast<const uint8_t*>("II*\0"), 4);
        const bool tiff_be = StartsWith(head, head_size,
            reinterpret_cast<const uint8_t*>("MM\0*"), 4);
        const bool big_le = StartsWith(head, head_size,
            reinterpret_cast<const uint8_t*>("II+\0"), 4);
        const bool big_be = StartsWith(head, head_size,
            reinterpret_cast<const uint8_t*>("MM\0+"), 4);
        if (tiff_le || tiff_be || big_le || big_be)
        {
            status = CreateTiffAdapter(shared, backends.get(), adapter, error);
            if (status == IVP_STATUS_OK)
                container = (big_le || big_be) ? IVP_LOAD_CONTAINER_BIGTIFF
                                               : IVP_LOAD_CONTAINER_TIFF;
        }
        else if (StartsWith(head, head_size,
                     reinterpret_cast<const uint8_t*>("\xff\xd8\xff"), 3))
        {
            status = CreateSingleImageAdapter(shared, IVP_LOAD_CONTAINER_JPEG,
                adapter, error);
            container = IVP_LOAD_CONTAINER_JPEG;
        }
        else if (StartsWith(head, head_size,
                     reinterpret_cast<const uint8_t*>(
                         "\x89PNG\r\n\x1a\n"), 8))
        {
            status = CreateSingleImageAdapter(shared, IVP_LOAD_CONTAINER_PNG,
                adapter, error);
            container = IVP_LOAD_CONTAINER_PNG;
        }
        else if (StartsWith(head, head_size,
                     reinterpret_cast<const uint8_t*>("\x00\x00\x01"), 3) ||
            StartsWith(head, head_size,
                reinterpret_cast<const uint8_t*>("\x00\x00\x00\x01"), 4))
        {
            // Bare H.265/HEVC elementary stream: Annex B start code. The adapter
            // probes a bounded prefix for the SPS and refuses non-HEVC streams.
            status = CreateHevcAdapter(shared, backends.get(), adapter, error);
            container = IVP_LOAD_CONTAINER_UNKNOWN;
        }
        else if (StartsWith(head, head_size,
                     reinterpret_cast<const uint8_t*>(
                         "\x00\x00\x00\x0c\x6a\x50\x20\x20\x0d\x0a\x87\x0a"), 12) ||
            StartsWith(head, head_size,
                reinterpret_cast<const uint8_t*>("\xff\x4f\xff\x51"), 4))
        {
            // JP2 container or bare codestream: the adapter reads SIZ/COD and the
            // SOT index only, so PROBE reports the DWT resolution levels without
            // decoding a single code-block.
            status = CreateJpeg2000Adapter(shared, backends.get(), adapter, error);
            if (status == IVP_STATUS_OK)
                container = IVP_LOAD_CONTAINER_JPEG2000;
        }
        else if (StartsWith(head, head_size,
                     reinterpret_cast<const uint8_t*>("\xff\x0a"), 2) ||
            StartsWith(head, head_size,
                reinterpret_cast<const uint8_t*>(
                    "\x00\x00\x00\x0cJXL \x0d\x0a\x87\x0a"), 12))
        {
            // JPEG XL container or bare codestream: the adapter walks the boxes
            // and parses the SizeHeader only, so PROBE reports geometry without
            // decoding a group. Without a libjxl backend the tile path answers
            // UNSUPPORTED rather than pretending.
            status = CreateJpegXlAdapter(shared, backends.get(), adapter, error);
            if (status == IVP_STATUS_OK)
                container = IVP_LOAD_CONTAINER_JPEGXL;
        }
        else if (head_size >= 12 && std::memcmp(head + 4, "ftyp", 4) == 0)
        {
            status = CreateIsobmffAdapter(shared, backends.get(), adapter,
                error);
            if (status == IVP_STATUS_OK)
                container = adapter->Container();
        }
        else if (head_size >= 132 && std::memcmp(head + 128, "DICM", 4) == 0)
        {
            // DICOM Part 10: the magic sits behind a 128-byte preamble, so this is
            // the only branch whose probe reaches past the first bytes. The
            // contract has no DICOM container id (bare HEVC streams report UNKNOWN
            // for the same reason), and one file is one pyramid level.
            status = CreateDicomAdapter(shared, backends.get(), adapter, error);
        }
        else
        {
            error = "unrecognized image container";
            return IVP_STATUS_UNSUPPORTED;
        }

        if (status != IVP_STATUS_OK)
            return status;
        if (!adapter || adapter->LevelCount() == 0)
        {
            error = "source contains no readable image levels";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        const uint32_t flags = adapter->SourceFlags();
        out = std::make_shared<Source>(std::move(adapter), container, flags,
            cpu_budget_bytes, std::move(backends));
        return IVP_STATUS_OK;
    }

    IvpStatus Source::GetTile(uint32_t level, uint32_t tx, uint32_t ty,
        uint32_t format, uint64_t max_pixels, bool no_cache,
        std::shared_ptr<const DecodedTile>& out, bool& cache_hit,
        uint64_t& bytes_read, std::string& error,
        const std::function<bool()>& cancelled, bool pin)
    {
        return GetTileImpl(level, tx, ty, format, max_pixels, no_cache, false,
            out, cache_hit, bytes_read, error, cancelled, pin);
    }

    IvpStatus Source::GetTileTransient(uint32_t level, uint32_t tx,
        uint32_t ty, uint32_t format, uint64_t max_pixels,
        std::shared_ptr<const DecodedTile>& out, bool& cache_hit,
        uint64_t& bytes_read, std::string& error,
        const std::function<bool()>& cancelled)
    {
        return GetTileImpl(level, tx, ty, format, max_pixels, false, true, out,
            cache_hit, bytes_read, error, cancelled, false);
    }

    IvpStatus Source::GetTileImpl(uint32_t level, uint32_t tx, uint32_t ty,
        uint32_t format, uint64_t max_pixels, bool no_cache, bool transient,
        std::shared_ptr<const DecodedTile>& out, bool& cache_hit,
        uint64_t& bytes_read, std::string& error,
        const std::function<bool()>& cancelled, bool pin)
    {
        bytes_read = 0;
        cache_hit = false;
        if (cancelled && cancelled())
        {
            error = "request cancelled";
            return IVP_STATUS_CANCELLED;
        }
        // No lock here: GetTile is called from pool workers, and every mutable
        // part (cache, file reader, per-format index) locks itself. Two workers
        // racing on the same tile may decode it twice; the cache keeps the last
        // one and both callers receive identical pixels.
        if (level >= adapter_->LevelCount())
        {
            error = "level index out of range";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        const LevelInfo& info = adapter_->Level(level);
        const uint32_t key_format = format == IVP_FORMAT_UNKNOWN ? info.format
                                                                  : format;
        TileKey key{level, tx, ty, key_format};
        if (!no_cache)
        {
            std::shared_ptr<const DecodedTile> cached;
            if (cache_.Get(key, cached))
            {
                cache_hit = true;
                ++cache_hits_;
                if (pin)
                    cache_.Pin(key);
                out = std::move(cached);
                return IVP_STATUS_OK;
            }
        }
        ++cache_misses_;
        std::shared_ptr<DecodedTile> tile = MakeTile();
        tile->transient = transient;
        const auto start = std::chrono::steady_clock::now();
        const IvpStatus status = adapter_->DecodeTile(level, tx, ty, format,
            max_pixels, *tile, error);
        const auto end = std::chrono::steady_clock::now();
        const uint64_t us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
        last_decode_us_.store(us > UINT32_MAX ? UINT32_MAX
                                              : static_cast<uint32_t>(us));
        if (status != IVP_STATUS_OK)
            return status;
        if (cancelled && cancelled())
        {
            error = "request cancelled";
            return IVP_STATUS_CANCELLED;
        }
        bytes_read = tile->source_bytes;
        {
            // Peak accounting for INFO: a decode holds the compressed block and
            // the decoded pixels at the same time.
            const uint64_t touched = tile->source_bytes + tile->Bytes();
            uint64_t seen = peak_decode_bytes_.load(std::memory_order_relaxed);
            while (touched > seen &&
                !peak_decode_bytes_.compare_exchange_weak(seen, touched,
                    std::memory_order_relaxed))
            {
            }
        }
        // A borrowed tile may only leave this function to a caller that reads it
        // once; everything else (the cache, the sampler) needs owned pixels, so
        // the single copy happens here rather than at every reader. A transient
        // miss is never admitted either: the cache would then hand the borrowed
        // read-back to the sampler, which reads it at PCIe speed. A transient
        // *hit* returned above, from the cache, and stays owned.
        const bool keep_borrowed = transient;
        if (!keep_borrowed && !tile->Owned())
            tile->Materialize();
        if (!keep_borrowed)
        {
            cache_.Put(key, tile, !no_cache);
            if (pin)
                cache_.Pin(key);
        }
        out = std::move(tile);
        return IVP_STATUS_OK;
    }

    SourceStats Source::Stats() const
    {
        SourceStats s;
        s.cache_hits = cache_hits_.load();
        s.cache_misses = cache_misses_.load();
        s.hardware_fallbacks = backends_->Fallbacks();
        s.last_backend = backends_->LastBackend();
        s.last_decode_us = last_decode_us_.load();
        s.last_view_us = last_view_us_.load();
        s.cache_bytes = cache_.UsedBytes();
        s.cache_budget_bytes = cache_.BudgetBytes();
        s.cpu_peak_bytes = static_cast<uint64_t>(cache_.PeakBytes()) +
            peak_decode_bytes_.load(std::memory_order_relaxed);
#ifdef IMAGELOADER_HAS_D3D12
        s.gpu_peak_bytes = GpuContext::Instance().PeakBytes();
#endif
        return s;
    }

    void Source::UnpinTiles(const std::vector<TileKey>& keys)
    {
        for (const TileKey& key : keys)
            cache_.Unpin(key);
    }

    void Source::SetCpuBudget(uint64_t bytes)
    {
        cache_.SetBudget(static_cast<size_t>(
            std::max<uint64_t>(kMinCacheBytes, bytes)));
    }

    void Source::SetLastViewUs(uint64_t us)
    {
        last_view_us_.store(us > UINT32_MAX ? UINT32_MAX
                                            : static_cast<uint32_t>(us));
    }
} // namespace imageloader
