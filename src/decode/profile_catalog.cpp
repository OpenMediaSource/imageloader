#include "decode/profile_catalog.h"

#include <cctype>
#include <cstdio>
#include <cstring>

#include "imageloader/loader_contract.h"

namespace imageloader
{
namespace profile
{
    namespace
    {
        // Only standards, and only what this build can submit: the GUIDs are the
        // documented D3D12_VIDEO_DECODE_PROFILE_* constants (d3d12video.h), copied
        // here because this file must build without that header. A machine whose
        // driver speaks a private GUID gets no row here — it falls to
        // no-profile-on-this-driver, which is the honest answer, rather than a
        // guess that ends up decoding into a wrong picture (§7.2.2).
        const std::vector<Entry>& Table()
        {
            static const std::vector<Entry> entries = {
                {IVP_LOAD_CODEC_HEVC, 8, Chroma::Yuv420,
                    {0x5b11d51b, 0x2f4c, 0x4452,
                        {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}},
                    "hevc-main"},
                {IVP_LOAD_CODEC_HEVC, 10, Chroma::Yuv420,
                    {0x107af0e0, 0xef1a, 0x4d19,
                        {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}},
                    "hevc-main10"},
                {IVP_LOAD_CODEC_AV1, 8, Chroma::Yuv420,
                    {0xb8be4ccb, 0xcf53, 0x46ba,
                        {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}},
                    "av1-profile0"},
            };
            return entries;
        }

        // Every catalog row for a codec, for an error message that names what the
        // build could have used.
        std::string Names(uint32_t codec)
        {
            std::string names;
            for (const Entry& entry : Table())
            {
                if (entry.codec != codec)
                    continue;
                if (!names.empty())
                    names += ", ";
                names += entry.name;
            }
            return names.empty() ? std::string("no catalog entry") : names;
        }
    } // namespace

    bool Equal(const ProfileId& left, const ProfileId& right)
    {
        return std::memcmp(&left, &right, sizeof(ProfileId)) == 0;
    }

    std::string Format(const ProfileId& id)
    {
        char buffer[40] = {};
        std::snprintf(buffer, sizeof(buffer),
            "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
            id.data1, id.data2, id.data3, id.data4[0], id.data4[1],
            id.data4[2], id.data4[3], id.data4[4], id.data4[5], id.data4[6],
            id.data4[7]);
        return buffer;
    }

    bool ParseId(const std::string& text, ProfileId& out)
    {
        std::string hex;
        hex.reserve(32);
        for (char c : text)
        {
            if (c == '-' || c == '{' || c == '}' || c == ' ')
                continue;
            if (!std::isxdigit(static_cast<unsigned char>(c)))
                return false;
            hex.push_back(c);
        }
        if (hex.size() != 32)
            return false;
        const auto nibble = [](char c) -> uint32_t
        {
            if (c >= '0' && c <= '9')
                return static_cast<uint32_t>(c - '0');
            if (c >= 'a' && c <= 'f')
                return static_cast<uint32_t>(c - 'a' + 10);
            return static_cast<uint32_t>(c - 'A' + 10);
        };
        const auto take = [&nibble, &hex](size_t at, size_t digits) -> uint32_t
        {
            uint32_t value = 0;
            for (size_t i = 0; i < digits; ++i)
                value = (value << 4) | nibble(hex[at + i]);
            return value;
        };
        out.data1 = take(0, 8);
        out.data2 = static_cast<uint16_t>(take(8, 4));
        out.data3 = static_cast<uint16_t>(take(12, 4));
        for (size_t i = 0; i < 8; ++i)
            out.data4[i] = static_cast<uint8_t>(take(16 + 2 * i, 2));
        return true;
    }

    const Entry* FindByName(const std::string& name)
    {
        for (const Entry& entry : Table())
        {
            const char* candidate = entry.name;
            size_t i = 0;
            for (; i < name.size() && candidate[i] != '\0'; ++i)
            {
                if (std::tolower(static_cast<unsigned char>(name[i])) !=
                    std::tolower(static_cast<unsigned char>(candidate[i])))
                    break;
            }
            if (i == name.size() && candidate[i] == '\0')
                return &entry;
        }
        return nullptr;
    }

    const char* ChromaName(Chroma chroma)
    {
        switch (chroma)
        {
        case Chroma::Monochrome:
            return "4:0:0";
        case Chroma::Yuv420:
            return "4:2:0";
        case Chroma::Yuv422:
            return "4:2:2";
        case Chroma::Yuv444:
            return "4:4:4";
        }
        return "unknown chroma";
    }

    const std::vector<Entry>& Entries()
    {
        return Table();
    }

    const Entry* Identify(const ProfileId& id)
    {
        for (const Entry& entry : Table())
        {
            if (Equal(entry.id, id))
                return &entry;
        }
        return nullptr;
    }

    const Entry* Resolve(const Request& request,
        const std::vector<ProfileId>& available, std::string& error)
    {
        const Entry* best = nullptr;
        uint32_t best_surplus = 0;
        bool known = false;
        bool enumerated_any = false;
        for (const Entry& entry : Table())
        {
            if (entry.codec != request.codec)
                continue;
            known = true;
            bool enumerated = false;
            for (const ProfileId& id : available)
            {
                if (Equal(id, entry.id))
                {
                    enumerated = true;
                    break;
                }
            }
            if (!enumerated)
                continue;
            enumerated_any = true;
            if (entry.chroma != request.chroma)
                continue;
            if (entry.bit_depth < request.bit_depth)
                continue;
            const uint32_t surplus = entry.bit_depth - request.bit_depth;
            if (best == nullptr || surplus < best_surplus)
            {
                best = &entry;
                best_surplus = surplus;
            }
        }
        if (best != nullptr)
            return best;

        if (!known)
        {
            error = "no-profile-on-this-driver: codec " +
                std::to_string(request.codec) + " has no catalog entry";
            return nullptr;
        }
        if (!enumerated_any)
        {
            error = "no-profile-on-this-driver: the driver enumerates none of " +
                Names(request.codec);
            return nullptr;
        }
        error = "profile-not-supported-for-this-stream: " +
            std::to_string(request.bit_depth) + "-bit " +
            ChromaName(request.chroma) + " is not carried by " +
            Names(request.codec);
        return nullptr;
    }
}
}
