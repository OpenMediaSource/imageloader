#include "backend_select.h"

#include <string>

#include "decoder_cpu.h"
#include "decoder_dav1d.h"
#include "decoder_hevc_cpu.h"
#include "decoder_libjxl.h"
#include "decoder_openjpeg.h"
#include "decoder_openjph.h"
#ifdef IMAGELOADER_HAS_D3D12
#include "decoder_d3d12.h"
#endif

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
#ifdef IMAGELOADER_HAS_D3D12
        // Added after the CPU backend, so it is tried before CPU whenever the
        // driver exposes a usable profile and the codec's claim switch is on; on
        // a machine without one it reports itself unavailable and the set behaves
        // as if it were not there. D3D12 is the only hardware API in this build
        // (§7.2), so there is no second hardware backend to order against.
        Add(CreateD3d12Backend());
#endif
        // Registered last, so hardware gets its attempt first and this is the
        // fallback that keeps HEVC working when the driver declines or is not
        // there at all. It reports Kind() == CPU: a failure here is a bad block,
        // not a hardware fallback (§7.1).
        if (HevcSoftwareDecoderAvailable())
            Add(CreateHevcCpuBackend());
        if (Av1SoftwareDecoderAvailable())
            Add(CreateDav1dBackend());
        if (Jpeg2000SoftwareDecoderAvailable())
            Add(CreateOpenJpegBackend());
        // Part 15 block coding only: Part 1 codestreams stay on OpenJPEG, which can
        // decode one tile instead of a whole resolution level.
        if (Htj2kSoftwareDecoderAvailable())
            Add(CreateOpenJphBackend());
        // JPEG XL is a single-codestream format with no hardware profile on the
        // D3D paths, so this is the only backend that claims it (§13.8).
        if (JpegXlSoftwareDecoderAvailable())
            Add(CreateLibJxlBackend());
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

    bool BackendSet::HasAcceleratedCodec(uint32_t codec) const
    {
        for (const auto& backend : backends_)
        {
            if (backend->Kind() == IVP_LOAD_BACKEND_CPU)
                continue;
            if (backend->Available() && backend->Claims(codec))
                return true;
        }
        return false;
    }

    bool BackendSet::CanDecodePixels(uint32_t codec) const
    {
        for (const auto& backend : backends_)
        {
            if (backend->Available() && backend->SupportsPixels(codec))
                return true;
        }
        return false;
    }

    std::vector<std::shared_ptr<IDecodeBackend>> BackendSet::Ordered() const
    {
        // Backends that match the session's preferred hint go first, everything
        // else follows in registration order, and the CPU backend is registered
        // first so it stays last among the non-preferred ones. Unavailable
        // backends are dropped before ordering: they must not be asked, and the
        // CPU path decides alone.
        const uint32_t preferred = preferred_.load();
        std::vector<std::shared_ptr<IDecodeBackend>> ordered;
        ordered.reserve(backends_.size());
        for (const auto& backend : backends_)
        {
            if (WantsBackend(preferred, backend->Kind()) && backend->Available())
                ordered.push_back(backend);
        }
        for (const auto& backend : backends_)
        {
            if (!WantsBackend(preferred, backend->Kind()) &&
                backend->Available())
            {
                ordered.push_back(backend);
            }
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
        // The caller's tile may arrive with a recycled pixel buffer; carry it
        // through the attempts instead of decoding into a bare local and moving
        // it over, which would fault in fresh pages for every tile (design
        // §7.2.6). The first backend that accepts it keeps it.
        std::vector<uint8_t> warm = std::move(out.pixels);
        for (const auto& backend : Ordered())
        {
            if (!backend->SupportsPixels(request.codec))
                continue;
            std::string attempt_error;
            DecodedTile attempt;
            attempt.transient = out.transient;
            attempt.pixels = std::move(warm);
            const IvpStatus st = backend->DecodePixels(request, attempt,
                attempt_error);
            if (st == IVP_STATUS_OK)
            {
                last_backend_.store(backend->Kind());
                out = std::move(attempt);
                return st;
            }
            // Whatever the attempt still holds goes on to the next backend (or
            // back to the caller), so a fallback does not throw the pages away.
            warm = std::move(attempt.pixels);
            if (backend->Kind() == IVP_LOAD_BACKEND_CPU)
            {
                out.pixels = std::move(warm);
                error = attempt_error;
                return st;
            }
            fallbacks_.fetch_add(1);
            if (first_error.empty())
                first_error = attempt_error;
        }
        out.pixels = std::move(warm);
        error = first_error.empty()
            ? "no decode backend decodes codec " + std::to_string(request.codec)
            : first_error;
        return IVP_STATUS_UNSUPPORTED;
    }
} // namespace imageloader
