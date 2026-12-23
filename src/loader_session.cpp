#include "loader_session.h"

#include <cstring>
#include <utility>

#include "imageloader/loader_contract.h"
#include "loader_contract_names.h"

namespace imageloader
{
    namespace
    {
        void CopyError(IvpInvokeResponse& response, const std::string& text)
        {
            std::strncpy(response.error_text, text.c_str(), IVP_MAX_ERROR_TEXT - 1);
            response.error_text[IVP_MAX_ERROR_TEXT - 1] = '\0';
        }
    } // namespace

    IvpStatus Session::Fail(IvpInvokeResponse& response, IvpStatus status,
        std::string message)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_error_ = std::move(message);
        response.status = static_cast<uint32_t>(status);
        CopyError(response, last_error_);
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

    IvpStatus Session::Dispatch(const IvpInvokeRequest& request,
        IvpInvokeResponse& response)
    {
        switch (request.opcode)
        {
        case IVP_LOAD_PROBE: return Probe(request, response);
        case IVP_LOAD_OPEN: return Open(request, response);
        case IVP_LOAD_INFO: return Info(request, response);
        case IVP_LOAD_READ_TILE: return ReadTile(request, response);
        case IVP_LOAD_PREFETCH: return Prefetch(request, response);
        case IVP_LOAD_CLOSE: return Close(request, response);
        case IVP_LOAD_READ_VIEW: return ReadView(request, response);
        default:
            return Fail(response, IVP_STATUS_UNSUPPORTED, "unknown opcode");
        }
    }

    // Each operation below is the attachment point named in docs/design.md
    // section 17. They stay one-line stubs until the stage that owns them lands;
    // keeping them separate (instead of one generic branch) is what makes the
    // diff of that landing readable.

    IvpStatus Session::Probe(const IvpInvokeRequest& request, IvpInvokeResponse& response)
    {
        (void)request;
        return NotYet(IVP_LOAD_PROBE, response);
    }

    IvpStatus Session::Open(const IvpInvokeRequest& request, IvpInvokeResponse& response)
    {
        (void)request;
        return NotYet(IVP_LOAD_OPEN, response);
    }

    IvpStatus Session::Info(const IvpInvokeRequest& request, IvpInvokeResponse& response)
    {
        (void)request;
        return NotYet(IVP_LOAD_INFO, response);
    }

    IvpStatus Session::ReadTile(const IvpInvokeRequest& request, IvpInvokeResponse& response)
    {
        (void)request;
        return NotYet(IVP_LOAD_READ_TILE, response);
    }

    IvpStatus Session::Prefetch(const IvpInvokeRequest& request, IvpInvokeResponse& response)
    {
        (void)request;
        return NotYet(IVP_LOAD_PREFETCH, response);
    }

    IvpStatus Session::Close(const IvpInvokeRequest& request, IvpInvokeResponse& response)
    {
        (void)request;
        return NotYet(IVP_LOAD_CLOSE, response);
    }

    IvpStatus Session::ReadView(const IvpInvokeRequest& request, IvpInvokeResponse& response)
    {
        (void)request;
        return NotYet(IVP_LOAD_READ_VIEW, response);
    }

    void Session::Cancel(uint32_t requestId)
    {
        // Nothing is in flight yet, so cancellation only records the id. The
        // decoders will check it at tile boundaries once they exist.
        std::lock_guard<std::mutex> lock(mutex_);
        last_cancelled_request_ = requestId;
    }

    const char* Session::LastError() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_error_.c_str();
    }
} // namespace imageloader
