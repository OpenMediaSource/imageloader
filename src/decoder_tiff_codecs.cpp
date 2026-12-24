#include "decoder_backend.h"

#include <algorithm>
#include <cstring>

#include "imageloader/loader_contract.h"

#ifdef IMAGELOADER_HAVE_ZLIB
#include <zlib.h>
#endif

namespace imageloader
{
    namespace
    {
        IvpStatus DecodeNone(const uint8_t* data, size_t size,
            size_t expected_limit, size_t min_expected,
            std::vector<uint8_t>& out, std::string& error)
        {
            const size_t take = std::min(size, expected_limit);
            if (take < min_expected)
            {
                error = "truncated uncompressed tile";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            out.assign(data, data + take);
            return IVP_STATUS_OK;
        }

        IvpStatus DecodePackBits(const uint8_t* data, size_t size,
            size_t expected_limit, size_t min_expected,
            std::vector<uint8_t>& out, std::string& error)
        {
            out.clear();
            out.reserve(std::min(expected_limit, size * 2u + 64u));
            size_t i = 0;
            while (i < size && out.size() < expected_limit)
            {
                const int n = static_cast<int8_t>(data[i++]);
                if (n >= 0)
                {
                    const size_t count = static_cast<size_t>(n) + 1u;
                    if (count > size - i)
                    {
                        error = "truncated PackBits literal";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    if (out.size() + count > expected_limit)
                    {
                        error = "PackBits tile expands past expected size";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    out.insert(out.end(), data + i, data + i + count);
                    i += count;
                }
                else if (n != -128)
                {
                    if (i >= size)
                    {
                        error = "truncated PackBits run";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    const size_t count = static_cast<size_t>(1 - n);
                    if (out.size() + count > expected_limit)
                    {
                        error = "PackBits tile expands past expected size";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    out.insert(out.end(), count, data[i++]);
                }
            }
            if (out.size() < min_expected)
            {
                error = "PackBits tile is shorter than expected";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            return IVP_STATUS_OK;
        }

        IvpStatus DecodeLzw(const uint8_t* data, size_t size,
            size_t expected_limit, size_t min_expected,
            std::vector<uint8_t>& out, std::string& error)
        {
            constexpr int kClear = 256;
            constexpr int kEoi = 257;
            constexpr int kMaxCodes = 4096;

            uint16_t prefix[kMaxCodes];
            uint8_t suffix[kMaxCodes];
            uint8_t first[kMaxCodes];
            uint8_t stack[kMaxCodes];
            int length[kMaxCodes];

            auto reset = [&]() {
                for (int i = 0; i < 256; ++i)
                {
                    prefix[i] = static_cast<uint16_t>(i);
                    suffix[i] = static_cast<uint8_t>(i);
                    first[i] = static_cast<uint8_t>(i);
                    length[i] = 1;
                }
            };
            reset();

            out.clear();
            out.reserve(std::min(expected_limit, data ? size * 3u : 0u));

            size_t bit_pos = 0;
            int code_size = 9;
            int next_code = 258;
            int previous = -1;

            auto read_code = [&](int& code) -> bool {
                if (bit_pos + static_cast<size_t>(code_size) > size * 8u)
                    return false;
                uint32_t value = 0;
                for (int b = 0; b < code_size; ++b)
                {
                    const size_t p = bit_pos + static_cast<size_t>(b);
                    const uint8_t byte = data[p >> 3];
                    const int bit = (byte >> (7 - (p & 7))) & 1;
                    value = (value << 1) | static_cast<uint32_t>(bit);
                }
                bit_pos += static_cast<size_t>(code_size);
                code = static_cast<int>(value);
                return true;
            };

            auto emit = [&](int code) -> bool {
                if (code < 0 || code >= next_code)
                    return false;
                int len = length[code];
                if (out.size() + static_cast<size_t>(len) > expected_limit)
                    return false;
                int c = code;
                int pos = len;
                while (c >= 0 && pos > 0)
                {
                    stack[--pos] = suffix[c];
                    if (prefix[c] == c || c < 256)
                        break;
                    c = prefix[c];
                }
                out.insert(out.end(), stack, stack + len);
                return true;
            };

            while (out.size() < expected_limit)
            {
                int code = 0;
                if (!read_code(code))
                    break;
                if (code == kClear)
                {
                    reset();
                    code_size = 9;
                    next_code = 258;
                    previous = -1;
                    continue;
                }
                if (code == kEoi)
                    break;
                if (code > next_code || (code == next_code && previous < 0))
                {
                    error = "invalid LZW code";
                    return IVP_STATUS_PLUGIN_ERROR;
                }
                if (previous < 0)
                {
                    if (code > 255 || !emit(code))
                    {
                        error = "invalid LZW stream";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    previous = code;
                    continue;
                }
                int current_first = 0;
                if (code < next_code)
                {
                    current_first = first[code];
                    if (!emit(code))
                    {
                        error = "LZW tile expands past expected size";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                }
                else
                {
                    current_first = first[previous];
                    if (!emit(previous))
                    {
                        error = "LZW tile expands past expected size";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    if (out.size() + 1u > expected_limit)
                    {
                        error = "LZW tile expands past expected size";
                        return IVP_STATUS_PLUGIN_ERROR;
                    }
                    out.push_back(static_cast<uint8_t>(current_first));
                }
                if (next_code < kMaxCodes)
                {
                    prefix[next_code] = static_cast<uint16_t>(previous);
                    suffix[next_code] = static_cast<uint8_t>(current_first);
                    first[next_code] = first[previous];
                    length[next_code] = length[previous] + 1;
                    ++next_code;
                    if (next_code == (1 << code_size) - 1 && code_size < 12)
                        ++code_size;
                }
                previous = code;
            }
            if (out.size() < min_expected)
            {
                error = "LZW tile is shorter than expected";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            return IVP_STATUS_OK;
        }

        IvpStatus DecodeDeflate(const uint8_t* data, size_t size,
            size_t expected_limit, size_t min_expected,
            std::vector<uint8_t>& out, std::string& error)
        {
#ifdef IMAGELOADER_HAVE_ZLIB
            if (data == nullptr || size == 0)
            {
                error = "empty deflate tile";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            z_stream stream{};
            if (inflateInit(&stream) != Z_OK)
            {
                error = "zlib inflateInit failed";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            out.resize(expected_limit + 1u);
            stream.next_in = const_cast<Bytef*>(data);
            stream.avail_in = static_cast<uInt>(size);
            stream.next_out = out.data();
            stream.avail_out = static_cast<uInt>(out.size());

            int ret = Z_OK;
            while (ret == Z_OK)
            {
                ret = inflate(&stream, Z_NO_FLUSH);
                if (stream.avail_in == 0 && stream.avail_out > 0 && ret == Z_BUF_ERROR)
                    break;
            }
            const size_t produced = stream.total_out;
            const int zret = ret;
            inflateEnd(&stream);
            if (produced > expected_limit)
            {
                error = "deflate tile expands past expected size";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (zret != Z_STREAM_END && produced < min_expected)
            {
                error = "deflate stream is truncated";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            if (produced < min_expected)
            {
                error = "deflate tile is shorter than expected";
                return IVP_STATUS_PLUGIN_ERROR;
            }
            out.resize(produced);
            return IVP_STATUS_OK;
#else
            (void)data;
            (void)size;
            (void)expected_limit;
            (void)min_expected;
            (void)out;
            error = "TIFF Deflate support is not built (zlib was not found)";
            return IVP_STATUS_UNSUPPORTED;
#endif
        }
    } // namespace

    uint32_t MapTiffCompression(uint32_t compression)
    {
        switch (compression)
        {
        case 1: return IVP_LOAD_CODEC_TIFF_NONE;
        case 5: return IVP_LOAD_CODEC_TIFF_LZW;
        case 8:
        case 32946: return IVP_LOAD_CODEC_TIFF_DEFLATE;
        case 32773: return IVP_LOAD_CODEC_TIFF_PACKBITS;
        case 7: return IVP_LOAD_CODEC_JPEG;
        case 34712:
        case 33003:
        case 33004: return IVP_LOAD_CODEC_JPEG2000;
        default: return IVP_LOAD_CODEC_UNKNOWN;
        }
    }

    IvpStatus DecodeTiffBlock(uint32_t tiff_compression, const uint8_t* data,
        size_t size, size_t expected_limit, size_t min_expected,
        std::vector<uint8_t>& out, std::string& error)
    {
        switch (tiff_compression)
        {
        case 1:
            return DecodeNone(data, size, expected_limit, min_expected, out, error);
        case 32773:
            return DecodePackBits(data, size, expected_limit, min_expected, out, error);
        case 5:
            return DecodeLzw(data, size, expected_limit, min_expected, out, error);
        case 8:
        case 32946:
            return DecodeDeflate(data, size, expected_limit, min_expected, out, error);
        default:
            error = "unsupported TIFF compression " + std::to_string(tiff_compression);
            return IVP_STATUS_UNSUPPORTED;
        }
    }

    std::vector<uint8_t> CombineJpegTables(const std::vector<uint8_t>& tables,
        const uint8_t* tile, size_t tile_size)
    {
        if (tables.empty())
            return std::vector<uint8_t>(tile, tile + tile_size);
        std::vector<uint8_t> out = tables;
        if (out.size() >= 2 && out.back() == 0xd9 && out[out.size() - 2] == 0xff)
            out.resize(out.size() - 2);
        if (tile_size >= 2 && tile[0] == 0xff && tile[1] == 0xd8)
        {
            tile += 2;
            tile_size -= 2;
        }
        if (out.empty() || out[0] != 0xff || out.size() < 2 || out[1] != 0xd8)
        {
            out.insert(out.begin(), {0xff, 0xd8});
        }
        out.insert(out.end(), tile, tile + tile_size);
        if (out.size() < 2 || out[out.size() - 2] != 0xff || out.back() != 0xd9)
            out.push_back(0xd9);
        return out;
    }
} // namespace imageloader
