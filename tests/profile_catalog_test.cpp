// The decode-profile catalog and its selection rule (design §7.2.2). The rule is
// the hardware-free half of capability discovery: what a profile *is* comes from
// the standard GUID constants, whether this machine has one comes from the driver.
// So every case here is a list of "what the driver enumerated" plus a stream
// shape, and the answer must be the same on every machine.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "imageloader/loader_contract.h"
#include "profile_catalog.h"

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

    imageloader::profile::ProfileId IdOf(const char* name)
    {
        for (const imageloader::profile::Entry& entry :
            imageloader::profile::Entries())
        {
            if (std::string(entry.name) == name)
                return entry.id;
        }
        std::printf("FAIL catalog has no row named %s\n", name);
        ++g_failures;
        return imageloader::profile::ProfileId{0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0}};
    }

    const imageloader::profile::Entry* ResolveFor(uint32_t codec,
        uint32_t bit_depth, imageloader::profile::Chroma chroma,
        const std::vector<imageloader::profile::ProfileId>& available,
        std::string* error = nullptr)
    {
        imageloader::profile::Request request;
        request.codec = codec;
        request.bit_depth = bit_depth;
        request.chroma = chroma;
        std::string reason;
        const imageloader::profile::Entry* entry =
            imageloader::profile::Resolve(request, available, reason);
        if (error != nullptr)
            *error = reason;
        return entry;
    }

    std::string Name(const imageloader::profile::Entry* entry)
    {
        return entry == nullptr ? std::string("(none)") : std::string(entry->name);
    }

    // The table is standards-only: these strings are the SDK's own GUID constants,
    // spelled out so a typo in the table cannot pass unnoticed.
    void CheckTable()
    {
        Check(imageloader::profile::Format(IdOf("hevc-main")) ==
                "5b11d51b-2f4c-4452-bcc3-09f2a1160cc0",
            "hevc-main is D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN");
        Check(imageloader::profile::Format(IdOf("hevc-main10")) ==
                "107af0e0-ef1a-4d19-aba8-67a163073d13",
            "hevc-main10 is D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN10");
        Check(imageloader::profile::Format(IdOf("av1-profile0")) ==
                "b8be4ccb-cf53-46ba-8d59-d6b8a6da5d2a",
            "av1-profile0 is D3D12_VIDEO_DECODE_PROFILE_AV1_PROFILE0");
        Check(imageloader::profile::Entries().size() == 3,
            "the catalog holds exactly the three profiles this build drives");
    }

    // An 8-bit stream must use Main even when the driver also exposes Main10: a
    // deeper profile is the fallback, never the preference.
    void CheckPreference()
    {
        const std::vector<imageloader::profile::ProfileId> both = {
            IdOf("hevc-main"), IdOf("hevc-main10")};
        Check(Name(ResolveFor(IVP_LOAD_CODEC_HEVC, 8,
                  imageloader::profile::Chroma::Yuv420, both)) == "hevc-main",
            "8-bit HEVC prefers Main over an also-present Main10");

        const std::vector<imageloader::profile::ProfileId> only10 = {
            IdOf("hevc-main10")};
        Check(Name(ResolveFor(IVP_LOAD_CODEC_HEVC, 8,
                  imageloader::profile::Chroma::Yuv420, only10)) == "hevc-main10",
            "an 8-bit stream lands on Main10 when Main is absent");

        Check(Name(ResolveFor(IVP_LOAD_CODEC_HEVC, 10,
                  imageloader::profile::Chroma::Yuv420, both)) == "hevc-main10",
            "10-bit HEVC lands on Main10");
    }

    // A profile that exists but cannot carry the stream is a refusal with its own
    // reason, not a silent substitution.
    void CheckRefusals()
    {
        const std::vector<imageloader::profile::ProfileId> main = {
            IdOf("hevc-main")};
        std::string error;
        Check(ResolveFor(IVP_LOAD_CODEC_HEVC, 10,
                  imageloader::profile::Chroma::Yuv420, main, &error) == nullptr,
            "10-bit HEVC is refused when only Main is present");
        Check(error.rfind("profile-not-supported-for-this-stream", 0) == 0,
            "that refusal is tagged profile-not-supported-for-this-stream: " + error);

        error.clear();
        Check(ResolveFor(IVP_LOAD_CODEC_HEVC, 8,
                  imageloader::profile::Chroma::Yuv422, main, &error) == nullptr,
            "4:2:2 HEVC is refused by an 4:2:0 profile");
        Check(error.rfind("profile-not-supported-for-this-stream", 0) == 0,
            "the chroma refusal carries the same tag: " + error);

        error.clear();
        Check(ResolveFor(IVP_LOAD_CODEC_AV1, 10,
                  imageloader::profile::Chroma::Yuv420, {IdOf("av1-profile0")},
                  &error) == nullptr,
            "10-bit AV1 is refused when only Profile0 is present");
        Check(error.rfind("profile-not-supported-for-this-stream", 0) == 0,
            "AV1 10-bit refusal is tagged: " + error);
    }

    // Nothing enumerated, or nothing this build knows: the two cases must be told
    // apart in the log, and both must be no-profile-on-this-driver.
    void CheckMissing()
    {
        std::string error;
        Check(ResolveFor(IVP_LOAD_CODEC_HEVC, 8,
                  imageloader::profile::Chroma::Yuv420, {}, &error) == nullptr,
            "an empty enumeration resolves to nothing");
        Check(error.rfind("no-profile-on-this-driver", 0) == 0,
            "empty enumeration is tagged no-profile-on-this-driver: " + error);
        Check(error.find("hevc-main, hevc-main10") != std::string::npos,
            "the reason names every profile the build could have used: " + error);

        // A driver that speaks only private GUIDs describes the machine in the
        // earlier step (adapter/profile enumeration), never here: an unregistered
        // id is not a codec guess.
        const std::vector<imageloader::profile::ProfileId> strangers = {
            {0xed418a9f, 0x010d, 0x4eda, {0x9a, 0xe3, 0x9a, 0x65, 0x35, 0x8d, 0x8d, 0x2e}}};
        error.clear();
        Check(ResolveFor(IVP_LOAD_CODEC_HEVC, 8,
                  imageloader::profile::Chroma::Yuv420, strangers, &error) == nullptr,
            "an unknown profile GUID does not resolve to HEVC");
        Check(error.rfind("no-profile-on-this-driver", 0) == 0,
            "unknown-GUID case is tagged no-profile-on-this-driver: " + error);

        error.clear();
        Check(ResolveFor(IVP_LOAD_CODEC_JPEG, 8,
                  imageloader::profile::Chroma::Yuv420, {}, &error) == nullptr,
            "JPEG has no video decode profile");
        Check(error.find("no catalog entry") != std::string::npos,
            "the JPEG reason says the catalog has no entry: " + error);
    }

    void CheckIdentify()
    {
        const imageloader::profile::Entry* known =
            imageloader::profile::Identify(IdOf("av1-profile0"));
        Check(known != nullptr && known->codec == IVP_LOAD_CODEC_AV1 &&
                known->bit_depth == 8,
            "Identify returns the AV1 Profile0 row");
        const imageloader::profile::ProfileId stranger =
            {0x463707f8, 0xa1d0, 0x4585,
                {0x87, 0x6d, 0x83, 0xaa, 0x6d, 0x60, 0xb8, 0x9e}};
        Check(imageloader::profile::Identify(stranger) == nullptr,
            "Identify does not invent a row for VP9 (not driven by this build)");
    }

    // The override spelling: a log line or a GUID from a driver dump has to be
    // pastable, so both the catalog name and the GUID text are accepted, and
    // anything malformed is rejected instead of half-parsed.
    void CheckParsing()
    {
        using imageloader::profile::ParseId;
        imageloader::profile::ProfileId id{};
        Check(ParseId("5b11d51b-2f4c-4452-bcc3-09f2a1160cc0", id) &&
                imageloader::profile::Equal(id, IdOf("hevc-main")),
            "a canonical GUID text parses back to hevc-main");
        Check(ParseId("{5B11D51B-2F4C-4452-BCC3-09F2A1160CC0}", id) &&
                imageloader::profile::Equal(id, IdOf("hevc-main")),
            "braces and upper case parse the same");
        Check(ParseId("5b11d51b2f4c4452bcc309f2a1160cc0", id) &&
                imageloader::profile::Equal(id, IdOf("hevc-main")),
            "the GUID without separators parses the same");
        Check(!ParseId("5b11d51b-2f4c-4452-bcc3", id),
            "a truncated GUID is rejected");
        Check(!ParseId("hevc-main", id),
            "a name is not a GUID");
        Check(!ParseId("5b11d51b-2f4c-4452-bcc3-09f2a1160czz", id),
            "a non-hex digit is rejected");

        const imageloader::profile::Entry* named =
            imageloader::profile::FindByName("HEVC-Main10");
        Check(named != nullptr &&
                imageloader::profile::Equal(named->id, IdOf("hevc-main10")),
            "FindByName is case-insensitive");
        Check(imageloader::profile::FindByName("hevc") == nullptr,
            "FindByName does not prefix-match a name");
        Check(imageloader::profile::FindByName("hevc-main10x") == nullptr,
            "FindByName does not accept a longer string");
    }
}

int main()
{
    CheckTable();
    CheckPreference();
    CheckRefusals();
    CheckMissing();
    CheckIdentify();
    CheckParsing();
    if (g_failures != 0)
    {
        std::printf("profile catalog test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("profile catalog test: OK\n");
    return 0;
}
