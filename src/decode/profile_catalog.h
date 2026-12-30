#ifndef IMAGELOADER_PROFILE_CATALOG_H
#define IMAGELOADER_PROFILE_CATALOG_H

// The decode profiles this build knows how to drive, and the rule that picks one
// for a bitstream (design §7.2.2). Hardware-free by construction: every row is a
// *standard* profile GUID from d3d12video.h, so a different machine only changes
// which of them the driver enumerates — never this file.
//
// Deliberately free of d3d12.h / guiddef.h so the table and its rule build on
// every platform and can be tested without a GPU (imageloader_profile_catalog_test
// runs in the CPU-only tree).

#include <cstdint>
#include <string>
#include <vector>

namespace imageloader
{
namespace profile
{
    // The 16 bytes of a profile identity. D3D12 spells the same bytes as GUID
    // (DWORD / WORD / WORD / BYTE[8], same field order), so gpu_context.cpp copies
    // between the two and nothing else in the tree has to know both.
    struct ProfileId
    {
        uint32_t data1;
        uint16_t data2;
        uint16_t data3;
        uint8_t data4[8];
    };

    bool Equal(const ProfileId& left, const ProfileId& right);

    // "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", for logs and diagnostics.
    std::string Format(const ProfileId& id);

    // Reads a GUID back from text: dashes, braces and spaces may be present or
    // absent, hex digits may be either case. Anything else is rejected rather than
    // half-parsed.
    bool ParseId(const std::string& text, ProfileId& out);

    // Bitstream chroma layout, in the numbering the parsers already emit
    // (DXVA's chroma_format_idc: 1 = 4:2:0, 2 = 4:2:2, 3 = 4:4:4).
    enum class Chroma : uint32_t
    {
        Monochrome = 0,
        Yuv420 = 1,
        Yuv422 = 2,
        Yuv444 = 3,
    };

    const char* ChromaName(Chroma chroma);

    // What the bitstream says about itself. Nothing here is an assumption about a
    // machine: the request is read off the stream, the answer comes from the list
    // the driver enumerated.
    struct Request
    {
        uint32_t codec = 0;
        uint32_t bit_depth = 8;
        Chroma chroma = Chroma::Yuv420;
    };

    struct Entry
    {
        uint32_t codec;
        uint32_t bit_depth;
        Chroma chroma;
        ProfileId id;
        const char* name;
    };

    // Ranked rows, most preferred first.
    const std::vector<Entry>& Entries();

    // The row whose name matches `name` case-insensitively, or nullptr. Names are
    // the catalog's own ("hevc-main"), which is the spelling a log prints.
    const Entry* FindByName(const std::string& name);

    // Picks the entry that should decode `request` among the ids present in
    // `available` (§7.2.2). Preference, in order: same codec, same chroma, bit
    // depth at least what the stream needs, and the closest such bit depth — so an
    // 8-bit stream uses Main even when the driver also exposes Main10. `error`
    // starts with a reason tag: no-profile-on-this-driver /
    // profile-not-supported-for-this-stream.
    const Entry* Resolve(const Request& request,
        const std::vector<ProfileId>& available, std::string& error);

    // The row for an id, or nullptr for an id the catalog does not register. Lets
    // a diagnostic tell "the driver exposes a profile this build does not drive"
    // from "the driver exposes nothing".
    const Entry* Identify(const ProfileId& id);
}
}

#endif
