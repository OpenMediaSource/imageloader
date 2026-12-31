#include "loader_session.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstring>
#include <exception>
#include <new>
#include <utility>
#include <vector>

#include "imageloader/loader_contract.h"
#include "loader_contract_names.h"
#include "pixel_format.h"
#include "view_renderer.h"

namespace imageloader
{
    namespace
    {
        constexpr uint64_t kMaxTilePayloadBytes = 256ull * 1024ull * 1024ull;
        constexpr uint32_t kMaxPrefetchItems = 4096;
        // PREFETCH is a hint, so its queue stays well below the tile cache: the
        // decoded bytes land in the cache and the pending estimate only bounds
        // work that is still in flight. Derived from the handle's budget (design
        // §10: a quarter of it) so a host-shrunk cache cannot end up smaller than
        // the queue that feeds it, with a small floor for tiny budgets.
        constexpr uint64_t kMinPrefetchBudgetBytes = 8ull * 1024ull * 1024ull;

        uint64_t PrefetchBudgetFor(uint64_t cpu_budget_bytes)
        {
            return std::max<uint64_t>(kMinPrefetchBudgetBytes,
                cpu_budget_bytes / 4u);
        }

        void CopyError(IvpInvokeResponse& response, const std::string& text)
        {
            std::strncpy(response.error_text, text.c_str(), IVP_MAX_ERROR_TEXT - 1);
            response.error_text[IVP_MAX_ERROR_TEXT - 1] = '\0';
        }

        void SetOk(IvpInvokeResponse& response)
        {
            response.status = static_cast<uint32_t>(IVP_STATUS_OK);
            response.error_text[0] = '\0';
        }

        int FindRoleIndex(const IvpInvokeRequest& request, uint32_t role,
            uint32_t ordinal)
        {
            if (request.buffers == nullptr)
                return -1;
            uint32_t seen = 0;
            for (uint32_t i = 0; i < request.buffer_count; ++i)
            {
                if (request.buffers[i].desc.role != role)
                    continue;
                if (seen == ordinal)
                    return static_cast<int>(i);
                ++seen;
            }
            return -1;
        }

        IvpBuffer* BufferAt(IvpInvokeRequest const& request,
            IvpInvokeResponse& response, int index)
        {
            if (index < 0)
                return nullptr;
            if (response.buffers != nullptr &&
                static_cast<uint32_t>(index) < response.buffer_count)
            {
                return &response.buffers[index];
            }
            if (request.buffers != nullptr &&
                static_cast<uint32_t>(index) < request.buffer_count)
            {
                return const_cast<IvpBuffer*>(&request.buffers[index]);
            }
            return nullptr;
        }

        IvpBuffer* OutputBuffer(const IvpInvokeRequest& request,
            IvpInvokeResponse& response, uint32_t ordinal)
        {
            return BufferAt(request, response,
                FindRoleIndex(request, IVP_ROLE_OUTPUT, ordinal));
        }

        int32_t ToI32(uint64_t value)
        {
            return value > static_cast<uint64_t>(INT32_MAX)
                ? INT32_MAX
                : static_cast<int32_t>(value);
        }

        void SetBufferDesc(IvpBuffer& buffer, uint64_t size_bytes,
            uint32_t width, uint32_t height, uint32_t channels, uint32_t stride,
            uint32_t format)
        {
            IvpBufferDesc& desc = buffer.desc;
            desc.struct_size = sizeof(IvpBufferDesc);
            desc.format = format;
            desc.width = ToI32(width);
            desc.height = ToI32(height);
            desc.channels = static_cast<int32_t>(channels);
            desc.stride = ToI32(stride);
            desc.size = size_bytes;
        }

        bool ReadPath(const IvpInvokeRequest& request, std::string& path,
            std::string& error)
        {
            const int index = FindRoleIndex(request, IVP_ROLE_INPUT, 0);
            if (index < 0)
            {
                error = "missing input path buffer";
                return false;
            }
            const IvpBuffer& buffer = request.buffers[index];
            if (buffer.data == nullptr || buffer.desc.size == 0)
            {
                error = "input path buffer is empty";
                return false;
            }
            if (buffer.desc.size > 1024u * 1024u)
            {
                error = "input path is too long";
                return false;
            }
            path.assign(static_cast<const char*>(buffer.data),
                static_cast<size_t>(buffer.desc.size));
            if (path.find('\0') != std::string::npos)
            {
                error = "input path contains an embedded NUL";
                return false;
            }
            return true;
        }

        template <typename T>
        bool ReadConfigStruct(const IvpInvokeRequest& request,
            uint32_t expected_kind, T& out, std::string& error)
        {
            if (request.config.data == nullptr ||
                request.config.size < sizeof(T))
            {
                error = "config blob is too small";
                return false;
            }
            if (request.config.kind != expected_kind)
            {
                error = "unexpected config kind";
                return false;
            }
            std::memcpy(&out, request.config.data, sizeof(T));
            if (out.struct_size < sizeof(T))
            {
                error = "config struct_size is too small";
                return false;
            }
            return true;
        }

        bool ExtractHandle(const IvpConfigBlob& blob, uint32_t expected_kind,
            uint32_t& handle, std::string& error)
        {
            if (blob.kind != expected_kind)
            {
                error = "unexpected config kind";
                return false;
            }
            if (blob.data == nullptr || blob.size < 4)
            {
                error = "config blob does not carry a handle";
                return false;
            }
            uint32_t first = 0;
            std::memcpy(&first, blob.data, 4);
            uint32_t value = first;
            if (blob.size >= 8)
            {
                uint32_t second = 0;
                std::memcpy(&second, static_cast<const uint8_t*>(blob.data) + 4, 4);
                if (first >= 8 && first <= blob.size && (first % 4u) == 0 &&
                    second != 0)
                {
                    value = second;
                }
            }
            if (value == 0)
            {
                error = "invalid zero handle";
                return false;
            }
            handle = value;
            return true;
        }

        void FillInstanceDesc(IvpLoadInstanceDesc& desc, uint32_t handle,
            const Source& source, uint64_t gpu_budget_bytes)
        {
            const SourceStats stats = source.Stats();
            desc = IvpLoadInstanceDesc{};
            desc.struct_size = sizeof(IvpLoadInstanceDesc);
            desc.contract_version = IVP_LOAD_CONTRACT_VERSION;
            desc.handle = handle;
            desc.capabilities = IVP_LOAD_CAP_VIEW_SAMPLE |
                IVP_LOAD_CAP_SHARED_OUTPUT | IVP_LOAD_CAP_HOST_BUDGET;
            // Derived from what is actually registered, so a CPU-only build never
            // claims hardware the host would then wait for.
            if (source.HasHardwareBackend())
                desc.capabilities |= IVP_LOAD_CAP_HARDWARE_DECODE;
            if (source.HasNativePyramid())
                desc.capabilities |= IVP_LOAD_CAP_NATIVE_PYRAMID;
            desc.backend_active = stats.last_backend;
            desc.flags = 0;
            desc.reserved = 0;
            desc.width = source.Width();
            desc.height = source.Height();
            desc.pixel_count = source.PixelCount();
            desc.cpu_budget_bytes = stats.cache_budget_bytes;
            desc.gpu_budget_bytes = gpu_budget_bytes;
            desc.cpu_cache_bytes = stats.cache_bytes;
            desc.gpu_cache_bytes = 0;
            desc.cache_hits = stats.cache_hits;
            desc.cache_misses = stats.cache_misses;
            desc.hardware_fallbacks = stats.hardware_fallbacks;
            desc.last_decode_us = stats.last_decode_us;
            desc.last_view_us = stats.last_view_us;
            desc.cpu_peak_bytes = stats.cpu_peak_bytes;
            // Filled by the hardware backend's accounting; zero in a CPU-only
            // build and on a machine whose backend never became available.
            desc.gpu_peak_bytes = stats.gpu_peak_bytes;
        }

        // OPEN may carry an IvpLoadOpenRequest; an empty config keeps the
        // defaults, which is what a host built against contract v2 sends.
        bool ReadOpenRequest(const IvpInvokeRequest& request,
            uint64_t& cpu_budget_bytes, uint64_t& gpu_budget_bytes,
            std::string& error)
        {
            cpu_budget_bytes = kDefaultCacheBytes;
            gpu_budget_bytes = 0;
            if (request.config.data == nullptr ||
                request.config.size < sizeof(IvpLoadOpenRequest))
                return true;
            IvpLoadOpenRequest open_req{};
            std::memcpy(&open_req, request.config.data, sizeof(open_req));
            if (open_req.struct_size < sizeof(IvpLoadOpenRequest))
            {
                error = "OPEN config struct_size is too small";
                return false;
            }
            if (open_req.flags != 0)
            {
                error = "OPEN config flags must be zero";
                return false;
            }
            if (open_req.cpu_budget_bytes != 0)
                cpu_budget_bytes = open_req.cpu_budget_bytes;
            gpu_budget_bytes = open_req.gpu_budget_bytes;
            return true;
        }

        void FillLevelDesc(IvpLoadLevelDesc& desc, const LevelInfo& level)
        {
            desc = IvpLoadLevelDesc{};
            desc.struct_size = sizeof(IvpLoadLevelDesc);
            desc.width = level.width;
            desc.height = level.height;
            desc.tile_width = level.tile_width;
            desc.tile_height = level.tile_height;
            desc.tiles_x = level.tiles_x;
            desc.tiles_y = level.tiles_y;
            desc.format = level.format;
            desc.compression = level.compression;
            desc.codec_profile = level.codec_profile;
            desc.flags = level.flags;
        }
    } // namespace

    void CancelState::Cancel(uint32_t requestId)
    {
        if (requestId == 0)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (ids_.size() >= 1024)
            ids_.clear();
        ids_.insert(requestId);
    }

    void CancelState::Finish(uint32_t requestId)
    {
        if (requestId == 0)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        ids_.erase(requestId);
    }

    bool CancelState::IsCancelled(uint32_t requestId) const
    {
        if (requestId == 0)
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        return ids_.find(requestId) != ids_.end();
    }

    Session::Session() : pool_(std::make_shared<ThreadPool>()) {}

    void ViewGeneration::Begin(uint64_t viewId)
    {
        if (viewId == 0)
            return;
        uint64_t current = current_.load(std::memory_order_relaxed);
        while (viewId > current &&
            !current_.compare_exchange_weak(current, viewId,
                std::memory_order_relaxed))
        {
        }
    }

    uint64_t ViewGeneration::Current() const
    {
        return current_.load(std::memory_order_relaxed);
    }

    bool ViewGeneration::IsCurrent(uint64_t viewId) const
    {
        if (viewId == 0)
            return true;
        return current_.load(std::memory_order_relaxed) <= viewId;
    }

    void JobTracker::Begin(uint32_t handle)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++pending_[handle];
    }

    void JobTracker::End(uint32_t handle)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = pending_.find(handle);
            if (it == pending_.end())
                return;
            if (--it->second == 0)
                pending_.erase(it);
        }
        cv_.notify_all();
    }

    void JobTracker::WaitIdle(uint32_t handle)
    {
        // Bounded: a stalled read must not hang CLOSE forever, and the host only
        // needs the common case (a job finishing in microseconds) to be ordered.
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::seconds(2), [this, handle]() {
            return pending_.find(handle) == pending_.end();
        });
    }

    IvpStatus Session::Fail(IvpInvokeResponse& response, IvpStatus status,
        std::string message)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            last_error_ = std::move(message);
            response.status = static_cast<uint32_t>(status);
            CopyError(response, last_error_);
        }
        return status;
    }

    IvpStatus Session::NotYet(uint32_t opcode, IvpInvokeResponse& response)
    {
        const char* name = OpCodeName(opcode);
        std::string message = name != nullptr ? name : "vendor op";
        message += " is defined by contract v";
        message += std::to_string(IVP_LOAD_CONTRACT_VERSION);
        message += " but not implemented in this build";
        return Fail(response, IVP_STATUS_UNSUPPORTED, std::move(message));
    }

    std::shared_ptr<Source> Session::FindSource(uint32_t handle) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sources_.find(handle);
        if (it == sources_.end())
            return nullptr;
        return it->second.source;
    }

    bool Session::FindSlot(uint32_t handle, SourceSlot& out) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = sources_.find(handle);
        if (it == sources_.end() || !it->second.source)
            return false;
        out = it->second;
        return true;
    }

    bool Session::IsCancelled(uint32_t requestId) const
    {
        return cancel_state_->IsCancelled(requestId);
    }

    IvpStatus Session::Dispatch(const IvpInvokeRequest& request,
        IvpInvokeResponse& response)
    {
        response.status = static_cast<uint32_t>(IVP_STATUS_OK);
        response.error_text[0] = '\0';
        IvpStatus status = IVP_STATUS_UNSUPPORTED;
        bool deferred = false;
        try
        {
            switch (request.opcode)
            {
            case IVP_LOAD_PROBE: status = Probe(request, response); break;
            case IVP_LOAD_OPEN: status = Open(request, response); break;
            case IVP_LOAD_INFO: status = Info(request, response); break;
            case IVP_LOAD_READ_TILE: status = ReadTile(request, response); break;
            case IVP_LOAD_PREFETCH:
                status = Prefetch(request, response, deferred);
                break;
            case IVP_LOAD_CLOSE: status = Close(request, response); break;
            case IVP_LOAD_READ_VIEW: status = ReadView(request, response); break;
            case IVP_LOAD_SET_BUDGET: status = SetBudget(request, response); break;
            default:
                status = Fail(response, IVP_STATUS_UNSUPPORTED, "unknown opcode");
                break;
            }
        }
        catch (const std::bad_alloc&)
        {
            status = Fail(response, IVP_STATUS_OUT_OF_MEMORY, "out of memory");
        }
        catch (const std::exception&)
        {
            status = Fail(response, IVP_STATUS_PLUGIN_ERROR, "internal error");
        }
        catch (...)
        {
            status = Fail(response, IVP_STATUS_PLUGIN_ERROR, "internal error");
        }
        // Queued prefetch keeps the id until its job finishes; every synchronous
        // operation is done with it here.
        if (!deferred && request.request_id != 0)
            cancel_state_->Finish(request.request_id);
        return status;
    }

    IvpStatus Session::Probe(const IvpInvokeRequest& request,
        IvpInvokeResponse& response)
    {
        if (request.config.kind != IVP_LOAD_CONFIG_PROBE &&
            request.config.kind != IVP_CONFIG_DEFAULT)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "PROBE config kind is wrong");
        std::string error;
        std::string path;
        if (!ReadPath(request, path, error))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT, error);
        std::shared_ptr<Source> source;
        // PROBE never decodes a pixel, so it does not need a real cache: the
        // budget is a number until the first tile lands.
        const IvpStatus st = Source::Open(path, 0, source, error);
        if (st != IVP_STATUS_OK)
            return Fail(response, st, error);
        if (!source)
            return Fail(response, IVP_STATUS_PLUGIN_ERROR, "source open returned null");

        const uint32_t level_count = source->LevelCount();
        const uint64_t need = sizeof(IvpLoadSourceDesc) +
            static_cast<uint64_t>(level_count) * sizeof(IvpLoadLevelDesc);
        IvpBuffer* out = OutputBuffer(request, response, 0);
        if (out == nullptr)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "PROBE needs output buffer [0]");

        std::vector<uint8_t> blob(static_cast<size_t>(need), 0);
        IvpLoadSourceDesc source_desc{};
        source_desc.struct_size = sizeof(IvpLoadSourceDesc);
        source_desc.contract_version = IVP_LOAD_CONTRACT_VERSION;
        source_desc.container = source->Container();
        source_desc.flags = source->SourceFlags();
        source_desc.level_count = level_count;
        source_desc.reserved = 0;
        source_desc.width = source->Width();
        source_desc.height = source->Height();
        source_desc.pixel_count = source->PixelCount();
        std::memcpy(blob.data(), &source_desc, sizeof(source_desc));
        for (uint32_t i = 0; i < level_count; ++i)
        {
            IvpLoadLevelDesc level_desc{};
            FillLevelDesc(level_desc, source->Level(i));
            std::memcpy(blob.data() + sizeof(IvpLoadSourceDesc) +
                    static_cast<size_t>(i) * sizeof(IvpLoadLevelDesc),
                &level_desc, sizeof(level_desc));
        }

        const bool query = (out->desc.flags & IVP_BUFFER_FLAG_QUERY_SIZE) != 0;
        if (query)
        {
            SetBufferDesc(*out, need, level_count, 1, 1,
                static_cast<uint32_t>(std::min<uint64_t>(need, INT32_MAX)),
                IVP_FORMAT_BYTES);
            SetOk(response);
            return IVP_STATUS_OK;
        }
        if (out->data == nullptr || out->desc.size < need)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "PROBE output buffer is too small");
        std::memcpy(out->data, blob.data(), blob.size());
        SetBufferDesc(*out, need, level_count, 1, 1,
            static_cast<uint32_t>(std::min<uint64_t>(need, INT32_MAX)),
            IVP_FORMAT_BYTES);
        SetOk(response);
        return IVP_STATUS_OK;
    }

    IvpStatus Session::Open(const IvpInvokeRequest& request,
        IvpInvokeResponse& response)
    {
        if (request.config.kind != IVP_LOAD_CONFIG_OPEN)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "OPEN config kind is wrong");
        std::string error;
        std::string path;
        if (!ReadPath(request, path, error))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT, error);
        uint64_t cpu_budget_bytes = kDefaultCacheBytes;
        uint64_t gpu_budget_bytes = 0;
        if (!ReadOpenRequest(request, cpu_budget_bytes, gpu_budget_bytes, error))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT, error);
        std::shared_ptr<Source> source;
        const IvpStatus st = Source::Open(path, cpu_budget_bytes, source, error);
        if (st != IVP_STATUS_OK)
            return Fail(response, st, error);

        IvpBuffer* out = OutputBuffer(request, response, 0);
        if (out == nullptr)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "OPEN needs output buffer [0]");
        const bool query = (out->desc.flags & IVP_BUFFER_FLAG_QUERY_SIZE) != 0;
        if (query)
        {
            IvpLoadInstanceDesc desc;
            FillInstanceDesc(desc, 0, *source, gpu_budget_bytes);
            SetBufferDesc(*out, sizeof(desc), 1, 1, 1, sizeof(desc),
                IVP_FORMAT_BYTES);
            SetOk(response);
            return IVP_STATUS_OK;
        }
        if (out->data == nullptr || out->desc.size < sizeof(IvpLoadInstanceDesc))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "OPEN output buffer is too small");

        uint32_t handle = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            handle = next_handle_;
            if (handle == 0)
                handle = 1;
            while (sources_.find(handle) != sources_.end())
            {
                ++handle;
                if (handle == 0)
                    handle = 1;
            }
            next_handle_ = handle + 1u;
            if (next_handle_ == 0)
                next_handle_ = 1;
            SourceSlot slot;
            slot.source = source;
            slot.gpu_budget_bytes = gpu_budget_bytes;
            sources_.emplace(handle, std::move(slot));
        }
        IvpLoadInstanceDesc desc;
        FillInstanceDesc(desc, handle, *source, gpu_budget_bytes);
        std::memcpy(out->data, &desc, sizeof(desc));
        SetBufferDesc(*out, sizeof(desc), 1, 1, 1, sizeof(desc),
            IVP_FORMAT_BYTES);
        SetOk(response);
        return IVP_STATUS_OK;
    }

    IvpStatus Session::Info(const IvpInvokeRequest& request,
        IvpInvokeResponse& response)
    {
        std::string error;
        uint32_t handle = 0;
        if (!ExtractHandle(request.config, IVP_LOAD_CONFIG_INFO, handle, error))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT, error);
        SourceSlot slot;
        if (!FindSlot(handle, slot))
            return Fail(response, IVP_STATUS_NO_INSTANCE, "invalid handle");
        const std::shared_ptr<Source>& source = slot.source;
        IvpBuffer* out = OutputBuffer(request, response, 0);
        if (out == nullptr)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "INFO needs output buffer [0]");
        const bool query = (out->desc.flags & IVP_BUFFER_FLAG_QUERY_SIZE) != 0;
        if (query)
        {
            SetBufferDesc(*out, sizeof(IvpLoadInstanceDesc), 1, 1, 1,
                sizeof(IvpLoadInstanceDesc), IVP_FORMAT_BYTES);
            SetOk(response);
            return IVP_STATUS_OK;
        }
        if (out->data == nullptr || out->desc.size < sizeof(IvpLoadInstanceDesc))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "INFO output buffer is too small");
        IvpLoadInstanceDesc desc;
        FillInstanceDesc(desc, handle, *source, slot.gpu_budget_bytes);
        std::memcpy(out->data, &desc, sizeof(desc));
        SetBufferDesc(*out, sizeof(desc), 1, 1, 1, sizeof(desc),
            IVP_FORMAT_BYTES);
        SetOk(response);
        return IVP_STATUS_OK;
    }

    IvpStatus Session::ReadTile(const IvpInvokeRequest& request,
        IvpInvokeResponse& response)
    {
        IvpLoadTileRequest tile_req{};
        std::string error;
        if (!ReadConfigStruct(request, IVP_LOAD_CONFIG_READ_TILE, tile_req, error))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT, error);
        if (tile_req.flags != 0)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "READ_TILE flags must be zero");
        std::shared_ptr<Source> source = FindSource(tile_req.handle);
        if (!source)
            return Fail(response, IVP_STATUS_NO_INSTANCE, "invalid handle");
        if (tile_req.level >= source->LevelCount())
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "level index out of range");
        const LevelInfo& level = source->Level(tile_req.level);
        uint32_t actual_w = 0;
        uint32_t actual_h = 0;
        if (level.tile_width == 0)
        {
            if (tile_req.tile_x != 0 || tile_req.tile_y != 0)
                return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                    "tile coordinate out of range");
            actual_w = level.width;
            actual_h = level.height;
        }
        else
        {
            if (tile_req.tile_x >= level.tiles_x ||
                tile_req.tile_y >= level.tiles_y)
                return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                    "tile coordinate out of range");
            actual_w = std::min(level.tile_width,
                level.width - tile_req.tile_x * level.tile_width);
            actual_h = std::min(level.tile_height,
                level.height - tile_req.tile_y * level.tile_height);
        }
        const uint64_t limit = tile_req.max_tile_pixels != 0
            ? tile_req.max_tile_pixels
            : kDefaultMaxTilePixels;
        if (static_cast<uint64_t>(actual_w) * actual_h > limit)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "tile exceeds max_tile_pixels");
        uint32_t format = tile_req.format == IVP_FORMAT_UNKNOWN
            ? level.format
            : tile_req.format;
        if (format == IVP_FORMAT_UNKNOWN || !IsSupportedOutputFormat(format))
            return Fail(response, IVP_STATUS_UNSUPPORTED,
                "requested tile output format is not supported");
        const uint32_t bpp = FormatBytesPerPixel(format);
        const uint32_t row_bytes = actual_w * bpp;
        const uint64_t need = static_cast<uint64_t>(row_bytes) * actual_h;
        if (need > kMaxTilePayloadBytes)
            return Fail(response, IVP_STATUS_OUT_OF_MEMORY,
                "READ_TILE output exceeds the default 256 MiB payload budget");
        IvpBuffer* out = OutputBuffer(request, response, 0);
        if (out == nullptr)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "READ_TILE needs output buffer [0]");
        const bool query = (out->desc.flags & IVP_BUFFER_FLAG_QUERY_SIZE) != 0;
        if (query)
        {
            SetBufferDesc(*out, need, actual_w, actual_h,
                FormatChannels(format), row_bytes, format);
            SetOk(response);
            return IVP_STATUS_OK;
        }
        const uint32_t stride = out->desc.stride > 0
            ? static_cast<uint32_t>(out->desc.stride)
            : row_bytes;
        if (stride < row_bytes)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "output stride is smaller than a tile row");
        const uint64_t total = static_cast<uint64_t>(stride) * actual_h;
        if (total > kMaxTilePayloadBytes)
            return Fail(response, IVP_STATUS_OUT_OF_MEMORY,
                "READ_TILE payload exceeds the default 256 MiB budget");
        if (out->data == nullptr || out->desc.size < total)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "READ_TILE output buffer is too small");

        std::shared_ptr<const DecodedTile> tile;
        bool cache_hit = false;
        uint64_t bytes_read = 0;
        const auto cancelled = [this, &request]() {
            return IsCancelled(request.request_id);
        };
        const IvpStatus st = source->GetTileTransient(tile_req.level,
            tile_req.tile_x, tile_req.tile_y, format, limit, tile, cache_hit,
            bytes_read, error, cancelled);
        (void)bytes_read;
        if (st != IVP_STATUS_OK)
            return Fail(response, st, error);
        if (!tile || tile->width != actual_w || tile->height != actual_h ||
            tile->format != format)
            return Fail(response, st == IVP_STATUS_OK ? IVP_STATUS_PLUGIN_ERROR : st,
                "decoded tile geometry or format mismatch");
        uint8_t* dst = static_cast<uint8_t*>(out->data);
        // `Data()` is either the owned pixels or, on a transient miss, the
        // backend's mapped read-back buffer: rows are copied once either way,
        // which is the whole point of asking for a transient tile.
        for (uint32_t y = 0; y < actual_h; ++y)
        {
            std::memcpy(dst + static_cast<size_t>(y) * stride,
                tile->Data() + static_cast<size_t>(y) * tile->stride,
                row_bytes);
        }
        SetBufferDesc(*out, total, actual_w, actual_h, FormatChannels(format),
            stride, format);
        SetOk(response);
        return IVP_STATUS_OK;
    }

    IvpStatus Session::Prefetch(const IvpInvokeRequest& request,
        IvpInvokeResponse& response, bool& deferred)
    {
        IvpLoadPrefetchRequest header{};
        std::string error;
        if (!ReadConfigStruct(request, IVP_LOAD_CONFIG_PREFETCH, header, error))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT, error);
        if (header.reserved != 0)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "PREFETCH reserved field must be zero");
        if (header.item_count > kMaxPrefetchItems)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "PREFETCH item count is too large");
        const uint64_t items_bytes = static_cast<uint64_t>(header.item_count) *
            sizeof(IvpLoadPrefetchItem);
        if (items_bytes > request.config.size - sizeof(header))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "PREFETCH item array is truncated");
        std::shared_ptr<Source> source = FindSource(header.handle);
        if (!source)
            return Fail(response, IVP_STATUS_NO_INSTANCE, "invalid handle");
        const uint8_t* base = static_cast<const uint8_t*>(request.config.data) +
            sizeof(header);
        std::vector<IvpLoadPrefetchItem> items;
        items.reserve(header.item_count);
        for (uint32_t i = 0; i < header.item_count; ++i)
        {
            IvpLoadPrefetchItem item{};
            std::memcpy(&item, base + static_cast<size_t>(i) * sizeof(item),
                sizeof(item));
            if (item.flags != 0)
                return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                    "PREFETCH item flags must be zero");
            if (item.level >= source->LevelCount())
                return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                    "PREFETCH level index out of range");
            const LevelInfo& level = source->Level(item.level);
            if (level.tile_width == 0)
            {
                if (item.tile_x != 0 || item.tile_y != 0)
                    return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                        "PREFETCH tile coordinate out of range");
            }
            else if (item.tile_x >= level.tiles_x ||
                item.tile_y >= level.tiles_y)
            {
                return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                    "PREFETCH tile coordinate out of range");
            }
            items.push_back(item);
        }

        const std::shared_ptr<CancelState> cancel_state = cancel_state_;
        if (cancel_state->IsCancelled(request.request_id))
            return Fail(response, IVP_STATUS_CANCELLED, "request cancelled");

        // Hints belong to the gesture that asked for them: once a newer view_id
        // arrives the remaining tiles are wasted work.
        const std::shared_ptr<ViewGeneration> generation = generation_;
        const uint64_t queued_generation = generation->Current();

        // Queue only the prefix that still fits the in-flight budget; the rest is
        // dropped because PREFETCH is a hint and must not fail a viewer.
        const uint64_t prefetch_budget_bytes =
            PrefetchBudgetFor(source->CpuBudget());
        const std::shared_ptr<std::atomic<uint64_t>> pending = prefetch_pending_bytes_;
        const uint64_t already = pending->load();
        std::vector<IvpLoadPrefetchItem> queued;
        queued.reserve(items.size());
        uint64_t queued_bytes = 0;
        for (const IvpLoadPrefetchItem& item : items)
        {
            const LevelInfo& level = source->Level(item.level);
            const uint32_t format = IsSixteenBitFormat(level.format)
                ? IVP_FORMAT_RGBA16
                : IVP_FORMAT_RGBA8;
            const uint32_t tile_w = level.tile_width == 0 ? level.width
                                                          : level.tile_width;
            const uint32_t tile_h = level.tile_height == 0 ? level.height
                                                           : level.tile_height;
            const uint64_t estimate = static_cast<uint64_t>(tile_w) * tile_h *
                FormatBytesPerPixel(format);
            if (already + queued_bytes + estimate > prefetch_budget_bytes)
                continue;
            queued.push_back(item);
            queued_bytes += estimate;
        }
        if (queued.empty())
        {
            SetOk(response);
            return IVP_STATUS_OK;
        }

        const uint32_t request_id = request.request_id;
        const uint32_t handle = header.handle;
        const std::shared_ptr<JobTracker> jobs = jobs_;
        jobs->Begin(handle);
        pending->fetch_add(queued_bytes);
        const bool posted = pool_->Post(
            [source, items = std::move(queued), request_id, handle, cancel_state,
                generation, queued_generation, pending, jobs,
                queued_bytes]() mutable {
                const auto is_cancelled = [&cancel_state, &generation, request_id,
                                              queued_generation]() {
                    if (cancel_state->IsCancelled(request_id))
                        return true;
                    return queued_generation != 0 &&
                        !generation->IsCurrent(queued_generation);
                };
                std::string job_error;
                for (const IvpLoadPrefetchItem& item : items)
                {
                    if (is_cancelled())
                        break;
                    const LevelInfo& level = source->Level(item.level);
                    const uint32_t format = IsSixteenBitFormat(level.format)
                        ? IVP_FORMAT_RGBA16
                        : IVP_FORMAT_RGBA8;
                    std::shared_ptr<const DecodedTile> tile;
                    bool cache_hit = false;
                    uint64_t bytes_read = 0;
                    // Best effort: a tile that fails to decode is skipped; the
                    // host will see the miss if it ever asks for it.
                    (void)source->GetTile(item.level, item.tile_x, item.tile_y,
                        format, kDefaultMaxTilePixels, false, tile, cache_hit,
                        bytes_read, job_error, is_cancelled);
                }
                pending->fetch_sub(queued_bytes);
                cancel_state->Finish(request_id);
                // Release the Source before reporting idle so CLOSE can rely on
                // the file handle being closed once WaitIdle returns.
                source.reset();
                jobs->End(handle);
            });
        if (!posted)
        {
            pending->fetch_sub(queued_bytes);
            jobs->End(handle);
            return Fail(response, IVP_STATUS_PLUGIN_ERROR,
                "prefetch queue is closed");
        }
        deferred = true;
        SetOk(response);
        return IVP_STATUS_OK;
    }

    IvpStatus Session::Close(const IvpInvokeRequest& request,
        IvpInvokeResponse& response)
    {
        std::string error;
        uint32_t handle = 0;
        if (!ExtractHandle(request.config, IVP_LOAD_CONFIG_CLOSE, handle, error))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT, error);
        bool erased = false;
        if (jobs_)
            jobs_->WaitIdle(handle);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            erased = sources_.erase(handle) != 0;
        }
        if (!erased)
            return Fail(response, IVP_STATUS_NO_INSTANCE, "invalid handle");
        SetOk(response);
        return IVP_STATUS_OK;
    }

    IvpStatus Session::ReadView(const IvpInvokeRequest& request,
        IvpInvokeResponse& response)
    {
        IvpLoadViewRequest view_req{};
        std::string error;
        if (!ReadConfigStruct(request, IVP_LOAD_CONFIG_READ_VIEW, view_req, error))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT, error);
        if (view_req.reserved != 0 ||
            view_req.preferred_backend > IVP_LOAD_BACKEND_CPU)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "invalid READ_VIEW reserved/backend field");
        const uint64_t view_id = view_req.view_id;
        IvpBuffer* out = OutputBuffer(request, response, 0);
        if (out == nullptr)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "READ_VIEW needs output buffer [0]");
        // QUERY_SIZE is a probe, not a render: it must leave the session exactly as
        // it found it. The contract's two-phase flow (design §7.1) sends the view
        // once to learn the exact size — NATIVE_CROP can shrink it below
        // dst_width x dst_height — and then again with a buffer of that size. If a
        // probe bumped the gesture generation, a host that probed a newer view_id
        // than the one it was about to render would supersede its own render.
        const bool query = (out->desc.flags & IVP_BUFFER_FLAG_QUERY_SIZE) != 0;
        // Record the gesture before any tile work so an older request still
        // rendering elsewhere in the pool stops early.
        if (!query)
            generation_->Begin(view_id);
        std::shared_ptr<Source> source = FindSource(view_req.handle);
        if (!source)
            return Fail(response, IVP_STATUS_NO_INSTANCE, "invalid handle");
        // The contract puts the backend hint on the viewport request, while the
        // seam lives per source: apply it here, before any tile is scheduled. A
        // probe schedules nothing, so it does not touch the hint either.
        if (!query)
            source->SetPreferredBackend(view_req.preferred_backend);
        IvpBuffer* info_buf = OutputBuffer(request, response, 1);
        auto write_meta = [&](const IvpLoadViewInfo& meta) -> bool {
            if (info_buf == nullptr)
                return true;
            if ((info_buf->desc.flags & IVP_BUFFER_FLAG_QUERY_SIZE) != 0)
                return true;
            if (info_buf->data == nullptr ||
                info_buf->desc.size < sizeof(IvpLoadViewInfo))
                return false;
            std::memcpy(info_buf->data, &meta, sizeof(meta));
            SetBufferDesc(*info_buf, sizeof(meta), 1, 1, 1, sizeof(meta),
                IVP_FORMAT_BYTES);
            return true;
        };
        ViewPlan plan;
        IvpStatus st = PlanView(*source, view_req, plan, error);
        if (st != IVP_STATUS_OK)
        {
            if (st == IVP_STATUS_OUT_OF_MEMORY && source->IsSingleBlock())
            {
                IvpLoadViewInfo meta{};
                meta.struct_size = sizeof(meta);
                meta.flags = IVP_LOAD_INFO_NEEDS_PRETILE;
                meta.quality_achieved = view_req.quality;
                write_meta(meta);
            }
            return Fail(response, st, error);
        }
        const uint32_t bpp = FormatBytesPerPixel(plan.format);
        const uint32_t row_bytes = plan.out_width * bpp;
        const uint64_t need = static_cast<uint64_t>(row_bytes) * plan.out_height;
        if (query)
        {
            SetBufferDesc(*out, need, plan.out_width, plan.out_height,
                FormatChannels(plan.format), row_bytes, plan.format);
            if (info_buf != nullptr)
            {
                SetBufferDesc(*info_buf, sizeof(IvpLoadViewInfo), 1, 1, 1,
                    sizeof(IvpLoadViewInfo), IVP_FORMAT_BYTES);
            }
            SetOk(response);
            return IVP_STATUS_OK;
        }
        const uint32_t stride = out->desc.stride > 0
            ? static_cast<uint32_t>(out->desc.stride)
            : row_bytes;
        if (stride < row_bytes)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "viewport output stride is too small");
        const uint64_t total = static_cast<uint64_t>(stride) * plan.out_height;
        if (out->data == nullptr || out->desc.size < total)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "READ_VIEW output buffer is too small");
        if (info_buf != nullptr &&
            (info_buf->data == nullptr ||
                info_buf->desc.size < sizeof(IvpLoadViewInfo)))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "READ_VIEW metadata buffer is too small");

        IvpLoadViewInfo meta{};
        const auto cancelled = [this, &request]() {
            return IsCancelled(request.request_id);
        };
        const std::shared_ptr<ViewGeneration> generation = generation_;
        const auto superseded = [generation, view_id]() {
            return !generation->IsCurrent(view_id);
        };
        // The host buffer is the shared arena: render into it directly instead of
        // a private frame plus a row-by-row copy.
        st = RenderView(*source, plan, pool_.get(),
            static_cast<uint8_t*>(out->data), stride, meta, cancelled, superseded,
            error);
        if (st != IVP_STATUS_OK)
        {
            if (meta.struct_size == 0)
            {
                meta.struct_size = sizeof(meta);
                meta.level = plan.level;
                meta.quality_achieved = plan.quality;
            }
            if (st == IVP_STATUS_OUT_OF_MEMORY && source->IsSingleBlock())
                meta.flags |= IVP_LOAD_INFO_NEEDS_PRETILE;
            write_meta(meta);
            return Fail(response, st, error);
        }

        SetBufferDesc(*out, total, plan.out_width, plan.out_height,
            FormatChannels(plan.format), stride, plan.format);
        if (info_buf != nullptr)
        {
            std::memcpy(info_buf->data, &meta, sizeof(meta));
            SetBufferDesc(*info_buf, sizeof(meta), 1, 1, 1, sizeof(meta),
                IVP_FORMAT_BYTES);
        }
        SetOk(response);
        return IVP_STATUS_OK;
    }

    IvpStatus Session::SetBudget(const IvpInvokeRequest& request,
        IvpInvokeResponse& response)
    {
        IvpLoadBudgetRequest budget_req{};
        std::string error;
        if (!ReadConfigStruct(request, IVP_LOAD_CONFIG_SET_BUDGET, budget_req,
                error))
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT, error);
        if (budget_req.flags != 0 || budget_req.reserved != 0)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "SET_BUDGET flags/reserved must be zero");
        if (budget_req.handle == 0)
            return Fail(response, IVP_STATUS_INVALID_ARGUMENT,
                "SET_BUDGET handle must be non-zero");
        SourceSlot slot;
        if (!FindSlot(budget_req.handle, slot))
            return Fail(response, IVP_STATUS_NO_INSTANCE, "invalid handle");
        // A zero field leaves that side alone, so a host reacting to CPU pressure
        // never has to restate the GPU budget (and vice versa). Too-small values
        // are clamped inside Source; INFO reports what was actually taken.
        if (budget_req.cpu_budget_bytes != 0)
            slot.source->SetCpuBudget(budget_req.cpu_budget_bytes);
        if (budget_req.gpu_budget_bytes != 0)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = sources_.find(budget_req.handle);
            if (it != sources_.end())
                it->second.gpu_budget_bytes = budget_req.gpu_budget_bytes;
        }
        SetOk(response);
        return IVP_STATUS_OK;
    }

    void Session::Cancel(uint32_t requestId)
    {
        cancel_state_->Cancel(requestId);
    }

    const char* Session::LastError() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_error_.c_str();
    }
} // namespace imageloader
