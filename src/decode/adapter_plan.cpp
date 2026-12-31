#include "adapter_plan.h"

#include <cctype>
#include <cstdio>

#include "imageloader/loader_contract.h"

namespace imageloader
{
namespace adapter_plan
{
    namespace
    {
        std::string Lower(std::string text)
        {
            for (char& c : text)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return text;
        }

        std::string Trim(const std::string& text)
        {
            const size_t first = text.find_first_not_of(" \t");
            if (first == std::string::npos)
                return std::string();
            const size_t last = text.find_last_not_of(" \t");
            return text.substr(first, last - first + 1);
        }

        // One half of a LUID: at most eight hex digits, with an optional 0x.
        bool ParseHalf(const std::string& text, uint32_t& out)
        {
            size_t at = 0;
            if (text.size() >= 2 && text[0] == '0' &&
                (text[1] == 'x' || text[1] == 'X'))
                at = 2;
            const size_t digits = text.size() - at;
            if (digits == 0 || digits > 8)
                return false;
            uint32_t value = 0;
            for (size_t i = at; i < text.size(); ++i)
            {
                const char c = text[i];
                uint32_t nibble = 0;
                if (c >= '0' && c <= '9')
                    nibble = static_cast<uint32_t>(c - '0');
                else if (c >= 'a' && c <= 'f')
                    nibble = static_cast<uint32_t>(c - 'a') + 10u;
                else if (c >= 'A' && c <= 'F')
                    nibble = static_cast<uint32_t>(c - 'A') + 10u;
                else
                    return false;
                value = (value << 4) | nibble;
            }
            out = value;
            return true;
        }

        const char* CodecName(uint32_t codec)
        {
            switch (codec)
            {
            case IVP_LOAD_CODEC_HEVC: return "HEVC";
            case IVP_LOAD_CODEC_AV1: return "AV1";
            default: break;
            }
            return "";
        }

        std::string CodecLabel(uint32_t codec)
        {
            const char* name = CodecName(codec);
            if (name[0] != '\0')
                return name;
            return "codec " + std::to_string(codec);
        }

        bool Serves(const Adapter& adapter, uint32_t codec)
        {
            // A codec id is an IVP_LOAD_CODEC_* value; past the width of the mask
            // nothing can be claimed rather than shifting out of range.
            if (codec >= 32)
                return false;
            return (adapter.codecs & (1u << codec)) != 0;
        }
    } // namespace

    std::string FormatLuid(const Luid& luid)
    {
        char text[48] = {};
        std::snprintf(text, sizeof(text), "0x%08lx:0x%08lx",
            static_cast<unsigned long>(luid.high),
            static_cast<unsigned long>(luid.low));
        return text;
    }

    bool ParseLuid(const std::string& text, Luid& out)
    {
        const std::string trimmed = Trim(text);
        const size_t colon = trimmed.find(':');
        if (colon == std::string::npos || trimmed.find(':', colon + 1) != std::string::npos)
            return false;
        uint32_t high = 0;
        uint32_t low = 0;
        if (!ParseHalf(trimmed.substr(0, colon), high) ||
            !ParseHalf(trimmed.substr(colon + 1), low))
            return false;
        out.high = high;
        out.low = low;
        return true;
    }

    bool MatchesName(const std::string& name, const std::string& fragment)
    {
        if (fragment.empty())
            return false;
        return Lower(name).find(Lower(fragment)) != std::string::npos;
    }

    const char* VerdictName(Verdict verdict)
    {
        switch (verdict)
        {
        case Verdict::Assigned: return "assigned";
        case Verdict::NoSuchAdapter: return "no-such-adapter";
        case Verdict::CodecMissing: return "codec-missing";
        }
        return "";
    }

    std::vector<Choice> Assign(const std::vector<Adapter>& adapters,
        const std::vector<Want>& wants, const std::string& fallback_pin)
    {
        std::vector<Choice> choices;
        choices.reserve(wants.size());
        for (const Want& want : wants)
        {
            Choice choice;
            choice.codec = want.codec;
            // A codec's own pin wins; IMAGELOADER_D3D12_ADAPTER is the pin for
            // codecs that have none, which is the single-card behaviour unchanged.
            const std::string pin = want.pin.empty() ? fallback_pin : want.pin;
            choice.pinned = !pin.empty();

            if (pin.empty())
            {
                // No opinion: the first adapter that serves the codec, in DXGI's
                // own preference ranking. Same answer the single-device pick gave.
                for (size_t i = 0; i < adapters.size(); ++i)
                {
                    if (!Serves(adapters[i], want.codec))
                        continue;
                    choice.adapter = static_cast<int>(i);
                    choice.verdict = Verdict::Assigned;
                    choice.reason = "preferred";
                    break;
                }
                if (choice.adapter < 0)
                    choice.reason = "no-capable-adapter";
                choices.push_back(choice);
                continue;
            }

            Luid luid;
            const bool by_luid = ParseLuid(pin, luid);
            int found = -1;
            for (size_t i = 0; i < adapters.size(); ++i)
            {
                const bool match = by_luid
                    ? (adapters[i].luid.high == luid.high &&
                        adapters[i].luid.low == luid.low)
                    : MatchesName(adapters[i].name, pin);
                if (!match)
                    continue;
                found = static_cast<int>(i);
                break;
            }
            if (found < 0)
            {
                choice.verdict = Verdict::NoSuchAdapter;
                choice.reason = "pinned-not-listed";
                choices.push_back(choice);
                continue;
            }
            if (!Serves(adapters[static_cast<size_t>(found)], want.codec))
            {
                // The card exists but has no decoder for this codec. Falling back
                // to another card would silently ignore the instruction, so the
                // codec stays on the CPU path with the reason on record.
                choice.verdict = Verdict::CodecMissing;
                choice.reason = "pinned-without-codec";
                choices.push_back(choice);
                continue;
            }
            choice.adapter = found;
            choice.verdict = Verdict::Assigned;
            choice.reason = "pinned";
            choices.push_back(choice);
        }
        return choices;
    }

    std::string Describe(const std::vector<Choice>& choices,
        const std::vector<Adapter>& adapters)
    {
        std::string text;
        for (const Choice& choice : choices)
        {
            if (!text.empty())
                text += "; ";
            text += CodecLabel(choice.codec) + " -> ";
            if (choice.adapter >= 0 &&
                static_cast<size_t>(choice.adapter) < adapters.size())
            {
                text += std::to_string(choice.adapter) + " " +
                    adapters[static_cast<size_t>(choice.adapter)].name;
            }
            else
            {
                text += "none";
            }
            text += " (" + choice.reason + ")";
        }
        return text;
    }
}
}
