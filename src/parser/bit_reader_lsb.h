#ifndef IMAGELOADER_BIT_READER_LSB_H
#define IMAGELOADER_BIT_READER_LSB_H

// LSB-first twin of `BitReader`. HEVC/AV1 pack syntax elements MSB-first, but
// JPEG XL (18181-1) packs them the other way: reading starts at the least
// significant bit of the first byte, and the bit read first becomes the least
// significant bit of the value. Sharing one reader would mean re-implementing
// the shift direction for every JPEG XL field, and the failure mode is silent
// wrong geometry rather than a parse error, so the two directions get two
// readers.
//
// The API mirrors `BitReader` on purpose: same accessor names, same clamping,
// same "check Valid() once after parsing" contract (design §9).

#include <cstddef>
#include <cstdint>

namespace imageloader
{
    class LsbBitReader
    {
    public:
        LsbBitReader() = default;
        LsbBitReader(const uint8_t* data, size_t size) { Reset(data, size); }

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

        // The i-th bit read lands in bit i of the result.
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
                    return value;
                }
                const uint32_t bit = (data_[byte_] >> bits_) & 1u;
                value |= bit << i;
                if (++bits_ == 8)
                {
                    bits_ = 0;
                    ++byte_;
                }
            }
            return value;
        }

        bool ReadFlag() { return ReadBits(1) != 0; }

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

    private:
        const uint8_t* data_ = nullptr;
        size_t size_ = 0;
        size_t byte_ = 0;
        int bits_ = 0;
        bool ok_ = true;
    };

} // namespace imageloader

#endif // IMAGELOADER_BIT_READER_LSB_H
