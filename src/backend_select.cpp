#include "backend_select.h"

#include <string>

#include "decoder_cpu.h"

namespace imageloader
{
    namespace
    {
        bool WantsBackend(uint32_t preferred, uint32_t kind)
        {
            return preferred == IVP_LOAD_BACKEND_AUTO || preferred == kind;
        }
    } // namespace

    BackendSet::BackendSet()
    {
        // Registered first so it is also the last resort in the retry order.
        Add(CreateCpuBackend());
    }

    void BackendSet::Add(std::shared_ptr<IDecodeBackend> backend)
    {
        if (backend)
            backends_.push_back(std::move(backend));
    }

    void BackendSet::SetPreferred(uint32_t backend)
    {
        preferred_.store(backend);
    }

    uint32_t BackendSet::Preferred() const
    {
        return preferred_.load();
    }

    uint32_t BackendSet::LastBackend() const
    {
        return last_backend_.load();
    }

    uint64_t BackendSet::Fallbacks() const
    {
        return fallbacks_.load();
    }

    bool BackendSet::HasKind(uint32_t kind) const
    {
        for (const auto& backend : backends_)
        {
            if (backend->Kind() == kind)
                return true;
        }
        return false;
    }

    std::vector<std::shared_ptr<IDecodeBackend>> BackendSet::Ordered() const
    {
        // Backends that match the session's preferred hint go first, everything
        // else follows in registration order, and the CPU backend is registered
        // first so it stays last among the non-preferred ones.
        const uint32_t preferred = preferred_.load();
        std::vector<std::shared_ptr<IDecodeBackend>> ordered;
        ordered.reserve(backends_.size());
        for (const auto& backend : backends_)
        {
            if (WantsBackend(preferred, backend->Kind()))
                ordered.push_back(backend);
        }
        for (const auto& backend : backends_)
        {
            if (!WantsBackend(preferred, backend->Kind()))
                ordered.push_back(backend);
        }
        return ordered;
    }

    IvpStatus BackendSet::DecodeBytes(const DecodeBlockRequest& request,
        std::vector<uint8_t>& out, std::string& error)
    {
        std::string first_error;
        for (const auto& backend : Ordered())
        {
            if (!backend->SupportsBytes(request.codec))
                continue;
            std::string attempt_error;
            out.clear();
            const IvpStatus st = backend->DecodeBytes(request, out,
                attempt_error);
            if (st == IVP_STATUS_OK)
            {
                last_backend_.store(backend->Kind());
                return st;
            }
            if (backend->Kind() == IVP_LOAD_BACKEND_CPU)
            {
                // The reference path failed, so the block itself is bad.
                out.clear();
                error = attempt_error;
                return st;
            }
            // A backend that claimed the codec but could not decode it is exactly
            // what hardware_fallbacks counts (§7.1); the block is retried below.
            fallbacks_.fetch_add(1);
            if (first_error.empty())
                first_error = attempt_error;
        }
        out.clear();
        error = first_error.empty()
            ? "no decode backend supports codec " + std::to_string(request.codec)
            : first_error;
        return IVP_STATUS_UNSUPPORTED;
    }

    IvpStatus BackendSet::DecodePixels(const DecodeBlockRequest& request,
        DecodedTile& out, std::string& error)
    {
        std::string first_error;
        for (const auto& backend : Ordered())
        {
            if (!backend->SupportsPixels(request.codec))
                continue;
            std::string attempt_error;
            DecodedTile attempt;
            const IvpStatus st = backend->DecodePixels(request, attempt,
                attempt_error);
            if (st == IVP_STATUS_OK)
            {
                last_backend_.store(backend->Kind());
                out = std::move(attempt);
                return st;
            }
            if (backend->Kind() == IVP_LOAD_BACKEND_CPU)
            {
                error = attempt_error;
                return st;
            }
            fallbacks_.fetch_add(1);
            if (first_error.empty())
                first_error = attempt_error;
        }
        error = first_error.empty()
            ? "no decode backend decodes codec " + std::to_string(request.codec)
            : first_error;
        return IVP_STATUS_UNSUPPORTED;
    }
} // namespace imageloader
