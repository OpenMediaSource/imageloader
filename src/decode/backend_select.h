#ifndef IMAGELOADER_BACKEND_SELECT_H
#define IMAGELOADER_BACKEND_SELECT_H

#include <atomic>
#include <memory>
#include <vector>

#include "decoder_backend.h"

namespace imageloader
{
    // Owns the registered decode backends and implements §7.1: preferred backend
    // first, then any other backend that claims the codec, and CPU last. A backend
    // that claims a codec but fails at decode time is counted as a fallback and
    // the block is retried on the CPU reference path.
    class BackendSet
    {
    public:
        BackendSet();

        void Add(std::shared_ptr<IDecodeBackend> backend);
        // Session-level hint from IvpLoadViewRequest/TileRequest.preferred_backend;
        // AUTO lets the set pick the first backend that supports the codec.
        void SetPreferred(uint32_t backend);
        uint32_t Preferred() const;

        IvpStatus DecodeBytes(const DecodeBlockRequest& request,
            std::vector<uint8_t>& out, std::string& error);
        IvpStatus DecodePixels(const DecodeBlockRequest& request,
            DecodedTile& out, std::string& error);

        // IVP_LOAD_BACKEND_* of the backend that served the last successful call.
        uint32_t LastBackend() const;
        uint64_t Fallbacks() const;
        // Whether a backend of this kind is registered at all. Availability is
        // deliberately not consulted: this answers "was one compiled and added".
        bool HasKind(uint32_t kind) const;
        // Whether an available, non-CPU backend claims `codec`. This is what INFO
        // derives IVP_LOAD_CAP_HARDWARE_DECODE from, per source, so a machine
        // without a decoder profile never advertises hardware decode.
        bool HasAcceleratedCodec(uint32_t codec) const;
        // Whether an available backend can yield pixels for `codec`. Adapters for
        // pixel-yielding formats ask this before accepting the source so a build
        // without the decoder reports UNSUPPORTED instead of failing at READ_VIEW.
        bool CanDecodePixels(uint32_t codec) const;

    private:
        std::vector<std::shared_ptr<IDecodeBackend>> Ordered() const;

        std::vector<std::shared_ptr<IDecodeBackend>> backends_;
        std::atomic<uint32_t> preferred_{IVP_LOAD_BACKEND_AUTO};
        std::atomic<uint32_t> last_backend_{IVP_LOAD_BACKEND_CPU};
        std::atomic<uint64_t> fallbacks_{0};
    };
} // namespace imageloader

#endif // IMAGELOADER_BACKEND_SELECT_H
