// AV1 syntax parsing (design §13.5 / N-11a): the two fixtures are parsed and
// every field the D3D11 submission copies is pinned, because a single misplaced
// bit in the frame header moves the tile group and the driver decodes garbage
// without complaining. The rejected shapes (profile, truncation, missing
// sequence header) are just as important: the adapter must fall back to dav1d
// instead of handing the driver a picture it cannot describe.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "av1_parser.h"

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

    std::vector<uint8_t> ReadData(const std::filesystem::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return {};
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>());
    }

    uint32_t ReadBigEndian32(const uint8_t* data)
    {
        return (static_cast<uint32_t>(data[0]) << 24) |
            (static_cast<uint32_t>(data[1]) << 16) |
            (static_cast<uint32_t>(data[2]) << 8) |
            static_cast<uint32_t>(data[3]);
    }

    // The payload of the `mdat` box. A still AVIF that is not a grid stores the
    // one item there verbatim, which is exactly the access unit the parser and
    // then the driver consume.
    std::vector<uint8_t> ExtractMdatPayload(const std::vector<uint8_t>& file)
    {
        size_t pos = 0;
        while (pos + 8 <= file.size())
        {
            uint64_t box_size = ReadBigEndian32(file.data() + pos);
            const uint8_t* type = file.data() + pos + 4;
            size_t header = 8;
            if (box_size == 1)
            {
                if (pos + 16 > file.size())
                    return {};
                box_size = (static_cast<uint64_t>(ReadBigEndian32(file.data() + pos + 8)) << 32) |
                    ReadBigEndian32(file.data() + pos + 12);
                header = 16;
            }
            if (box_size < header || pos + box_size > file.size())
                return {};
            if (std::memcmp(type, "mdat", 4) == 0)
                return std::vector<uint8_t>(file.begin() + pos + header,
                    file.begin() + pos + box_size);
            pos += static_cast<size_t>(box_size);
        }
        return {};
    }

    std::string DataDir()
    {
        return IMAGELOADER_TEST_DATA_DIR;
    }

    void TestReducedStillAvif()
    {
        const std::vector<uint8_t> file = ReadData(
            std::filesystem::path(DataDir()) / "avif_still.avif");
        Check(!file.empty(), "avif_still.avif fixture is missing");
        if (file.empty())
            return;
        const std::vector<uint8_t> payload = ExtractMdatPayload(file);
        Check(!payload.empty(), "avif_still.avif has no mdat payload");
        if (payload.empty())
            return;

        Av1Picture picture;
        std::string error;
        const bool parsed = ParseAv1AccessUnit(payload.data(), payload.size(),
            picture, error);
        Check(parsed, "avif_still.avif payload parses");
        if (!parsed)
        {
            std::printf("  parser said: %s\n", error.c_str());
            std::fflush(stdout);
            return;
        }
        Check(error.empty(), "successful parse leaves no error text");

        // Sequence header: profile 1 (4:4:4), 8-bit, still picture with the
        // reduced header, one tile.
        CheckEqual(picture.seq.profile, 1, "avif_still profile");
        Check(picture.seq.still_picture, "avif_still still_picture");
        Check(picture.seq.reduced_still_picture_header,
            "avif_still reduced_still_picture_header");
        CheckEqual(picture.seq.bitdepth, 8, "avif_still bitdepth");
        CheckEqual(picture.seq.subsampling_x, 0, "avif_still subsampling_x");
        CheckEqual(picture.seq.subsampling_y, 0, "avif_still subsampling_y");
        CheckEqual(picture.seq.max_width, 64, "avif_still max_width");
        CheckEqual(picture.seq.max_height, 48, "avif_still max_height");
        CheckEqual(picture.seq.enable_cdef ? 1u : 0u, 1, "avif_still cdef enabled");
        CheckEqual(picture.seq.enable_restoration ? 1u : 0u, 0,
            "avif_still restoration disabled");
        CheckEqual(picture.seq.enable_superres ? 1u : 0u, 0,
            "avif_still superres disabled");
        CheckEqual(picture.seq.film_grain_params_present ? 1u : 0u, 0,
            "avif_still film grain disabled");
        // The reduced header can only say "adaptive" for both, and the frame
        // header then codes the screen-content flag.
        CheckEqual(picture.seq.seq_force_screen_content_tools, 2,
            "avif_still adaptive screen_content_tools");
        CheckEqual(picture.seq.seq_force_integer_mv, 2,
            "avif_still adaptive integer mv");

        // Frame header values traced from the fixture's 55 header bits.
        CheckEqual(picture.frame.frame_type, kAv1FrameKey, "avif_still frame_type");
        Check(picture.frame.show_frame, "avif_still show_frame");
        Check(picture.frame.error_resilient_mode, "avif_still error_resilient");
        Check(!picture.frame.disable_cdf_update, "avif_still disable_cdf_update");
        Check(picture.frame.allow_screen_content_tools,
            "avif_still allow_screen_content_tools");
        Check(picture.frame.force_integer_mv, "avif_still integer mv forced");
        Check(!picture.frame.allow_intrabc, "avif_still allow_intrabc");
        Check(!picture.frame.have_render_size, "avif_still have_render_size");
        CheckEqual(picture.frame.width, 64, "avif_still frame_width");
        CheckEqual(picture.frame.height, 48, "avif_still frame_height");
        CheckEqual(picture.frame.render_width, 64, "avif_still render_width");
        CheckEqual(picture.frame.render_height, 48, "avif_still render_height");
        CheckEqual(picture.frame.primary_ref_frame, kAv1PrimaryRefNone,
            "avif_still primary_ref_frame");
        CheckEqual(picture.frame.refresh_frame_flags, 0xff,
            "avif_still refresh_frame_flags");
        Check(!picture.frame.refresh_context,
            "avif_still refresh_context stays off for a key frame");

        CheckEqual(picture.frame.tile_cols, 1, "avif_still tile_cols");
        CheckEqual(picture.frame.tile_rows, 1, "avif_still tile_rows");
        CheckEqual(picture.frame.tile_width_sb[0], 1, "avif_still tile_width_sb");
        CheckEqual(picture.frame.tile_height_sb[0], 1,
            "avif_still tile_height_sb");
        CheckEqual(picture.frame.tile_size_bytes, 1, "avif_still tile_size_bytes");

        CheckEqual(picture.frame.base_q_idx, 32, "avif_still base_q_idx");
        Check(!picture.frame.segmentation_enabled, "avif_still segmentation");
        Check(!picture.frame.delta_q_present, "avif_still delta_q_present");
        Check(!picture.frame.all_lossless, "avif_still all_lossless");
        CheckEqual(picture.frame.qm_y, 0, "avif_still qm_y stays unset");
        Check(!picture.frame.using_qmatrix, "avif_still using_qmatrix");

        CheckEqual(picture.frame.filter_level[0], 0, "avif_still filter_level[0]");
        CheckEqual(picture.frame.filter_level[1], 0, "avif_still filter_level[1]");
        CheckEqual(picture.frame.filter_level_u, 0, "avif_still filter_level_u");
        CheckEqual(picture.frame.sharpness_level, 0, "avif_still sharpness");
        Check(picture.frame.mode_ref_delta_enabled,
            "avif_still mode_ref_delta_enabled");
        Check(!picture.frame.mode_ref_delta_update,
            "avif_still mode_ref_delta_update");
        CheckEqual(picture.frame.ref_deltas[0], 1,
            "avif_still default ref_deltas[0]");
        Check(picture.frame.ref_deltas[4] == -1,
            "avif_still default ref_deltas[4]");
        Check(picture.frame.ref_deltas[6] == -1,
            "avif_still default ref_deltas[6]");

        CheckEqual(picture.frame.cdef_damping_minus_3, 0, "avif_still cdef damping");
        CheckEqual(picture.frame.cdef_bits, 0, "avif_still cdef bits");
        CheckEqual(picture.frame.cdef_y_pri_strength[0], 0,
            "avif_still cdef y strength");
        CheckEqual(picture.frame.cdef_uv_pri_strength[0], 0,
            "avif_still cdef uv primary strength");
        CheckEqual(picture.frame.cdef_uv_sec_strength[0], 0,
            "avif_still cdef uv secondary strength");
        CheckEqual(picture.frame.lr_type[0], kAv1RestoreNone, "avif_still lr y");
        CheckEqual(picture.frame.lr_type[1], kAv1RestoreNone, "avif_still lr u");
        CheckEqual(picture.frame.lr_type[2], kAv1RestoreNone, "avif_still lr v");
        CheckEqual(picture.frame.lr_unit_size_log2[0], 8,
            "avif_still restoration unit size default");
        CheckEqual(picture.frame.tx_mode, kAv1TxSelect, "avif_still tx_mode");
        Check(!picture.frame.reduced_tx_set, "avif_still reduced_tx_set");
        Check(!picture.frame.film_grain_apply, "avif_still film grain");

        // Tile group: one tile of 30 bytes starting at offset 0.
        CheckEqual(static_cast<uint32_t>(picture.tiles.size()), 1,
            "avif_still tile count");
        if (!picture.tiles.empty())
        {
            CheckEqual(picture.tiles[0].offset, 0, "avif_still tile offset");
            CheckEqual(picture.tiles[0].size, 30, "avif_still tile size");
            CheckEqual(picture.tiles[0].row, 0, "avif_still tile row");
            CheckEqual(picture.tiles[0].column, 0, "avif_still tile column");
        }
        CheckEqual(static_cast<uint32_t>(picture.tile_data.size()), 30,
            "avif_still tile data size");
    }

    // Encoded with ffmpeg's obu muxer from libaom (4:2:0 8-bit, so profile 0) and
    // the sequence header of a normal stream rather than the reduced one, which
    // is the other half of the header syntax.
    void TestProfile0Obu()
    {
        const std::vector<uint8_t> file = ReadData(
            std::filesystem::path(DataDir()) / "av1_profile0.obu");
        Check(!file.empty(), "av1_profile0.obu fixture is missing");
        if (file.empty())
            return;

        Av1Picture picture;
        std::string error;
        const bool parsed = ParseAv1AccessUnit(file.data(), file.size(), picture,
            error);
        Check(parsed, "av1_profile0.obu parses");
        if (!parsed)
        {
            std::printf("  parser said: %s\n", error.c_str());
            std::fflush(stdout);
            return;
        }

        CheckEqual(picture.seq.profile, 0, "profile0 seq_profile");
        Check(!picture.seq.reduced_still_picture_header,
            "profile0 uses the full sequence header");
        CheckEqual(picture.seq.bitdepth, 8, "profile0 bitdepth");
        CheckEqual(picture.seq.subsampling_x, 1, "profile0 subsampling_x");
        CheckEqual(picture.seq.subsampling_y, 1, "profile0 subsampling_y");
        CheckEqual(picture.seq.max_width, 256, "profile0 max_width");
        CheckEqual(picture.seq.max_height, 144, "profile0 max_height");
        CheckEqual(picture.seq.order_hint_bits != 0 ? 1u : 0u, 1,
            "profile0 codes order hints");
        Check(picture.seq.enable_order_hint, "profile0 enable_order_hint");

        CheckEqual(picture.frame.frame_type, kAv1FrameKey, "profile0 frame_type");
        CheckEqual(picture.frame.width, 256, "profile0 frame_width");
        CheckEqual(picture.frame.height, 144, "profile0 frame_height");
        CheckEqual(picture.frame.tile_cols, 1, "profile0 tile_cols");
        CheckEqual(picture.frame.tile_rows, 1, "profile0 tile_rows");
        Check(!picture.tiles.empty(), "profile0 has tile data");
        Check(!picture.tile_data.empty(), "profile0 tile payload is not empty");
    }

    void TestRejections()
    {
        Av1Picture picture;
        std::string error;

        Check(!ParseAv1AccessUnit(nullptr, 0, picture, error), "empty block fails");
        Check(!error.empty(), "empty block reports a reason");

        const std::vector<uint8_t> file = ReadData(
            std::filesystem::path(DataDir()) / "avif_still.avif");
        if (file.empty())
            return;
        std::vector<uint8_t> payload = ExtractMdatPayload(file);
        if (payload.empty())
            return;

        // Forbidden bit set: never a valid OBU header.
        std::vector<uint8_t> forbidden = payload;
        forbidden[0] |= 0x80;
        Check(!ParseAv1AccessUnit(forbidden.data(), forbidden.size(), picture,
            error), "forbidden obu bit is rejected");

        // Profile 3 does not exist; the third byte of the sequence header OBU
        // holds the three profile bits.
        std::vector<uint8_t> bad_profile = payload;
        bad_profile[2] = static_cast<uint8_t>((bad_profile[2] & 0x1f) | 0xe0);
        Check(!ParseAv1AccessUnit(bad_profile.data(), bad_profile.size(), picture,
            error), "seq_profile 3 is rejected");
        Check(error.find("profile") != std::string::npos,
            "profile rejection names the profile");

        // Cut the tile payload: the parser must notice instead of handing the
        // driver a short bitstream buffer.
        std::vector<uint8_t> truncated(payload.begin(), payload.end() - 5);
        Check(!ParseAv1AccessUnit(truncated.data(), truncated.size(), picture,
            error), "truncated tile data is rejected");

        // Only the frame OBU: without a sequence header nothing describes the
        // picture size or the surface format.
        const size_t frame_header_obu = 8; // 0x0a + size + 6 bytes of header
        std::vector<uint8_t> frame_only(payload.begin() + frame_header_obu,
            payload.end());
        Check(!ParseAv1AccessUnit(frame_only.data(), frame_only.size(), picture,
            error), "frame without a sequence header is rejected");
    }
} // namespace

int main()
{
    TestReducedStillAvif();
    TestProfile0Obu();
    TestRejections();

    if (g_failures != 0)
    {
        std::printf("%d checks failed\n", g_failures);
        return 1;
    }
    std::printf("av1 parser checks passed\n");
    return 0;
}
