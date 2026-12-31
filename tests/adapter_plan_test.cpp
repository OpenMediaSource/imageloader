// Which GPU serves which codec (N-17c), without a GPU (design §7.2.2).
//
// The assignment is arithmetic over identities — a LUID, a name fragment, and the
// codecs a device answered a profile for — so it lives in
// src/decode/adapter_plan.*, free of d3d12.h/dxgi.h. This asserts the two cases a
// machine reproduces only by luck: a pin that names nothing, and a pin whose card
// has no decoder for the codec that asked.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "adapter_plan.h"

namespace
{
    int g_failures = 0;

    void Check(bool condition, const char* what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what);
        std::fflush(stdout);
        ++g_failures;
    }

    namespace plan = imageloader::adapter_plan;
    constexpr uint32_t kHevc = 15;
    constexpr uint32_t kAv1 = 14;

    uint32_t Mask(uint32_t codec)
    {
        return 1u << codec;
    }

    plan::Adapter Card(const char* name, uint32_t high, uint32_t low,
        uint32_t codecs)
    {
        plan::Adapter adapter;
        adapter.name = name;
        adapter.luid.high = high;
        adapter.luid.low = low;
        adapter.codecs = codecs;
        return adapter;
    }

    const plan::Choice* Find(const std::vector<plan::Choice>& choices,
        uint32_t codec)
    {
        for (const plan::Choice& choice : choices)
        {
            if (choice.codec == codec)
                return &choice;
        }
        return nullptr;
    }

    void TestLuidText()
    {
        plan::Luid luid;
        luid.high = 0x00000001u;
        luid.low = 0x5e780000u;
        Check(plan::FormatLuid(luid) == "0x00000001:0x5e780000",
            "a LUID formats the way the logs print it");

        plan::Luid parsed;
        Check(plan::ParseLuid("0x00000001:0x5e780000", parsed),
            "a formatted LUID parses back");
        Check(parsed.high == luid.high && parsed.low == luid.low,
            "the round trip keeps both halves");

        Check(plan::ParseLuid("1:5e78", parsed) && parsed.high == 1 &&
                parsed.low == 0x5e78u,
            "0x and the leading zeros are optional");
        Check(plan::ParseLuid(" 0X0000000A:0x0000FFFF ", parsed) &&
                parsed.high == 10u && parsed.low == 0xffffu,
            "spaces, an upper-case prefix and upper-case digits are accepted");

        // A half-read LUID would be worse than a rejected one: it would pin a codec
        // to adapter 0 without a word in the log.
        Check(!plan::ParseLuid("0x00000001", parsed),
            "one half alone is not a LUID");
        Check(!plan::ParseLuid("0x00000001:0x5e78:0", parsed),
            "a second colon is rejected");
        Check(!plan::ParseLuid("0x000000001:0x5e78", parsed),
            "nine digits are rejected rather than truncated");
        Check(!plan::ParseLuid("0x0000000g:0x5e78", parsed),
            "a non-hex digit is rejected");
        Check(!plan::ParseLuid(":", parsed), "an empty LUID is rejected");
        Check(!plan::ParseLuid("", parsed), "empty text is rejected");
    }

    void TestNameMatch()
    {
        Check(plan::MatchesName("NVIDIA GeForce GTX 960", "geforce"),
            "the fragment matches case-insensitively");
        Check(plan::MatchesName("NVIDIA GeForce GTX 960", "GTX 960"),
            "a longer fragment matches too");
        Check(!plan::MatchesName("Intel(R) UHD Graphics 630", "geforce"),
            "a fragment that is not there does not match");
        Check(!plan::MatchesName("anything", ""),
            "an empty fragment matches nothing");
    }

    void TestDefaultAssignment()
    {
        const std::vector<plan::Adapter> adapters = {
            Card("Intel(R) UHD Graphics 630", 0, 0x0001, Mask(kHevc) | Mask(kAv1)),
            Card("NVIDIA GeForce GTX 960", 0, 0x0002, Mask(kHevc)),
        };
        const std::vector<plan::Want> wants = {{kHevc, ""}, {kAv1, ""}};
        const std::vector<plan::Choice> choices = plan::Assign(adapters, wants, "");

        Check(choices.size() == 2, "one choice per wanted codec");
        const plan::Choice* hevc = Find(choices, kHevc);
        const plan::Choice* av1 = Find(choices, kAv1);
        Check(hevc != nullptr && av1 != nullptr, "both codecs are in the result");
        if (hevc == nullptr || av1 == nullptr)
            return;
        Check(hevc->adapter == 0 && hevc->reason == "preferred",
            "with no pin the first capable adapter serves HEVC");
        Check(av1->adapter == 0, "and the same one serves AV1, as before N-17c");
        Check(!hevc->pinned && !av1->pinned, "no pin means not pinned");
        Check(plan::Describe(choices, adapters) ==
                "HEVC -> 0 Intel(R) UHD Graphics 630 (preferred); "
                "AV1 -> 0 Intel(R) UHD Graphics 630 (preferred)",
            "the description is one fragment naming each codec's card");
    }

    void TestOneCodecMissing()
    {
        const std::vector<plan::Adapter> adapters = {
            Card("Only HEVC here", 0, 0x0001, Mask(kHevc)),
        };
        const std::vector<plan::Want> wants = {{kHevc, ""}, {kAv1, ""}};
        const std::vector<plan::Choice> choices = plan::Assign(adapters, wants, "");
        const plan::Choice* av1 = Find(choices, kAv1);
        Check(av1 != nullptr && av1->adapter < 0 &&
                av1->verdict == plan::Verdict::NoSuchAdapter &&
                av1->reason == "no-capable-adapter",
            "a codec no adapter serves stays off the hardware path");
        Check(plan::Describe(choices, adapters).find("AV1 -> none") !=
                std::string::npos,
            "and the description says none");
    }

    void TestSplitByPin()
    {
        // The shape N-17c exists for: HEVC on the discrete card, AV1 on the iGPU,
        // by LUID so two identical card names cannot be confused.
        const std::vector<plan::Adapter> adapters = {
            Card("Intel(R) UHD Graphics 630", 0x00000000, 0x00000001,
                Mask(kHevc) | Mask(kAv1)),
            Card("Intel(R) UHD Graphics 630", 0x00000000, 0x00000002,
                Mask(kHevc) | Mask(kAv1)),
        };
        const std::vector<plan::Want> wants = {
            {kHevc, "0x00000000:0x00000002"},
            {kAv1, "0x00000000:0x00000001"},
        };
        const std::vector<plan::Choice> choices = plan::Assign(adapters, wants, "");
        const plan::Choice* hevc = Find(choices, kHevc);
        const plan::Choice* av1 = Find(choices, kAv1);
        Check(hevc != nullptr && hevc->adapter == 1 && hevc->reason == "pinned",
            "HEVC goes to the pinned LUID");
        Check(av1 != nullptr && av1->adapter == 0 && av1->reason == "pinned",
            "AV1 goes to its own pinned LUID");
        Check(hevc != nullptr && av1 != nullptr && hevc->pinned && av1->pinned,
            "both report as pinned");
    }

    void TestPinByName()
    {
        const std::vector<plan::Adapter> adapters = {
            Card("NVIDIA GeForce GTX 960", 0, 0x0001, Mask(kHevc)),
            Card("Microsoft Basic Render Driver", 0, 0x0002, Mask(kHevc)),
        };
        const std::vector<plan::Want> wants = {{kHevc, "geforce"}};
        const std::vector<plan::Choice> choices = plan::Assign(adapters, wants, "");
        const plan::Choice* hevc = Find(choices, kHevc);
        Check(hevc != nullptr && hevc->adapter == 0 && hevc->reason == "pinned",
            "a name fragment pins by description");
    }

    void TestPinNamesNothing()
    {
        const std::vector<plan::Adapter> adapters = {
            Card("NVIDIA GeForce GTX 960", 0, 0x0001, Mask(kHevc) | Mask(kAv1)),
        };
        const std::vector<plan::Want> wants = {{kHevc, "0xdeadbeef:0x1"}};
        const std::vector<plan::Choice> choices = plan::Assign(adapters, wants, "");
        const plan::Choice* hevc = Find(choices, kHevc);
        Check(hevc != nullptr && hevc->adapter < 0 &&
                hevc->verdict == plan::Verdict::NoSuchAdapter &&
                hevc->reason == "pinned-not-listed",
            "a pin that names no enumerated adapter refuses instead of falling back");
    }

    void TestPinWithoutCodec()
    {
        // Pinned to the card that cannot decode the codec: an instruction that
        // cannot be honoured stays on the CPU path, it does not move to another GPU.
        const std::vector<plan::Adapter> adapters = {
            Card("AV1 only", 0, 0x0001, Mask(kAv1)),
            Card("HEVC only", 0, 0x0002, Mask(kHevc)),
        };
        const std::vector<plan::Want> wants = {{kHevc, "av1 only"}};
        const std::vector<plan::Choice> choices = plan::Assign(adapters, wants, "");
        const plan::Choice* hevc = Find(choices, kHevc);
        Check(hevc != nullptr && hevc->adapter < 0 &&
                hevc->verdict == plan::Verdict::CodecMissing &&
                hevc->reason == "pinned-without-codec",
            "a pin to a card without that decoder is a refusal, not a reroute");
    }

    void TestFallbackPin()
    {
        const std::vector<plan::Adapter> adapters = {
            Card("first", 0, 0x0001, Mask(kHevc) | Mask(kAv1)),
            Card("second", 0, 0x0002, Mask(kHevc) | Mask(kAv1)),
        };
        // IMAGELOADER_D3D12_ADAPTER applies to codecs with no pin of their own...
        const std::vector<plan::Want> wants = {{kHevc, ""}, {kAv1, ""}};
        std::vector<plan::Choice> choices = plan::Assign(adapters, wants, "second");
        const plan::Choice* hevc = Find(choices, kHevc);
        const plan::Choice* av1 = Find(choices, kAv1);
        Check(hevc != nullptr && hevc->adapter == 1 && hevc->reason == "pinned",
            "the generic pin still pins every codec, as before");
        Check(av1 != nullptr && av1->adapter == 1, "including the second codec");

        // ...but a codec's own pin wins over it.
        const std::vector<plan::Want> mixed = {{kHevc, "first"}, {kAv1, ""}};
        choices = plan::Assign(adapters, mixed, "second");
        hevc = Find(choices, kHevc);
        av1 = Find(choices, kAv1);
        Check(hevc != nullptr && hevc->adapter == 0,
            "a codec's own pin overrides the generic one");
        Check(av1 != nullptr && av1->adapter == 1,
            "while the codec without a pin keeps the generic one");
    }

    void TestFallbackIgnoredWhenDefaultMissing()
    {
        // A generic pin that names nothing used to fail the whole pick; now it must
        // fail per codec, with the reason attached to each.
        const std::vector<plan::Adapter> adapters = {
            Card("NVIDIA GeForce GTX 960", 0, 0x0001, Mask(kHevc) | Mask(kAv1)),
        };
        const std::vector<plan::Want> wants = {{kHevc, ""}, {kAv1, ""}};
        const std::vector<plan::Choice> choices =
            plan::Assign(adapters, wants, "0xdeadbeef:0x1");
        for (const plan::Choice& choice : choices)
        {
            Check(choice.adapter < 0 && choice.reason == "pinned-not-listed",
                "a generic pin that matches nothing is reported per codec");
        }
    }
}

int main()
{
    TestLuidText();
    TestNameMatch();
    TestDefaultAssignment();
    TestOneCodecMissing();
    TestSplitByPin();
    TestPinByName();
    TestPinNamesNothing();
    TestPinWithoutCodec();
    TestFallbackPin();
    TestFallbackIgnoredWhenDefaultMissing();
    if (g_failures != 0)
    {
        std::printf("%d adapter-plan assertion(s) failed\n", g_failures);
        return 1;
    }
    std::printf("adapter plan: ok\n");
    return 0;
}
