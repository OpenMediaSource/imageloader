#ifndef IMAGELOADER_LOADER_SESSION_H
#define IMAGELOADER_LOADER_SESSION_H

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

#include "imageplugin/plugin.h"

namespace imageloader
{
    // One plugin instance, as created by IvpPluginApi::create.
    //
    // The session owns the handle table from docs/design.md section 5: OPEN
    // hands out an opaque handle, every other data call names it, CLOSE drops it
    // together with its caches. The table lives behind a mutex because the
    // sandbox may service cancel() on a worker thread while invoke() runs.
    //
    // Every operation currently reports IVP_STATUS_UNSUPPORTED: this is the
    // contract skeleton, not a working loader. The dispatch table below is the
    // place where the decoder, tile cache and viewport pipeline attach, so the
    // entry point never grows another opcode switch.
    class Session
    {
    public:
        Session() = default;
        ~Session() = default;

        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;

        // Routes one request. The caller (the plugin entry point) has already
        // validated struct_size on request and response.
        IvpStatus Dispatch(const IvpInvokeRequest& request,
            IvpInvokeResponse& response);

        // Best-effort cancellation of an in-flight request with this id.
        void Cancel(uint32_t requestId);

        // Last error text for IvpPluginApi::last_error. Never null.
        const char* LastError() const;

    private:
        // Reserved slot per open source. Nothing is decoded into it yet; it
        // exists so OPEN/CLOSE already own the lifecycle the decoders will use.
        struct SourceSlot
        {
            uint32_t generation = 0;
        };

        IvpStatus Probe(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus Open(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus Info(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus ReadTile(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus Prefetch(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus Close(const IvpInvokeRequest& request, IvpInvokeResponse& response);
        IvpStatus ReadView(const IvpInvokeRequest& request, IvpInvokeResponse& response);

        // Fills response.status = status, records the message and copies it into
        // error_text. Every failure path goes through here so error_text and
        // last_error() cannot disagree.
        IvpStatus Fail(IvpInvokeResponse& response, IvpStatus status, std::string message);

        // Reports an operation the contract defines but this build does not
        // implement yet. Keeps the wording identical across all seven ops.
        IvpStatus NotYet(uint32_t opcode, IvpInvokeResponse& response);

        mutable std::mutex mutex_;
        std::unordered_map<uint32_t, SourceSlot> sources_;
        uint32_t next_handle_ = 1;
        uint32_t last_cancelled_request_ = 0;
        std::string last_error_;
    };
} // namespace imageloader

#endif // IMAGELOADER_LOADER_SESSION_H
