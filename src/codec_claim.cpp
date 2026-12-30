#include "codec_claim.h"

namespace imageloader
{
    bool CodecClaims::Disabled(uint32_t codec) const
    {
        return codec < kCodecClaimSlots && slots_[codec].disabled;
    }

    uint32_t CodecClaims::Failures(uint32_t codec) const
    {
        return codec < kCodecClaimSlots ? slots_[codec].failures : 0;
    }

    bool CodecClaims::NoteFailure(uint32_t codec)
    {
        if (codec >= kCodecClaimSlots)
            return false;
        Slot& slot = slots_[codec];
        if (slot.disabled)
            return false;
        ++slot.failures;
        if (slot.failures < kCodecFailureLimit)
            return false;
        slot.disabled = true;
        return true;
    }

    void CodecClaims::NoteSuccess(uint32_t codec)
    {
        if (codec < kCodecClaimSlots)
            slots_[codec].failures = 0;
    }

    void CodecClaims::Reset()
    {
        for (uint32_t slot = 0; slot < kCodecClaimSlots; ++slot)
            slots_[slot] = Slot{};
    }

} // namespace imageloader
