#include "decoder_d3d11.h"

#include "gpu_context.h"

namespace imageloader
{
    namespace
    {
        class D3d11Backend : public IDecodeBackend
        {
        public:
            const char* Name() const override { return "d3d11-video"; }

            uint32_t Kind() const override { return IVP_LOAD_BACKEND_HARDWARE; }

            // Unavailable on a machine without a hardware D3D11 device. The set
            // then behaves exactly as a CPU-only build, which is the contract's
            // requirement for "the plugin reports what it can actually do".
            bool Available() const override
            {
                return GpuContext::Instance().Available();
            }

            // Both capability axes stay false: the device can be asked about a
            // codec (see GpuContext::HasProfile/AcceptsBlock), but turning an
            // HEVC or AV1 block into samples needs the picture-parameter parsers
            // that this stage does not carry. Claiming the codec here would make
            // every block count as a hardware failure and pollute
            // hardware_fallbacks, so the honest answer is "not this backend".
            bool SupportsBytes(uint32_t codec) const override
            {
                (void)codec;
                return false;
            }

            bool SupportsPixels(uint32_t codec) const override
            {
                (void)codec;
                return false;
            }

            IvpStatus DecodePixels(const DecodeBlockRequest& request,
                DecodedTile& out, std::string& error) override
            {
                (void)out;
                error = "d3d11-video: no decoder for codec " +
                    std::to_string(request.codec);
                return IVP_STATUS_UNSUPPORTED;
            }
        };
    } // namespace

    std::shared_ptr<IDecodeBackend> CreateD3d11Backend()
    {
        return std::make_shared<D3d11Backend>();
    }
} // namespace imageloader
