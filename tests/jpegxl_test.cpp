// JPEG XL container path (design §13.8, step 5a): the signature box, the box
// walk that finds `jxlc`/`jxlp`, and the codestream SizeHeader are the whole of
// this step, so the test pins geometry and codestream ranges on synthetic
// headers and pins the rejection of malformed boxes. It never asks for pixels:
// with no libjxl backend compiled in, DecodeTile must answer UNSUPPORTED (not
// crash, not fake data), exactly like the JPEG 2000 adapter before step 2.
//
// With libjxl compiled in (§13.8, step 5b) the same adapter is driven end to
// end on a real codestream. The fixture is produced by the encoder that ships in
// the same library, so the test needs neither a checked-in .jxl asset nor an
// external cjxl run, and a lossless encode lets the pixels be compared exactly.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "backend_select.h"
#include "file_reader.h"
#include "format_jpegxl.h"
#include "imageloader/loader_contract.h"
#include "source.h"
#include "view_renderer.h"

#ifdef IMAGELOADER_HAVE_LIBJXL
#include <jxl/encode.h>
#endif

namespace
{
    using namespace imageloader;

    int g_failures = 0;

    void Check(bool condition, const char* what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what);
        std::fflush(stdout);
        ++g_failures;
    }

    void CheckEqual(uint32_t actual, uint32_t expected, const char* what)
    {
        if (actual == expected)
            return;
        std::printf("FAIL %s (got %u, expected %u)\n", what,
            static_cast<unsigned>(actual), static_cast<unsigned>(expected));
        std::fflush(stdout);
        ++g_failures;
    }

    void CheckStatus(IvpStatus status, IvpStatus expected, const char* what,
        const std::string& error)
    {
        if (status == expected)
            return;
        std::printf("FAIL %s (status %u, expected %u, error: %s)\n", what,
            static_cast<unsigned>(status), static_cast<unsigned>(expected),
            error.c_str());
        std::fflush(stdout);
        ++g_failures;
    }

    std::string TempPath(const char* name)
    {
        return (std::filesystem::temp_directory_path() / name).string();
    }

    void WriteFile(const std::string& path, const std::vector<uint8_t>& bytes)
    {
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
    }

    std::unique_ptr<FileReader> OpenReader(const std::string& path,
        std::vector<uint8_t>& bytes)
    {
        WriteFile(path, bytes);
        uint64_t size = 0;
        std::string error;
        std::unique_ptr<FileReader> reader;
        if (!FileReader::Open(path, size, reader, error))
        {
            std::printf("FAIL could not open temp file %s: %s\n", path.c_str(),
                error.c_str());
            ++g_failures;
            return nullptr;
        }
        return reader;
    }

    // JPEG XL packs its header LSB-first: the bit written first becomes the least
    // significant bit of the byte, and inside a value the first bit is the least
    // significant one. The writer below mirrors that order, so a fixture means
    // what the format means. `TestRealBitOrder` pins the same thing against bytes
    // libjxl actually produced, because fixtures written by the same code that
    // reads them cannot catch a shared mistake in the bit order.
    struct BitWriter
    {
        std::vector<uint8_t> bytes;
        uint8_t acc = 0;
        int bits = 0;

        void Write(uint32_t value, int count)
        {
            for (int i = 0; i < count; ++i)
            {
                acc = static_cast<uint8_t>(acc | (((value >> i) & 1u) << bits));
                if (++bits == 8)
                {
                    bytes.push_back(acc);
                    acc = 0;
                    bits = 0;
                }
            }
        }

        void Finish()
        {
            if (bits != 0)
            {
                bytes.push_back(acc);
                acc = 0;
                bits = 0;
            }
        }
    };

    // 18181-1 SizeHeader, `small` form: the field is a size divided by eight and
    // biased by one, so 15/24 decode to 128x200.
    constexpr uint32_t kWidthDiv8 = 24;
    constexpr uint32_t kHeightDiv8 = 15;
    constexpr uint32_t kExpectedWidth = (kWidthDiv8 + 1) * 8;
    constexpr uint32_t kExpectedHeight = (kHeightDiv8 + 1) * 8;

    // small = 1, height u(5), ratio = 0, width u(5), then opaque trailing bytes
    // standing in for the metadata and groups the probe never reads.
    std::vector<uint8_t> MakeCodestream(uint32_t ratio = 0)
    {
        std::vector<uint8_t> out = {0xFF, 0x0A};
        BitWriter writer;
        writer.Write(1, 1);
        writer.Write(kHeightDiv8, 5);
        writer.Write(ratio, 3);
        if (ratio == 0)
            writer.Write(kWidthDiv8, 5);
        writer.Finish();
        out.insert(out.end(), writer.bytes.begin(), writer.bytes.end());
        for (int i = 0; i < 6; ++i)
            out.push_back(static_cast<uint8_t>(0xA0 + i));
        return out;
    }

    // General (non-small) form: a two-bit selector picks the bit width of each
    // biased dimension, which is the only way to describe images above 2048.
    std::vector<uint8_t> MakeBigCodestream(uint32_t height, uint32_t width)
    {
        std::vector<uint8_t> out = {0xFF, 0x0A};
        BitWriter writer;
        writer.Write(0, 1);
        writer.Write(1, 2); // selector 1: 13 bits
        writer.Write(height - 1, 13);
        writer.Write(0, 3);
        writer.Write(1, 2);
        writer.Write(width - 1, 13);
        writer.Finish();
        out.insert(out.end(), writer.bytes.begin(), writer.bytes.end());
        for (int i = 0; i < 6; ++i)
            out.push_back(static_cast<uint8_t>(0xA0 + i));
        return out;
    }

    const std::vector<uint8_t> kSignatureBox = {
        0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A};

    std::vector<uint8_t> MakeBox(const char* type,
        const std::vector<uint8_t>& payload)
    {
        std::vector<uint8_t> out;
        const uint32_t size = static_cast<uint32_t>(8 + payload.size());
        out.push_back(static_cast<uint8_t>((size >> 24) & 0xFF));
        out.push_back(static_cast<uint8_t>((size >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((size >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(size & 0xFF));
        for (int i = 0; i < 4; ++i)
            out.push_back(static_cast<uint8_t>(type[i]));
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    }

    std::vector<uint8_t> MakeFtyp()
    {
        std::vector<uint8_t> payload = {'j', 'x', 'l', ' ', 0, 0, 0, 0,
            'j', 'x', 'l', ' '};
        return MakeBox("ftyp", payload);
    }

    void Append(std::vector<uint8_t>& dst, const std::vector<uint8_t>& src)
    {
        dst.insert(dst.end(), src.begin(), src.end());
    }

    std::vector<uint8_t> MakeContainer(const std::vector<uint8_t>& codestream,
        uint32_t level = 5)
    {
        std::vector<uint8_t> file = kSignatureBox;
        Append(file, MakeFtyp());
        Append(file, MakeBox("jxll", {static_cast<uint8_t>(level)}));
        Append(file, MakeBox("jxlc", codestream));
        return file;
    }

    void Probe(const std::vector<uint8_t>& bytes, const char* name,
        IvpStatus& status, JpegXlInfo& info, std::string& error)
    {
        std::vector<uint8_t> copy = bytes;
        std::unique_ptr<FileReader> reader = OpenReader(TempPath(name), copy);
        info = JpegXlInfo();
        status = IVP_STATUS_IO_ERROR;
        if (reader == nullptr)
            return;
        const uint64_t head_size =
            std::min<uint64_t>(reader->Size(), 64);
        std::vector<uint8_t> head;
        if (!reader->ReadVector(0, head_size, head, error))
            return;
        status = ProbeJpegXl(*reader, head.data(), static_cast<size_t>(head.size()),
            info, error);
    }

    void TestBareCodestream()
    {
        IvpStatus status = IVP_STATUS_OK;
        JpegXlInfo info;
        std::string error;
        Probe(MakeCodestream(), "jxl_bare.jxl", status, info, error);
        CheckStatus(status, IVP_STATUS_OK, "bare codestream probe", error);
        Check(!info.container, "bare codestream is not a container");
        CheckEqual(static_cast<uint32_t>(info.codestream.size()), 1,
            "bare codestream range count");
        CheckEqual(info.width, kExpectedWidth, "bare codestream width");
        CheckEqual(info.height, kExpectedHeight, "bare codestream height");
        if (!info.codestream.empty())
        {
            CheckEqual(static_cast<uint32_t>(info.codestream[0].offset), 0,
                "bare codestream offset");
        }
        const uint64_t size = 2 + 2 + 6; // marker + header bits + opaque tail
        Check(info.codestream_bytes == size, "bare codestream byte count");
    }

    void TestGeneralForm()
    {
        IvpStatus status = IVP_STATUS_OK;
        JpegXlInfo info;
        std::string error;
        Probe(MakeBigCodestream(4096, 5120), "jxl_big.jxl", status, info, error);
        CheckStatus(status, IVP_STATUS_OK, "general SizeHeader probe", error);
        CheckEqual(info.width, 5120, "general form width");
        CheckEqual(info.height, 4096, "general form height");
    }

    void TestAspectRatio()
    {
        // ratio 5 is 16:9 (1=1:1, 2=12:10, 3=4:3, 4=3:2, 5=16:9, 6=5:4, 7=2:1),
        // and the width is floor(height * 16 / 9).
        IvpStatus status = IVP_STATUS_OK;
        JpegXlInfo info;
        std::string error;
        Probe(MakeCodestream(5), "jxl_ratio.jxl", status, info, error);
        CheckStatus(status, IVP_STATUS_OK, "aspect-ratio probe", error);
        CheckEqual(info.height, kExpectedHeight, "aspect-ratio height");
        CheckEqual(info.width, kExpectedHeight * 16 / 9, "aspect-ratio width");
    }

    // The bytes libjxl writes for a 40x24 lossless RGBA8 image (`small=1`,
    // `ysize/8-1=2`, `ratio=0`, `xsize/8-1=4`). Read MSB-first the same bytes
    // come out as `small=0`, `ysize-1=80`, `ratio=4` — 81 high and 121 wide,
    // i.e. a plausible geometry instead of an error. This vector is checked in
    // rather than regenerated so the guard also works in a build without libjxl.
    void TestRealBitOrder()
    {
        const std::vector<uint8_t> codestream = {
            0xFF, 0x0A, 0x05, 0x08, 0x58, 0x09, 0x08, 0x08,
            0x10, 0x00, 0x1D, 0x05, 0x4B, 0x18, 0x9B, 0x9C};
        IvpStatus status = IVP_STATUS_OK;
        JpegXlInfo info;
        std::string error;
        Probe(codestream, "jxl_libjxl.jxl", status, info, error);
        CheckStatus(status, IVP_STATUS_OK, "libjxl codestream probe", error);
        CheckEqual(info.width, 40, "libjxl codestream width");
        CheckEqual(info.height, 24, "libjxl codestream height");
        CheckEqual(static_cast<uint32_t>(info.codestream.size()), 1,
            "libjxl codestream range count");
    }

    void TestContainer()
    {
        const std::vector<uint8_t> codestream = MakeCodestream();
        const std::vector<uint8_t> file = MakeContainer(codestream);
        IvpStatus status = IVP_STATUS_OK;
        JpegXlInfo info;
        std::string error;
        Probe(file, "jxl_container.jxl", status, info, error);
        CheckStatus(status, IVP_STATUS_OK, "container probe", error);
        Check(info.container, "container flag");
        CheckEqual(info.level, 5, "container level box");
        CheckEqual(static_cast<uint32_t>(info.codestream.size()), 1,
            "container codestream range count");
        CheckEqual(info.width, kExpectedWidth, "container width");
        CheckEqual(info.height, kExpectedHeight, "container height");
        Check(info.codestream_bytes == codestream.size(),
            "container codestream byte count");
        if (!info.codestream.empty())
        {
            const uint64_t expected_offset =
                kSignatureBox.size() + 8 + 12 + 8 + 1 + 8;
            Check(info.codestream[0].offset == expected_offset,
                "jxlc payload offset");
        }
    }

    void TestPartialCodestreams()
    {
        const std::vector<uint8_t> codestream = MakeCodestream();
        Check(codestream.size() > 3, "split fixture is long enough");
        std::vector<uint8_t> file = kSignatureBox;
        Append(file, MakeFtyp());
        // Index 0 carries the first byte, the final box (index 1, MSB set) the
        // rest: the SizeHeader therefore straddles two boxes, which is exactly
        // the case a container-only reader gets wrong.
        std::vector<uint8_t> first = {0, 0, 0, 0};
        first.push_back(codestream[0]);
        std::vector<uint8_t> second = {0x80, 0, 0, 1};
        second.insert(second.end(), codestream.begin() + 1, codestream.end());
        Append(file, MakeBox("jxlp", first));
        Append(file, MakeBox("jxlp", second));

        IvpStatus status = IVP_STATUS_OK;
        JpegXlInfo info;
        std::string error;
        Probe(file, "jxl_partial.jxl", status, info, error);
        CheckStatus(status, IVP_STATUS_OK, "partial codestream probe", error);
        CheckEqual(static_cast<uint32_t>(info.codestream.size()), 2,
            "partial codestream range count");
        CheckEqual(info.width, kExpectedWidth, "partial codestream width");
        CheckEqual(info.height, kExpectedHeight, "partial codestream height");
        Check(info.codestream_bytes == codestream.size(),
            "partial codestream byte count");
    }

    void TestRejections()
    {
        IvpStatus status = IVP_STATUS_OK;
        JpegXlInfo info;
        std::string error;

        // A box shorter than its own header cannot be walked.
        {
            std::vector<uint8_t> file = kSignatureBox;
            Append(file, MakeFtyp());
            Append(file, {0x00, 0x00, 0x00, 0x04, 'j', 'x', 'l', 'c'});
            Probe(file, "jxl_short_box.jxl", status, info, error);
            CheckStatus(status, IVP_STATUS_PLUGIN_ERROR, "box shorter than header",
                error);
        }
        // A box that claims more bytes than the file holds.
        {
            std::vector<uint8_t> file = kSignatureBox;
            Append(file, MakeFtyp());
            Append(file, {0x00, 0x00, 0x10, 0x00, 'j', 'x', 'l', 'c', 0xFF, 0x0A});
            Probe(file, "jxl_lying_box.jxl", status, info, error);
            CheckStatus(status, IVP_STATUS_PLUGIN_ERROR, "box past end of file",
                error);
        }
        // Nothing but signature and ftyp: there is no codestream to point at.
        {
            std::vector<uint8_t> file = kSignatureBox;
            Append(file, MakeFtyp());
            Probe(file, "jxl_no_codestream.jxl", status, info, error);
            CheckStatus(status, IVP_STATUS_UNSUPPORTED, "container without jxlc",
                error);
        }
        // Only the two marker bytes: the SizeHeader is truncated.
        {
            const std::vector<uint8_t> file = {0xFF, 0x0A};
            Probe(file, "jxl_truncated_header.jxl", status, info, error);
            CheckStatus(status, IVP_STATUS_PLUGIN_ERROR, "truncated SizeHeader",
                error);
        }
        // A declared aspect ratio would imply the width; that form is derived
        // (see TestAspectRatio), so it must not be rejected here.
        // An unknown `jxll` level is not a level this build can honour.
        {
            const std::vector<uint8_t> file = MakeContainer(MakeCodestream(), 7);
            Probe(file, "jxl_level.jxl", status, info, error);
            CheckStatus(status, IVP_STATUS_UNSUPPORTED, "unknown level box",
                error);
        }
    }

#ifdef IMAGELOADER_HAVE_LIBJXL
    // libjxl only writes a bare codestream while the codestream fits level 5. A
    // 16-bit frame with alpha needs level 10, and the encoder then has to emit a
    // container so the level can be declared (`MustUseContainer()` in
    // `encode_internal.h`). Both shapes are stripped back to the codestream here,
    // so the adapter is always driven through its `jxlc` path.
    std::vector<uint8_t> StripContainer(const std::vector<uint8_t>& bytes)
    {
        static const uint8_t kSignature[12] = {
            0x00, 0x00, 0x00, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A};
        if (bytes.size() < sizeof(kSignature) ||
            std::memcmp(bytes.data(), kSignature, sizeof(kSignature)) != 0)
            return bytes;

        std::vector<uint8_t> codestream;
        size_t offset = sizeof(kSignature);
        while (offset + 8 <= bytes.size())
        {
            const auto be32 = [&bytes](size_t at)
            {
                return (static_cast<uint32_t>(bytes[at]) << 24) |
                    (static_cast<uint32_t>(bytes[at + 1]) << 16) |
                    (static_cast<uint32_t>(bytes[at + 2]) << 8) |
                    static_cast<uint32_t>(bytes[at + 3]);
            };
            const uint32_t size32 = be32(offset);
            const char* type = reinterpret_cast<const char*>(bytes.data() + offset + 4);
            size_t header = 8;
            uint64_t box_size = size32;
            if (size32 == 1)
            {
                if (offset + 16 > bytes.size())
                    break;
                box_size = (static_cast<uint64_t>(be32(offset + 8)) << 32) |
                    be32(offset + 12);
                header = 16;
            }
            else if (size32 == 0)
            {
                box_size = bytes.size() - offset;
            }
            if (box_size < header || offset + box_size > bytes.size())
                break;
            const size_t payload = offset + header;
            const size_t payload_size = static_cast<size_t>(box_size) - header;
            if (std::memcmp(type, "jxlc", 4) == 0)
            {
                codestream.insert(codestream.end(), bytes.begin() + payload,
                    bytes.begin() + payload + payload_size);
            }
            else if (std::memcmp(type, "jxlp", 4) == 0 && payload_size > 4)
            {
                // The first four payload bytes are the part index.
                codestream.insert(codestream.end(), bytes.begin() + payload + 4,
                    bytes.begin() + payload + payload_size);
            }
            offset += static_cast<size_t>(box_size);
        }
        return codestream.empty() ? bytes : codestream;
    }

    // `lossless` + `modular` pick the mode pair that goes together: modular for
    // lossless (no DC step exists there), VarDCT for lossy (where the DC step the
    // adapter advertises comes from). A lossless encode lets a decode be compared
    // byte for byte, which is what tells a broken channel shuffle from ordinary
    // compression error.
    std::vector<uint8_t> EncodeImage(uint32_t width, uint32_t height,
        const void* pixels, size_t bytes, bool sixteen_bit, bool lossless,
        bool modular, float distance, std::string& error)
    {
        std::vector<uint8_t> out;
        JxlEncoder* encoder = JxlEncoderCreate(nullptr);
        if (encoder == nullptr)
        {
            error = "cannot create the encoder";
            return out;
        }

        JxlBasicInfo info{};
        JxlEncoderInitBasicInfo(&info);
        info.xsize = width;
        info.ysize = height;
        info.bits_per_sample = sixteen_bit ? 16 : 8;
        info.exponent_bits_per_sample = 0;
        info.num_color_channels = 3;
        info.num_extra_channels = 1;
        info.alpha_bits = info.bits_per_sample;
        info.alpha_exponent_bits = 0;
        info.orientation = JXL_ORIENT_IDENTITY;
        // Keep the samples in the frame's own RGB rather than XYB: XYB would put
        // a lossy round trip in the way of an exact comparison. Lossless requires
        // the original profile; VarDCT requires the opposite.
        info.uses_original_profile = lossless ? JXL_TRUE : JXL_FALSE;

        JxlColorEncoding color{};
        color.color_space = JXL_COLOR_SPACE_RGB;
        color.white_point = JXL_WHITE_POINT_D65;
        color.primaries = JXL_PRIMARIES_SRGB;
        color.transfer_function = JXL_TRANSFER_FUNCTION_SRGB;
        color.rendering_intent = JXL_RENDERING_INTENT_RELATIVE;

        JxlEncoderFrameSettings* frame = JxlEncoderFrameSettingsCreate(encoder,
            nullptr);
        const JxlPixelFormat format = {
            4, sixteen_bit ? JXL_TYPE_UINT16 : JXL_TYPE_UINT8,
            JXL_NATIVE_ENDIAN, 0};

        bool ok = frame != nullptr
            // libjxl's encoder writes a full container by default; the test wants
            // the bare codestream so it can wrap it itself and exercise the box
            // walk against a codestream whose bytes it controls.
            && JxlEncoderUseContainer(encoder, JXL_FALSE) == JXL_ENC_SUCCESS
            && JxlEncoderSetBasicInfo(encoder, &info) == JXL_ENC_SUCCESS
            && JxlEncoderSetColorEncoding(encoder, &color) == JXL_ENC_SUCCESS
            && JxlEncoderSetFrameLossless(frame,
                   lossless ? JXL_TRUE : JXL_FALSE) == JXL_ENC_SUCCESS
            && JxlEncoderFrameSettingsSetOption(frame, JXL_ENC_FRAME_SETTING_EFFORT,
                   1) == JXL_ENC_SUCCESS
            && JxlEncoderFrameSettingsSetOption(frame,
                   JXL_ENC_FRAME_SETTING_MODULAR, modular ? 1 : 0)
                == JXL_ENC_SUCCESS;
        if (ok && !lossless)
            ok = JxlEncoderSetFrameDistance(frame, distance) == JXL_ENC_SUCCESS;
        if (ok)
        {
            ok = JxlEncoderAddImageFrame(frame, &format, pixels, bytes)
                == JXL_ENC_SUCCESS;
        }
        if (!ok)
        {
            error = "encoder setup failed";
            JxlEncoderDestroy(encoder);
            return out;
        }
        JxlEncoderCloseInput(encoder);

        std::vector<uint8_t> chunk(64 * 1024);
        for (;;)
        {
            uint8_t* next = chunk.data();
            size_t available = chunk.size();
            const JxlEncoderStatus status = JxlEncoderProcessOutput(encoder, &next,
                &available);
            out.insert(out.end(), chunk.data(), next);
            if (status == JXL_ENC_SUCCESS)
                break;
            if (status != JXL_ENC_NEED_MORE_OUTPUT)
            {
                error = "encoder reported an error";
                out.clear();
                break;
            }
        }
        JxlEncoderDestroy(encoder);
        return StripContainer(out);
    }

    std::vector<uint8_t> EncodeLossless(uint32_t width, uint32_t height,
        const void* pixels, size_t bytes, bool sixteen_bit, std::string& error)
    {
        return EncodeImage(width, height, pixels, bytes, sixteen_bit, true, true,
            0.0f, error);
    }

    // A size that is not a multiple of eight forces the general SizeHeader form —
    // the 2-bit selector plus biased width — on real encoder output. Only the
    // header is read; the pixels are never decoded, so the fixture can be small.
    void TestRealGeneralFormGeometry()
    {
        const uint32_t width = 601;
        const uint32_t height = 401;
        std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4, 0x40);
        std::string error;
        const std::vector<uint8_t> codestream = EncodeLossless(width, height,
            pixels.data(), pixels.size(), false, error);
        if (codestream.empty())
        {
            std::printf("FAIL general form encode failed (%s)\n", error.c_str());
            ++g_failures;
            return;
        }
        IvpStatus status = IVP_STATUS_OK;
        JpegXlInfo info;
        error.clear();
        Probe(codestream, "jxl_libjxl_general.jxl", status, info, error);
        CheckStatus(status, IVP_STATUS_OK, "libjxl general form probe", error);
        CheckEqual(info.width, width, "libjxl general form width");
        CheckEqual(info.height, height, "libjxl general form height");
    }

    // Drives the real backend through the adapter: the container is walked by
    // ProbeJpegXl, the codestream by libjxl, and the pixels come back through
    // DecodeTile exactly as the viewer would ask for them.
    void TestDecodeRoundTrip(bool sixteen_bit)
    {
        const uint32_t width = 40;
        const uint32_t height = 24;
        const char* label = sixteen_bit ? "rgba16 round trip" : "rgba8 round trip";

        std::vector<uint16_t> wide;
        std::vector<uint8_t> narrow;
        std::vector<uint8_t> source;
        if (sixteen_bit)
        {
            wide.resize(static_cast<size_t>(width) * height * 4);
            for (uint32_t y = 0; y < height; ++y)
            {
                for (uint32_t x = 0; x < width; ++x)
                {
                    const size_t i = (static_cast<size_t>(y) * width + x) * 4;
                    wide[i] = static_cast<uint16_t>((x * 4013u) & 0xFFFFu);
                    wide[i + 1] = static_cast<uint16_t>((y * 7919u) & 0xFFFFu);
                    wide[i + 2] = static_cast<uint16_t>(((x + y) * 1237u) & 0xFFFFu);
                    wide[i + 3] =
                        static_cast<uint16_t>(60000u - ((x * 251u) % 5000u));
                }
            }
            source.assign(reinterpret_cast<const uint8_t*>(wide.data()),
                reinterpret_cast<const uint8_t*>(wide.data()) + wide.size() * 2);
        }
        else
        {
            narrow.resize(static_cast<size_t>(width) * height * 4);
            for (uint32_t y = 0; y < height; ++y)
            {
                for (uint32_t x = 0; x < width; ++x)
                {
                    const size_t i = (static_cast<size_t>(y) * width + x) * 4;
                    narrow[i] = static_cast<uint8_t>(x * 6);
                    narrow[i + 1] = static_cast<uint8_t>(y * 10);
                    narrow[i + 2] = static_cast<uint8_t>((x + y) * 3);
                    narrow[i + 3] = static_cast<uint8_t>(255 - (x % 7) * 4);
                }
            }
            source = narrow;
        }

        std::string error;
        const std::vector<uint8_t> codestream = EncodeLossless(width, height,
            source.data(), source.size(), sixteen_bit, error);
        if (codestream.empty())
        {
            std::printf("FAIL %s: encode failed (%s)\n", label, error.c_str());
            ++g_failures;
            return;
        }

        std::vector<uint8_t> file = MakeContainer(codestream);
        std::unique_ptr<FileReader> reader = OpenReader(TempPath("jxl_roundtrip.jxl"),
            file);
        if (reader == nullptr)
            return;

        BackendSet backends;
        std::unique_ptr<FormatAdapter> adapter;
        const IvpStatus created = CreateJpegXlAdapter(std::move(reader), &backends,
            adapter, error);
        CheckStatus(created, IVP_STATUS_OK, "round trip adapter", error);
        if (adapter == nullptr)
            return;
        CheckEqual(adapter->Level(0).width, width, "round trip level width");
        CheckEqual(adapter->Level(0).height, height, "round trip level height");

        const uint32_t format = sixteen_bit ? IVP_FORMAT_RGBA16 : IVP_FORMAT_RGBA8;
        DecodedTile tile;
        const IvpStatus decoded = adapter->DecodeTile(0, 0, 0, format, 0, tile,
            error);
        CheckStatus(decoded, IVP_STATUS_OK, label, error);
        if (decoded != IVP_STATUS_OK)
            return;
        CheckEqual(tile.width, width, "round trip tile width");
        CheckEqual(tile.height, height, "round trip tile height");
        CheckEqual(tile.format, format, "round trip tile format");
        Check(tile.pixels.size() == source.size(), "round trip byte count");
        Check(tile.pixels == source, label);
        Check(tile.source_bytes == codestream.size(), "round trip source bytes");
        Check(tile.decode_us != 0, "round trip decode timing");
    }

    // Fixture shared by the DC cases: a 40x24 gradient with an opaque alpha, so a
    // DC sample is the plain average of its 8x8 block (a varying alpha would put
    // premultiplication in the way of an exact expectation).
    std::vector<uint8_t> MakeGradient(uint32_t width, uint32_t height)
    {
        std::vector<uint8_t> source(static_cast<size_t>(width) * height * 4);
        for (uint32_t y = 0; y < height; ++y)
        {
            for (uint32_t x = 0; x < width; ++x)
            {
                const size_t i = (static_cast<size_t>(y) * width + x) * 4;
                source[i] = static_cast<uint8_t>(x * 6);
                source[i + 1] = static_cast<uint8_t>(y * 10);
                source[i + 2] = static_cast<uint8_t>((x + y) * 3);
                source[i + 3] = 255;
            }
        }
        return source;
    }

    // The DC step is a second, 1/8 level (design §13.4, N-5). Two encodes cover
    // the two ways libjxl reaches it: a modular lossless codestream has no
    // progressive step at all, so the backend decodes the frame and the shrink
    // must be an exact box average; a VarDCT codestream does have one, and the
    // flushed DC raster is then only approximately the block average, so the
    // case pins geometry and the gradient's trend instead.
    void TestDcLevel(bool lossy)
    {
        const uint32_t width = 40u;
        const uint32_t height = 24u;
        const char* label = lossy ? "VarDCT DC level decodes"
                                 : "modular DC level decodes";
        const std::vector<uint8_t> source = MakeGradient(width, height);
        std::string error;
        const std::vector<uint8_t> codestream = EncodeImage(width, height,
            source.data(), source.size(), false, !lossy, !lossy, 1.0f, error);
        if (codestream.empty())
        {
            std::printf("FAIL %s: encode failed (%s)\n", label, error.c_str());
            ++g_failures;
            return;
        }

        std::unique_ptr<FileReader> reader = OpenReader(TempPath("jxl_dc.jxl"),
            MakeContainer(codestream));
        if (reader == nullptr)
            return;
        BackendSet backends;
        std::unique_ptr<FormatAdapter> adapter;
        const IvpStatus created = CreateJpegXlAdapter(std::move(reader), &backends,
            adapter, error);
        CheckStatus(created, IVP_STATUS_OK, "DC adapter", error);
        if (adapter == nullptr)
            return;
        CheckEqual(adapter->LevelCount(), 2, "DC level count");
        CheckEqual(adapter->Level(1).width, width / 8, "DC level width");
        CheckEqual(adapter->Level(1).height, height / 8, "DC level height");

        DecodedTile tile;
        const IvpStatus decoded = adapter->DecodeTile(1, 0, 0, IVP_FORMAT_RGBA8, 0,
            tile, error);
        CheckStatus(decoded, IVP_STATUS_OK, label, error);
        if (decoded != IVP_STATUS_OK)
            return;
        CheckEqual(tile.width, width / 8, "DC tile width");
        CheckEqual(tile.height, height / 8, "DC tile height");
        CheckEqual(tile.format, IVP_FORMAT_RGBA8, "DC tile format");
        Check(tile.pixels.size() ==
                static_cast<size_t>(width / 8) * (height / 8) * 4,
            "DC tile byte count");

        if (tile.pixels.size() !=
            static_cast<size_t>(width / 8) * (height / 8) * 4)
            return;
        if (!lossy)
        {
            bool exact = true;
            for (uint32_t dy = 0; dy < height / 8 && exact; ++dy)
            {
                for (uint32_t dx = 0; dx < width / 8 && exact; ++dx)
                {
                    uint32_t sum[3] = {0, 0, 0};
                    for (uint32_t y = dy * 8; y < dy * 8 + 8; ++y)
                    {
                        for (uint32_t x = dx * 8; x < dx * 8 + 8; ++x)
                        {
                            const size_t i = (static_cast<size_t>(y) * width + x) * 4;
                            for (uint32_t c = 0; c < 3; ++c)
                                sum[c] += source[i + c];
                        }
                    }
                    const size_t o = (static_cast<size_t>(dy) * (width / 8) + dx) * 4;
                    for (uint32_t c = 0; c < 3; ++c)
                    {
                        const uint32_t expected = (sum[c] + 32) / 64;
                        if (tile.pixels[o + c] != expected)
                            exact = false;
                    }
                    if (tile.pixels[o + 3] != 255)
                        exact = false;
                }
            }
            Check(exact, "lossless DC equals the 8x8 box average");
        }
        else
        {
            // Green runs 0..230 down the rows, so the first and last DC row must
            // still differ by roughly 200: a smoothed, transposed or misaligned
            // shrink collapses that.
            const size_t dc_width = width / 8;
            const size_t last_row = (static_cast<size_t>(height / 8) - 1) *
                dc_width * 4;
            Check(tile.pixels[last_row + 1] > tile.pixels[1] + 120,
                "lossy DC keeps the vertical gradient");
        }

        // The full level is unaffected: the DC work must not have consumed or
        // reshaped the codestream the adapter hands out.
        DecodedTile full;
        const IvpStatus full_status = adapter->DecodeTile(0, 0, 0,
            IVP_FORMAT_RGBA8, 0, full, error);
        CheckStatus(full_status, IVP_STATUS_OK, "full level after DC", error);
        if (full_status == IVP_STATUS_OK)
        {
            CheckEqual(full.width, width, "full level width after DC");
            CheckEqual(full.height, height, "full level height after DC");
        }
    }

    // A zoomed-out viewport must land on the DC level, and the adjacent-level
    // blend must not pull level 0 back in: for a single-block source that pull is
    // a whole-frame decode, i.e. the cost the coarse level exists to avoid
    // (design §8.2).
    void TestDcViewportPlan()
    {
        const uint32_t width = 40;
        const uint32_t height = 24;
        const std::vector<uint8_t> source = MakeGradient(width, height);
        std::string error;
        const std::vector<uint8_t> codestream = EncodeImage(width, height,
            source.data(), source.size(), false, false, false, 1.0f, error);
        if (codestream.empty())
        {
            std::printf("FAIL DC viewport: encode failed (%s)\n", error.c_str());
            ++g_failures;
            return;
        }
        const std::string path = TempPath("jxl_dc_view.jxl");
        WriteFile(path, MakeContainer(codestream));

        std::shared_ptr<Source> opened;
        const IvpStatus status = Source::Open(path, kDefaultCacheBytes, opened,
            error);
        CheckStatus(status, IVP_STATUS_OK, "DC viewport source opens", error);
        if (opened == nullptr)
            return;

        // 2x2 out of 40x24 is 1/12 scale: beyond the DC level's own 1/8, which is
        // exactly where the level-space footprint exceeds 1 and the blend would
        // otherwise fire.
        IvpLoadViewRequest request{};
        request.struct_size = sizeof(request);
        request.src_width = static_cast<float>(width);
        request.src_height = static_cast<float>(height);
        request.dst_width = 2;
        request.dst_height = 2;
        request.format = IVP_FORMAT_RGB8;
        request.quality = IVP_LOAD_QUALITY_NORMAL;
        ViewPlan plan;
        CheckStatus(PlanView(*opened, request, plan, error), IVP_STATUS_OK,
            "DC viewport plan", error);
        CheckEqual(plan.level, 1, "zoomed-out viewport picks the DC level");
        Check(plan.blend_weight == 0.0,
            "single-block DC level does not blend in the full frame");
        Check((plan.info_flags & IVP_LOAD_INFO_LOD_BLEND) == 0,
            "DC viewport reports no LOD blend");

        std::vector<uint8_t> pixels(static_cast<size_t>(plan.out_width) *
            plan.out_height * 3);
        IvpLoadViewInfo info{};
        const std::function<bool()> none;
        CheckStatus(RenderView(*opened, plan, nullptr, pixels.data(),
                        static_cast<size_t>(plan.out_width) * 3, info, none, none,
                        error),
            IVP_STATUS_OK, "DC viewport renders", error);
        Check((info.flags & IVP_LOAD_INFO_LOD_BLEND) == 0,
            "rendered DC viewport reports no LOD blend");
        std::error_code remove_error;
        std::filesystem::remove(path, remove_error);
    }
    // N-7: DRAFT is the first half of a two-stage hand-off. The first frame may
    // step one level coarser than the proportional rule (bounded by a 2x
    // upscale), and the host is expected to re-ask at NORMAL once the viewport
    // stops moving. A DRAFT that lands on the same level at 1:1 must not claim
    // APPROXIMATE, or the host would re-ask for an identical frame.
    void TestDraftStages()
    {
        const uint32_t width = 48;
        const uint32_t height = 48;
        const std::vector<uint8_t> source = MakeGradient(width, height);
        std::string error;
        const std::vector<uint8_t> codestream = EncodeImage(width, height,
            source.data(), source.size(), false, false, false, 1.0f, error);
        if (codestream.empty())
        {
            std::printf("FAIL DRAFT stages: encode failed (%s)\n", error.c_str());
            ++g_failures;
            return;
        }
        const std::string path = TempPath("jxl_draft_stages.jxl");
        WriteFile(path, MakeContainer(codestream));

        std::shared_ptr<Source> opened;
        CheckStatus(Source::Open(path, kDefaultCacheBytes, opened, error),
            IVP_STATUS_OK, "DRAFT stages source opens", error);
        if (opened == nullptr)
            return;

        const auto plan_view = [&](uint32_t dst_w, uint32_t dst_h, uint32_t quality,
                                   ViewPlan& plan, const char* what) {
            IvpLoadViewRequest request{};
            request.struct_size = sizeof(request);
            request.src_width = static_cast<double>(width);
            request.src_height = static_cast<double>(height);
            request.dst_width = dst_w;
            request.dst_height = dst_h;
            request.format = IVP_FORMAT_RGB8;
            request.quality = quality;
            return CheckStatus(PlanView(*opened, request, plan, error),
                IVP_STATUS_OK, what, error);
        };

        // 48x48 into 7x7 is about 1/6.9: the proportional rule has to stay on
        // level 0 (its footprint 1/8 is coarser than the request), while DRAFT
        // takes the DC step because 0.125 upscaled by 1.17 is still readable.
        ViewPlan normal{};
        plan_view(7, 7, IVP_LOAD_QUALITY_NORMAL, normal, "normal stage plan");
        CheckEqual(normal.level, 0, "normal stage stays at full resolution");
        Check((normal.info_flags & IVP_LOAD_INFO_APPROXIMATE) == 0,
            "normal stage is not approximate");
        ViewPlan draft{};
        plan_view(7, 7, IVP_LOAD_QUALITY_DRAFT, draft, "draft stage plan");
        CheckEqual(draft.level, 1, "draft stage drops to the DC level");
        Check((draft.info_flags & IVP_LOAD_INFO_APPROXIMATE) != 0,
            "draft stage is approximate");
        CheckEqual(draft.effective_filter, IVP_LOAD_FILTER_NEAREST,
            "draft stage samples nearest");

        const auto render = [&](const ViewPlan& plan, const char* what) {
            std::vector<uint8_t> pixels(static_cast<size_t>(plan.out_width) *
                plan.out_height * 3);
            IvpLoadViewInfo info{};
            const std::function<bool()> none;
            error.clear();
            CheckStatus(RenderView(*opened, plan, nullptr, pixels.data(),
                            static_cast<size_t>(plan.out_width) * 3, info, none,
                            none, error),
                IVP_STATUS_OK, what, error);
            bool painted = false;
            for (uint8_t value : pixels)
            {
                if (value != 0)
                {
                    painted = true;
                    break;
                }
            }
            Check(painted, what);
        };
        render(draft, "draft stage renders");
        render(normal, "normal stage renders");

        // A near-full-size DRAFT cannot afford the 1/8 step (that would be a 7x
        // upscale), so it keeps level 0 and, being pixel-exact at 1:1, must not
        // report APPROXIMATE.
        ViewPlan close{};
        plan_view(width, height, IVP_LOAD_QUALITY_DRAFT, close,
            "1:1 draft plan");
        CheckEqual(close.level, 0, "1:1 draft keeps full resolution");
        Check((close.info_flags & IVP_LOAD_INFO_APPROXIMATE) == 0,
            "1:1 draft is not approximate");

        std::error_code remove_error;
        std::filesystem::remove(path, remove_error);
    }
#endif

    void TestAdapterWithoutBackend()
    {
        const std::vector<uint8_t> file = MakeContainer(MakeCodestream());
        std::vector<uint8_t> copy = file;
        std::unique_ptr<FileReader> reader = OpenReader(TempPath("jxl_adapter.jxl"),
            copy);
        if (reader == nullptr)
            return;

        BackendSet backends;
        std::unique_ptr<FormatAdapter> adapter;
        std::string error;
        const IvpStatus status = CreateJpegXlAdapter(std::move(reader), &backends,
            adapter, error);
        CheckStatus(status, IVP_STATUS_OK, "adapter creation without a backend",
            error);
        if (adapter == nullptr)
            return;
        CheckEqual(adapter->Container(), IVP_LOAD_CONTAINER_JPEGXL,
            "adapter container id");
        // Two levels: the full frame and the DC step (1/8). 128x200 is divisible
        // by eight, so the DC level is 16x25 with no rounding to look at.
        CheckEqual(adapter->LevelCount(), 2, "adapter level count");
        Check(adapter->IsSingleBlock(), "adapter is single block");
        Check((adapter->SourceFlags() & IVP_LOAD_SOURCE_NO_RANDOM_ACCESS) != 0,
            "adapter reports no random access");
        CheckEqual(adapter->Level(0).compression, IVP_LOAD_CODEC_JPEG_XL,
            "level codec");
        CheckEqual(adapter->Level(0).width, kExpectedWidth, "level width");
        CheckEqual(adapter->Level(0).height, kExpectedHeight, "level height");
        Check((adapter->Level(0).flags & IVP_LOAD_LEVEL_NO_RANDOM_ACCESS) != 0,
            "level flags");
        CheckEqual(adapter->Level(1).width, kExpectedWidth / 8, "DC level width");
        CheckEqual(adapter->Level(1).height, kExpectedHeight / 8, "DC level height");
        CheckEqual(adapter->Level(1).compression, IVP_LOAD_CODEC_JPEG_XL,
            "DC level codec");
        Check((adapter->Level(1).flags & IVP_LOAD_LEVEL_RESOLUTION_LEVELS) != 0,
            "DC level is a resolution level");

        // Over-budget sources surface as OUT_OF_MEMORY, which the session maps to
        // NEEDS_PRETILE: JPEG XL has no tiles to fall back on.
        DecodedTile tile;
        const IvpStatus budget = adapter->DecodeTile(0, 0, 0, IVP_FORMAT_UNKNOWN,
            16, tile, error);
        CheckStatus(budget, IVP_STATUS_OUT_OF_MEMORY, "over-budget decode", error);

#ifndef IMAGELOADER_HAVE_LIBJXL
        // Without libjxl compiled in the pixel path must say so, not return data.
        error.clear();
        const IvpStatus decode = adapter->DecodeTile(0, 0, 0, IVP_FORMAT_UNKNOWN,
            0, tile, error);
        CheckStatus(decode, IVP_STATUS_UNSUPPORTED, "decode without a backend",
            error);
        Check(error.find("decoder is not built") != std::string::npos,
            "missing backend diagnostic");
#endif
    }
} // namespace

int main()
{
    TestBareCodestream();
    TestGeneralForm();
    TestAspectRatio();
    TestRealBitOrder();
    TestContainer();
    TestPartialCodestreams();
    TestRejections();
#ifdef IMAGELOADER_HAVE_LIBJXL
    // The adapter's geometry and the backend's pixels are checked together: the
    // SizeHeader parse feeds Level(0), the backend cross-checks its own output
    // against it, and a misparse shows up as a failed cross-check rather than as
    // a silently wrong image.
    TestDecodeRoundTrip(false);
    TestDecodeRoundTrip(true);
    TestRealGeneralFormGeometry();
    // N-5: the DC step as the second level, and the viewport that asks for it.
    TestDcLevel(false);
    TestDcLevel(true);
    TestDcViewportPlan();
    // N-7: the DRAFT stage of the two-stage hand-off.
    TestDraftStages();
#endif
    TestAdapterWithoutBackend();

    if (g_failures != 0)
    {
        std::printf("imageloader jpegxl test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("imageloader jpegxl test: OK\n");
    return 0;
}



