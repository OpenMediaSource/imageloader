// The HEVC software fallback (design §7.3 / §7.2.2). The fixture is one 128x72
// still plus the YUV planes ffmpeg reconstructs from it. The test rebuilds RGBA
// from those planes with the same limited-range BT.709 mapping the backend uses,
// so a channel mismatch means the decoder reconstructed different samples rather
// than the two sides disagreeing about colour handling: conversion is held
// constant on purpose, and "does the decoder return the right picture" is what is
// left to assert.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "backend_select.h"
#include "decoder_dav1d.h"
#include "decoder_hevc_cpu.h"
#if defined(IMAGELOADER_D3D12_DECODE_HEVC)
// Only a verification build that turns the per-codec claim on needs the device
// probe; the delivery build must not even pull the header in.
#include "gpu_context.h"
#endif
#include "imageloader/loader_contract.h"
#include "hevc_headers.h"
#include "pixel_format.h"

using namespace imageloader;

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

    std::vector<uint8_t> ReadFixture(const char* name)
    {
        std::filesystem::path path(IMAGELOADER_TEST_DATA_DIR);
        path /= name;
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return {};
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>());
    }

    constexpr uint32_t kWidth = 128;
    constexpr uint32_t kHeight = 72;

    // Geometry comes out of the stream's own SPS rather than a constant, so a
    // fixture can be replaced (a 4K or multi-slice stream, say) without editing
    // the test: only the plane-based reference below is tied to 128x72.
    bool ReadSpsGeometry(const std::vector<uint8_t>& stream, HevcSequenceParams& sps)
    {
        if (stream.empty())
            return false;
        bool found = false;
        std::string error;
        if (!FindHevcSps(stream.data(), stream.size(), sps, found, error) || !found)
        {
            std::printf("FAIL HEVC fixture carries no parseable SPS: %s\n",
                error.c_str());
            std::fflush(stdout);
            return false;
        }
        return true;
    }

    double LimitedUnit(int sample, int black, int span)
    {
        const double unit = (sample - black) / static_cast<double>(span);
        return std::min(1.0, std::max(0.0, unit));
    }

    uint8_t ToByte(double unit)
    {
        return static_cast<uint8_t>(std::lround(std::min(1.0, std::max(0.0, unit)) * 255.0));
    }

    // The reference the backend would produce from these exact planes: planar
    // 4:2:0, nearest chroma, BT.709 limited range, per channel.
    std::vector<uint8_t> ExpectedRgba(const std::vector<uint8_t>& yuv)
    {
        std::vector<uint8_t> rgba(static_cast<size_t>(kWidth) * kHeight * 4, 0xff);
        const size_t luma_size = static_cast<size_t>(kWidth) * kHeight;
        const size_t chroma_size = luma_size / 4;
        const uint8_t* luma = yuv.data();
        const uint8_t* u_plane = yuv.data() + luma_size;
        const uint8_t* v_plane = u_plane + chroma_size;
        const uint32_t chroma_width = kWidth / 2;
        for (uint32_t y = 0; y < kHeight; ++y)
        {
            for (uint32_t x = 0; x < kWidth; ++x)
            {
                const double luma_unit = LimitedUnit(luma[static_cast<size_t>(y) * kWidth + x], 16, 219);
                const size_t chroma_index = static_cast<size_t>(y / 2) * chroma_width + x / 2;
                const double cb_unit = LimitedUnit(u_plane[chroma_index], 16, 224) - 0.5;
                const double cr_unit = LimitedUnit(v_plane[chroma_index], 16, 224) - 0.5;
                uint8_t* pixel = rgba.data() + (static_cast<size_t>(y) * kWidth + x) * 4;
                pixel[0] = ToByte(luma_unit + 1.5748 * cr_unit);
                pixel[1] = ToByte(luma_unit - 0.1873 * cb_unit - 0.4681 * cr_unit);
                pixel[2] = ToByte(luma_unit + 1.8556 * cb_unit);
                pixel[3] = 0xff;
            }
        }
        return rgba;
    }

    void TestStillDecodes()
    {
        const std::vector<uint8_t> stream = ReadFixture("hevc_still.265");
        const std::vector<uint8_t> yuv = ReadFixture("hevc_still_yuv420.raw");
        Check(!stream.empty(), "HEVC fixture is missing");
        Check(yuv.size() == static_cast<size_t>(kWidth) * kHeight * 3 / 2,
            "HEVC reference has the wrong size");
        if (stream.empty() || yuv.size() != static_cast<size_t>(kWidth) * kHeight * 3 / 2)
            return;
        Check(HevcSoftwareDecoderAvailable(), "libde265 is not built in");

        // The plane reference above is 128x72; if the fixture ever moves, this
        // says so instead of letting the comparison fail on geometry later.
        HevcSequenceParams sps;
        if (ReadSpsGeometry(stream, sps))
            Check(sps.display_width == kWidth && sps.display_height == kHeight,
                "HEVC still fixture no longer matches the 128x72 plane reference");

        BackendSet backends;
        DecodeBlockRequest request;
        request.codec = IVP_LOAD_CODEC_HEVC;
        request.data = stream.data();
        request.size = stream.size();
        request.width = kWidth;
        request.height = kHeight;
        request.target_format = IVP_FORMAT_RGBA8;

        DecodedTile tile;
        std::string error;
        const IvpStatus status = backends.DecodePixels(request, tile, error);
        if (status != IVP_STATUS_OK)
        {
            std::printf("FAIL HEVC still did not decode: %s\n", error.c_str());
            std::fflush(stdout);
            ++g_failures;
            return;
        }

        Check(tile.width == kWidth && tile.height == kHeight,
            "HEVC still decoded to the wrong geometry");
        Check(tile.format == IVP_FORMAT_RGBA8, "HEVC still kept the wrong format");
        Check(tile.stride == kWidth * 4, "HEVC still has the wrong stride");
        Check(tile.pixels.size() == static_cast<size_t>(kWidth) * kHeight * 4,
            "HEVC still has the wrong pixel count");
        // Which backend serves this block depends on the build, not on the
        // machine alone: the delivery build keeps the per-codec claim off, so
        // the CPU path must serve it and nothing may be advertised as
        // accelerated (§7.1). A verification build that turns
        // IMAGELOADER_D3D12_DECODE_HEVC on must instead prove the claim is not
        // a lie — the hardware really served the block — and the pixel checks
        // below then prove the two rasters are interchangeable (measured
        // mean |delta| 0 on UHD 630, §7.2.5).
#if defined(IMAGELOADER_D3D12_DECODE_HEVC)
        if (GpuContext::Instance().HasProfile(IVP_LOAD_CODEC_HEVC))
        {
            Check(backends.LastBackend() == IVP_LOAD_BACKEND_HARDWARE,
                "HEVC was claimed by D3D12 but the hardware did not serve it");
            Check(backends.HasAcceleratedCodec(IVP_LOAD_CODEC_HEVC),
                "HEVC was served by hardware but is not advertised as accelerated");
        }
        else
        {
            // The switch only says "this build may claim"; the device still has
            // the last word, and then the block has to land back on the CPU.
            std::printf("hevc: no D3D12 HEVC profile on this machine, the claim "
                        "fell back to the CPU path\n");
            std::fflush(stdout);
            Check(backends.LastBackend() == IVP_LOAD_BACKEND_CPU,
                "HEVC claimed by D3D12 without a profile still did not fall back");
        }
#else
        // A software decode is the reference path: never a hardware fallback, and
        // never advertised as accelerated (§7.1).
        Check(backends.LastBackend() == IVP_LOAD_BACKEND_CPU,
            "HEVC still was not served by the CPU path");
        Check(!backends.HasAcceleratedCodec(IVP_LOAD_CODEC_HEVC),
            "HEVC is advertised as accelerated on this machine");
#endif

        const std::vector<uint8_t> expected = ExpectedRgba(yuv);
        double sum = 0.0;
        int worst = 0;
        int over_two = 0;
        for (size_t i = 0; i < expected.size(); ++i)
        {
            if ((i & 3u) == 3u)
                continue;
            const int diff = std::abs(static_cast<int>(tile.pixels[i]) -
                static_cast<int>(expected[i]));
            sum += diff;
            worst = std::max(worst, diff);
            if (diff > 2)
                ++over_two;
        }
        const double channels = static_cast<double>(kWidth) * kHeight * 3;
        std::printf("hevc: channel mean |diff| %.3f, worst %d, %d values over 2\n",
            sum / channels, worst, over_two);
        std::fflush(stdout);
        // Both decoders are conformant on this stream, so what remains is the
        // rounding of the 16-bit to 8-bit step, not a reconstruction difference.
        Check(worst <= 4, "HEVC samples differ from the reference decoder");
        Check(sum / channels < 0.75, "HEVC samples are off on average");
        Check(over_two * 1000 < static_cast<int>(channels),
            "HEVC samples drifted on more than 0.1% of channels");
    }

    // NV12 is the only surface the hardware path carries, so a 10-bit or 4:2:2
    // stream must stay on the CPU even when the per-codec claim is on. The
    // driver does not fail such a stream — it decodes it into NV12 and returns a
    // wrong picture (measured mean |delta| 66~88 against libde265) — so this
    // pins the backend's own refusal (design §7.2.2), not a driver limit.
    void TestNonNv12FormatsStayOnTheCpu()
    {
        struct Case
        {
            const char* file;
            const char* label;
        };
        const Case cases[] = {
            {"hevc_still_10bit.265", "10-bit 4:2:0"},
            {"hevc_still_12bit.265", "12-bit 4:2:0"},
            {"hevc_still_422.265", "8-bit 4:2:2"},
        };
        for (const Case& c : cases)
        {
            const std::vector<uint8_t> stream = ReadFixture(c.file);
            Check(!stream.empty(), "HEVC format fixture is missing");
            if (stream.empty())
                continue;

            // Take the geometry from the stream: these fixtures exist to prove
            // the refusal, so nothing here should depend on a lucky constant.
            HevcSequenceParams sps;
            if (!ReadSpsGeometry(stream, sps))
                continue;

            BackendSet backends;
            DecodeBlockRequest request;
            request.codec = IVP_LOAD_CODEC_HEVC;
            request.data = stream.data();
            request.size = stream.size();
            request.width = sps.display_width;
            request.height = sps.display_height;
            request.target_format = IVP_FORMAT_RGBA8;

            DecodedTile tile;
            std::string error;
            const IvpStatus status = backends.DecodePixels(request, tile, error);
            if (status != IVP_STATUS_OK)
            {
                std::printf("FAIL %s did not decode at all: %s\n", c.label,
                    error.c_str());
                std::fflush(stdout);
                ++g_failures;
                continue;
            }
            std::printf("hevc %s %ux%u (%u-bit, chroma idc %u): served by %s\n",
                c.label, sps.display_width, sps.display_height,
                sps.bit_depth_luma, sps.chroma_format_idc,
                backends.LastBackend() == IVP_LOAD_BACKEND_CPU ? "cpu"
                                                               : "hardware");
            std::fflush(stdout);
            Check(backends.LastBackend() == IVP_LOAD_BACKEND_CPU,
                "a non-NV12 HEVC stream was served by hardware");
        }
    }

    void TestUnknownCodecsAreNotClaimed()
    {
        BackendSet backends;
        // AV1 is a software path when dav1d is built in; either way it must
        // never be advertised as accelerated, and an empty block is rejected.
        Check(!backends.HasAcceleratedCodec(IVP_LOAD_CODEC_AV1),
            "AV1 is advertised as accelerated without a hardware backend");
        Check(backends.CanDecodePixels(IVP_LOAD_CODEC_AV1) ==
                Av1SoftwareDecoderAvailable(),
            "AV1 software decode availability disagrees with dav1d");

        DecodeBlockRequest request;
        request.codec = IVP_LOAD_CODEC_AV1;
        request.data = nullptr;
        request.size = 0;
        request.width = kWidth;
        request.height = kHeight;
        request.target_format = IVP_FORMAT_RGBA8;
        DecodedTile tile;
        std::string error;
        const IvpStatus av1_status = backends.DecodePixels(request, tile, error);
        if (Av1SoftwareDecoderAvailable())
        {
            Check(av1_status != IVP_STATUS_OK,
                "empty AV1 block was accepted as a picture");
            Check(!error.empty(), "empty AV1 block failed without a diagnostic");
        }
        else
        {
            Check(av1_status == IVP_STATUS_UNSUPPORTED,
                "AV1 is not rejected by every backend without dav1d");
        }

        // A codec id the plugin does not implement at all: no backend claims it,
        // so the seam must answer UNSUPPORTED instead of decoding something else.
        request.codec = IVP_LOAD_CODEC_WEBP;
        error.clear();
        Check(backends.DecodePixels(request, tile, error) ==
                IVP_STATUS_UNSUPPORTED,
            "an unimplemented codec is not rejected by every backend");
    }

    void TestGarbageIsRejected()
    {
        // Anything that is not a decodable access unit has to come back as an
        // error, not as a picture and not as a crash.
        std::vector<uint8_t> junk(64, 0xff);
        BackendSet backends;
        DecodeBlockRequest request;
        request.codec = IVP_LOAD_CODEC_HEVC;
        request.data = junk.data();
        request.size = junk.size();
        request.width = kWidth;
        request.height = kHeight;
        request.target_format = IVP_FORMAT_RGBA8;
        DecodedTile tile;
        std::string error;
        Check(backends.DecodePixels(request, tile, error) != IVP_STATUS_OK,
            "garbage HEVC was accepted as a picture");
        Check(!error.empty(), "garbage HEVC failed without a diagnostic");
    }

    void TestGeometryMismatchIsRejected()
    {
        const std::vector<uint8_t> stream = ReadFixture("hevc_still.265");
        if (stream.empty())
            return;
        // A block that declares more pixels than the picture holds would make the
        // caller index past the decoded frame, so it must fail instead.
        BackendSet backends;
        DecodeBlockRequest request;
        request.codec = IVP_LOAD_CODEC_HEVC;
        request.data = stream.data();
        request.size = stream.size();
        request.width = kWidth * 2;
        request.height = kHeight * 2;
        request.target_format = IVP_FORMAT_RGBA8;
        DecodedTile tile;
        std::string error;
        Check(backends.DecodePixels(request, tile, error) != IVP_STATUS_OK,
            "HEVC accepted a block larger than the picture");
    }
} // namespace

int main()
{
    TestStillDecodes();
    TestNonNv12FormatsStayOnTheCpu();
    TestUnknownCodecsAreNotClaimed();
    TestGarbageIsRejected();
    TestGeometryMismatchIsRejected();

    if (g_failures != 0)
    {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("hevc tests passed\n");
    return 0;
}
