// Withdrawing the hardware claim after repeated failures (design §7.1): the
// counter, the streak reset a single good picture performs, and the reset a new
// device performs. The rule lives in `codec_claim.*` with no D3D header in it, so
// every case here runs on a machine with no device -- which is the point: it can
// only be exercised by hand on hardware that fails on cue.
#include <cstdint>
#include <cstdio>
#include <string>

#include "codec_claim.h"
#include "imageloader/loader_contract.h"

namespace
{
    int g_failures = 0;

    void Check(bool condition, const std::string& what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what.c_str());
        std::fflush(stdout);
        ++g_failures;
    }

    constexpr uint32_t kHevc = IVP_LOAD_CODEC_HEVC;
    constexpr uint32_t kAv1 = IVP_LOAD_CODEC_AV1;

    // The streaks are the whole state; a fresh object per case keeps the cases
    // independent and shows the rule needs nothing from a device.
    uint32_t WithdrawAfter(imageloader::CodecClaims& claims, uint32_t codec)
    {
        uint32_t failures = 0;
        while (!claims.Disabled(codec) && failures < 16)
        {
            claims.NoteFailure(codec);
            ++failures;
        }
        return failures;
    }
}

int main()
{
    imageloader::CodecClaims claims;
    Check(!claims.Disabled(kHevc), "a fresh table claims every codec");
    Check(claims.Failures(kHevc) == 0, "a fresh table starts at zero");

    // Two failures are a streak, not a verdict: the block was already served by
    // the software decoder and the next one may well succeed.
    Check(!claims.NoteFailure(kHevc), "the first failure does not withdraw");
    Check(!claims.NoteFailure(kHevc), "the second failure does not withdraw");
    Check(!claims.Disabled(kHevc), "two failures keep the claim");
    Check(claims.Failures(kHevc) == 2, "two failures are the streak");

    // A good picture is the driver proving it serves this codec: the streak goes
    // back to zero, so the next failures have to start counting again.
    claims.NoteSuccess(kHevc);
    Check(claims.Failures(kHevc) == 0, "success clears the streak");
    Check(!claims.NoteFailure(kHevc), "counting restarts after a success");
    Check(!claims.NoteFailure(kHevc), "and it cannot tip over two short");

    // The third consecutive failure withdraws the claim, and exactly that call
    // reports it: the caller records one warning, not one per failure.
    Check(claims.NoteFailure(kHevc), "the third consecutive failure withdraws");
    Check(claims.Disabled(kHevc), "the claim is gone");
    Check(claims.Failures(kHevc) == imageloader::kCodecFailureLimit,
        "the streak stops at the limit");

    // Further failures of a withdrawn codec change nothing: the source already
    // routes it to software, so the warning must not be rewritten per tile.
    Check(!claims.NoteFailure(kHevc), "a withdrawn claim is not withdrawn twice");
    Check(claims.Failures(kHevc) == imageloader::kCodecFailureLimit,
        "the streak does not grow past the limit");
    claims.NoteSuccess(kHevc);
    Check(claims.Disabled(kHevc),
        "a late success does not resurrect a withdrawn claim");

    // One codec's streak says nothing about another's.
    Check(!claims.Disabled(kAv1), "another codec is still claimed");
    Check(!claims.NoteFailure(kAv1), "another codec counts on its own");
    Check(claims.Failures(kAv1) == 1, "another codec has its own streak");

    // An index outside the table is ignored rather than written past the end.
    const uint32_t far_slot = 4096;
    Check(!claims.NoteFailure(far_slot), "an out-of-range slot is never withdrawn");
    Check(!claims.Disabled(far_slot), "an out-of-range slot is never claimed");
    Check(claims.Failures(far_slot) == 0, "an out-of-range slot has no streak");
    claims.NoteSuccess(far_slot);

    // A new device: everything the old one claimed has to go, because it described
    // hardware that no longer exists. The rebuilt device then gets its own three
    // chances instead of inheriting a latched verdict.
    claims.Reset();
    Check(!claims.Disabled(kHevc), "a reset drops the withdrawn claim");
    Check(claims.Failures(kHevc) == 0, "a reset clears the streak");
    Check(!claims.Disabled(kAv1), "a reset clears every slot");
    Check(WithdrawAfter(claims, kHevc) == imageloader::kCodecFailureLimit,
        "the rebuilt device gets its own three failures");
    Check(claims.Disabled(kHevc), "and the claim goes again on the third one");

    if (g_failures != 0)
    {
        std::printf("codec claim: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("codec claim: all cases pass\n");
    return 0;
}
