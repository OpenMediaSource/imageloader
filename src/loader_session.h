#ifndef IMAGELOADER_LOADER_SESSION_H
#define IMAGELOADER_LOADER_SESSION_H

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "imageplugin/plugin.h"
#include "source.h"

namespace imageloader
{
    class Session
    {
    public:
        Session() = default;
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
        };

        IvpStatus Probe(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus Open(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus Info(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus ReadTile(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus Prefetch(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus Close(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus ReadView(const IvpInvokeRequest& request, IvpInvokeResponse& response);

        std::shared_ptr<Source> FindSource(uint32_t handle) const;
        bool IsCancelled(uint32_t requestId) const;

        IvpStatus Fail(IvpInvokeResponse& response, IvpStatus status, std::string message);
        IvpStatus NotYet(uint32_t opcode, IvpInvokeResponse& response);

        mutable std::mutex mutex_;
        std::unordered_map<uint32_t, SourceSlot> sources_;
        std::unordered_set<uint32_t> cancelled_;
        uint32_t next_handle_ = 1;
        std::string last_error_;
    };
} // namespace imageloader

#endif // IMAGELOADER_LOADER_SESSION_H
