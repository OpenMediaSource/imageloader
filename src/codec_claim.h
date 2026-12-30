#ifndef IMAGELOADER_CODEC_CLAIM_H
#define IMAGELOADER_CODEC_CLAIM_H

// Withdrawing the hardware claim for a codec after repeated failures (design
// §7.1). No D3D header appears here on purpose: the rule is arithmetic over a
// per-codec streak, and keeping it behind the graphics API is what made it
// untestable anywhere the machine cannot fail on cue. `GpuContext` owns one of
// these under its mutex and adds only the log line.

#include <cstdint>

namespace imageloader
{
    // Keyed by IVP_LOAD_CODEC_*, the same index space GpuContext uses.
    constexpr uint32_t kCodecClaimSlots = 32;

    // Failed submissions before the claim is withdrawn. One failure is already
    // retried on the CPU for that block; three in a row means the driver will not
    // serve this codec and retrying only costs a doomed submission per tile.
    constexpr uint32_t kCodecFailureLimit = 3;

    class CodecClaims
    {
    public:
        // True once this codec's claim is withdrawn: the source should stop
        // submitting to hardware and let the software decoder take it.
        bool Disabled(uint32_t codec) const;

        // The streak this codec is on, for the log line and the tests.
        uint32_t Failures(uint32_t codec) const;

        // One failed submission. Returns true on the call that withdraws the
        // claim, so the caller records exactly one warning; a further failure of an
        // already withdrawn codec returns false and changes nothing (the block is
        // already routed to software).
        bool NoteFailure(uint32_t codec);

        // One decoded picture: the driver just proved it serves this codec, so the
        // streak goes back to zero.
        void NoteSuccess(uint32_t codec);

        // Nothing here describes a device that no longer exists.
        void Reset();

    private:
        struct Slot
        {
            uint32_t failures = 0;
            bool disabled = false;
        };

        Slot slots_[kCodecClaimSlots] = {};
    };

} // namespace imageloader

#endif // IMAGELOADER_CODEC_CLAIM_H
