#include "bit_reader.h"

namespace imageloader
{
    namespace
    {
        // Finds the next start code (00 00 01 or 00 00 00 01) at or after |from|.
        bool FindStartCode(const uint8_t* data, size_t size, size_t from,
            size_t& position, size_t& prefix)
        {
            for (size_t i = from; i + 3 <= size; ++i)
            {
                if (data[i] != 0 || data[i + 1] != 0)
                    continue;
                if (data[i + 2] == 1)
                {
                    position = i;
                    prefix = 3;
                    return true;
                }
                if (i + 4 <= size && data[i + 2] == 0 && data[i + 3] == 1)
                {
                    position = i;
                    prefix = 4;
                    return true;
                }
            }
            return false;
        }

        bool SplitAnnexB(const uint8_t* data, size_t size,
            std::vector<NalSpan>& out)
        {
            size_t position = 0;
            size_t prefix = 0;
            if (!FindStartCode(data, size, 0, position, prefix))
                return false;

            // Bytes before the first start code are junk (some exporters leave a
            // stray 00); the span list simply starts at the first NAL.
            size_t current = position + prefix;
            while (current <= size)
            {
                size_t next = 0;
                size_t next_prefix = 0;
                const bool found =
                    FindStartCode(data, size, current, next, next_prefix);
                const size_t end = found ? next : size;
                // Trailing zero bytes belong to the next start code prefix.
                size_t trimmed = end;
                while (trimmed > current && data[trimmed - 1] == 0)
                    --trimmed;
                if (trimmed > current)
                    out.push_back(NalSpan{data + current, trimmed - current});
                if (!found)
                    break;
                current = next + next_prefix;
            }
            return !out.empty();
        }

        bool SplitLengthPrefixed(const uint8_t* data, size_t size,
            std::vector<NalSpan>& out)
        {
            size_t offset = 0;
            while (offset + 4 <= size)
            {
                const size_t length = (static_cast<size_t>(data[offset]) << 24) |
                    (static_cast<size_t>(data[offset + 1]) << 16) |
                    (static_cast<size_t>(data[offset + 2]) << 8) |
                    static_cast<size_t>(data[offset + 3]);
                offset += 4;
                if (length == 0 || length > size - offset)
                    return false;
                out.push_back(NalSpan{data + offset, length});
                offset += length;
            }
            if (offset != size)
                return false;
            return !out.empty();
        }
    } // namespace

    bool SplitBitstream(const uint8_t* data, size_t size,
        std::vector<NalSpan>& out)
    {
        out.clear();
        if (data == nullptr || size < 4)
            return false;

        // Annex B first: the first bytes decide, and a length-prefixed sample
        // essentially never starts with 00 00 01 (it would declare a 1-byte
        // NAL, which no encoder produces for a slice).
        if ((data[0] == 0 && data[1] == 0 && data[2] == 1) ||
            (size >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 &&
                data[3] == 1))
        {
            if (SplitAnnexB(data, size, out))
                return true;
        }
        if (SplitLengthPrefixed(data, size, out))
            return true;
        out.clear();
        return SplitAnnexB(data, size, out);
    }

    std::vector<uint8_t> StripEmulationPrevention(const uint8_t* data,
        size_t size)
    {
        std::vector<uint8_t> out;
        out.reserve(size);
        int zeros = 0;
        for (size_t i = 0; i < size; ++i)
        {
            const uint8_t byte = data[i];
            if (byte == 0x03 && zeros == 2)
            {
                zeros = 0;
                continue;
            }
            zeros = byte == 0 ? zeros + 1 : 0;
            out.push_back(byte);
        }
        return out;
    }
} // namespace imageloader
