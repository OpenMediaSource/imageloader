#ifndef IMAGELOADER_LOADER_SESSION_H
#define IMAGELOADER_LOADER_SESSION_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "imageplugin/plugin.h"
#include "source.h"
#include "thread_pool.h"

namespace imageloader
{
    // Cancellation set shared with background prefetch jobs. A queued job keeps
    // its request id alive until it finishes, so a Cancel() that lands after the
    // sandbox call returned still stops the work instead of being erased by the
    // dispatcher.
    struct CancelState
    {
        void Cancel(uint32_t requestId);
        void Finish(uint32_t requestId);
        bool IsCancelled(uint32_t requestId) const;

    private:
        mutable std::mutex mutex_;
        std::unordered_set<uint32_t> ids_;
    };

    // Tracks in-flight background jobs per handle. A queued prefetch owns the
    // Source (and therefore the open file), so CLOSE waits for it: the host may
    // delete or rename the file as soon as CLOSE reports success.
    struct JobTracker
    {
        void Begin(uint32_t handle);
        void End(uint32_t handle);
        void WaitIdle(uint32_t handle);

    private:
        std::mutex mutex_;
        std::condition_variable cv_;
        std::unordered_map<uint32_t, uint32_t> pending_;
    };

    // Host gesture generation (`IvpLoadViewRequest::view_id`). Tiles decoded for
    // an older gesture are worthless once a newer one lands, so the renderer and
    // the queued hints give up on them instead of competing for the pool. `Begin`
    // is monotonic: a late request carrying an older id never rolls it back.
    struct ViewGeneration
    {
        void Begin(uint64_t viewId);
        uint64_t Current() const;
        // `viewId == 0` means "unspecified" and is always current.
        bool IsCurrent(uint64_t viewId) const;

    private:
        std::atomic<uint64_t> current_{0};
    };

    class Session
    {
    public:
        Session();
        ~Session() = default;

        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;

        IvpStatus Dispatch(const IvpInvokeRequest& request,
            IvpInvokeResponse& response);

        void Cancel(uint32_t requestId);

        const char* LastError() const;

    private:
        struct SourceSlot
        {
            std::shared_ptr<Source> source;
            // Kept here rather than in Source: the CPU path echoes it back through
            // INFO but the GPU backend (P1) is what will actually spend it.
            uint64_t gpu_budget_bytes = 0;
        };

        IvpStatus Probe(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus Open(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus Info(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus ReadTile(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        // `deferred` is set when the work was queued: the job then owns the
        // request id and clears it when it finishes.
        IvpStatus Prefetch(const IvpInvokeRequest& request,
            IvpInvokeResponse& response, bool& deferred);
        IvpStatus Close(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus ReadView(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus SetBudget(const IvpInvokeRequest& request,
            IvpInvokeResponse& response);

        std::shared_ptr<Source> FindSource(uint32_t handle) const;
        // Returns a copy so the caller never holds the table lock, which matters
        // because SET_BUDGET evicts tiles while it runs.
        bool FindSlot(uint32_t handle, SourceSlot& out) const;
        bool IsCancelled(uint32_t requestId) const;

        IvpStatus Fail(IvpInvokeResponse& response, IvpStatus status, std::string message);
        IvpStatus NotYet(uint32_t opcode, IvpInvokeResponse& response);

        mutable std::mutex mutex_;
        std::unordered_map<uint32_t, SourceSlot> sources_;
        std::shared_ptr<CancelState> cancel_state_ = std::make_shared<CancelState>();
        std::shared_ptr<std::atomic<uint64_t>> prefetch_pending_bytes_ =
            std::make_shared<std::atomic<uint64_t>>(0);
        std::shared_ptr<JobTracker> jobs_ = std::make_shared<JobTracker>();
        std::shared_ptr<ViewGeneration> generation_ =
            std::make_shared<ViewGeneration>();
        // Declared last so it is destroyed first and joins the workers before
        // the rest of the session state goes away.
        std::shared_ptr<ThreadPool> pool_;
        uint32_t next_handle_ = 1;
        std::string last_error_;
    };
} // namespace imageloader

#endif // IMAGELOADER_LOADER_SESSION_H
