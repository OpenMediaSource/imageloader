#ifndef IMAGELOADER_BIT_READER_H
#define IMAGELOADER_BIT_READER_H

// Small MSB-first bit reader plus the two framing helpers HEVC and AV1 need to
// turn a compressed block into NAL/OBU spans. Both parsers walk syntax
// elements bit by bit, so the reader is shared instead of duplicated.
//
// MSB-first is what HEVC and AV1 (and the JPEG 2000 packet header) use. Formats
// that pack the opposite way must **not** reuse this class: JPEG XL reads from
// the least significant bit of each byte and takes the first bit read as the
// least significant bit of the value, so it uses `bit_reader_lsb.h`. Using the
// wrong direction does not fail loudly, it returns plausible-looking numbers.
//
// It never reads past the end: every accessor clamps and clears Valid(), which
// is how a malformed block becomes a parse failure rather than an out-of-bounds
// read (design §9: reject before allocating). Callers must check Valid() after
// parsing, not per element.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace imageloader
{
    class BitReader
    {
    public:
        BitReader() = default;
        BitReader(const uint8_t* data, size_t size) { Reset(data, size); }

        void Reset(const uint8_t* data, size_t size)
        {
            data_ = data;
            size_ = size;
            byte_ = 0;
            bits_ = 0;
            ok_ = data != nullptr || size == 0;
        }

        bool Valid() const { return ok_; }
        void Fail() { ok_ = false; }

        bool ByteAligned() const { return bits_ == 0; }
        size_t BitsLeft() const
        {
            const size_t consumed = byte_ * 8 + static_cast<size_t>(bits_);
            const size_t total = size_ * 8;
            return total > consumed ? total - consumed : 0;
        }
        size_t BytePosition() const { return byte_; }

        void AlignToByte()
        {
            if (bits_ != 0)
            {
                bits_ = 0;
                if (byte_ < size_)
                    ++byte_;
            }
        }

        void SkipBits(size_t count)
        {
            const size_t bits = static_cast<size_t>(bits_) + count;
            byte_ += bits / 8;
            bits_ = static_cast<int>(bits % 8);
            if (byte_ > size_)
            {
                byte_ = size_;
                bits_ = 0;
                ok_ = false;
            }
        }

        uint32_t ReadBits(int count)
        {
            if (count <= 0)
                return 0;
            if (count > 32)
            {
                ok_ = false;
                return 0;
            }
            uint32_t value = 0;
            for (int i = 0; i < count; ++i)
            {
                if (byte_ >= size_)
                {
                    ok_ = false;
                    return value << (count - i - 1);
                }
                const uint32_t bit =
                    (data_[byte_] >> (7 - bits_)) & 1u;
                value = (value << 1) | bit;
                if (++bits_ == 8)
                {
                    bits_ = 0;
                    ++byte_;
                }
            }
            return value;
        }

        bool ReadFlag() { return ReadBits(1) != 0; }

        // Peek without consuming; used where a syntax element depends on the
        // next bit (AV1 OBU header, tile-size-present flags, ...).
        uint32_t PeekBits(int count)
        {
            const size_t byte = byte_;
            const int bits = bits_;
            const bool ok = ok_;
            const uint32_t value = ReadBits(count);
            byte_ = byte;
            bits_ = bits;
            ok_ = ok;
            return value;
        }

        // Exp-Golomb, ue(v). Values are capped: a malformed block can otherwise
        // hand back 32 leading zeros and shift by 32.
        uint32_t ReadUe()
        {
            int leading = 0;
            while (leading < 32 && ReadBits(1) == 0)
            {
                if (!ok_)
                    return 0;
                ++leading;
            }
            if (leading >= 32)
            {
                ok_ = false;
                return 0;
            }
            if (leading == 0)
                return 0;
            const uint32_t rest = ReadBits(leading);
            return ((1u << leading) - 1u) + rest;
        }

        int32_t ReadSe()
        {
            const uint32_t value = ReadUe();
            if ((value & 1u) != 0)
                return static_cast<int32_t>((value + 1) / 2);
            return -static_cast<int32_t>(value / 2);
        }

    private:
        const uint8_t* data_ = nullptr;
        size_t size_ = 0;
        size_t byte_ = 0;
        int bits_ = 0;
        bool ok_ = true;
    };

    struct NalSpan
    {
        const uint8_t* data = nullptr;
        size_t size = 0;
    };

    // Splits a compressed block into NAL/OBU-ish spans. Annex B start codes are
    // the shape of an elementary stream; a 4-byte big-endian length prefix is
    // the shape an ISOBMFF sample (HEIF/AVIF) carries. Both are accepted because
    // the same backend serves both containers; detection is on the first bytes,
    // and a block that matches neither fails instead of being guessed at.
    bool SplitBitstream(const uint8_t* data, size_t size,
        std::vector<NalSpan>& out);

    // Removes 00 00 03 -> 00 00 (RBSP unescaping). The parser needs the
    // unescaped bytes; the decoder still receives the original escaped bytes.
    std::vector<uint8_t> StripEmulationPrevention(const uint8_t* data, size_t size);

} // namespace imageloader

#endif // IMAGELOADER_BIT_READER_H
