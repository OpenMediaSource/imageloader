#ifndef IMAGELOADER_AV1_PARSER_H
#define IMAGELOADER_AV1_PARSER_H

// AV1 sequence header, frame header and tile group parsing, reduced to exactly
// what the hardware video decoder needs: DXVA_PicParams_AV1 is filled field by
// field from these numbers and the tile group has to be located byte-exactly,
// so the parser reads every syntax element that comes before the tile data and
// refuses the pictures it cannot describe instead of guessing.
//
// The structures are deliberately neutral (no dxva.h, no D3D) so the syntax can
// be unit-tested on any machine; src/decode/av1_dxva.cpp is the only place that
// knows how a driver wants them laid out.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace imageloader
{
    // FrameRestorationType (spec 6.10.15). These are the AV1 specification's own
    // values, and DXVA_PicParams_AV1 documents frame_restoration_type with the
    // same numbering, so the driver boundary does not remap them.
    enum : uint32_t
    {
        kAv1RestoreNone = 0,
        kAv1RestoreWiener = 1,
        kAv1RestoreSgrproj = 2,
        kAv1RestoreSwitchable = 3,
    };

    // FrameType (spec 6.8.2).
    enum : uint32_t
    {
        kAv1FrameKey = 0,
        kAv1FrameInter = 1,
        kAv1FrameIntraOnly = 2,
        kAv1FrameSwitch = 3,
    };

    // TxMode (spec 6.8.21); DXVA carries the same numbering.
    enum : uint32_t
    {
        kAv1TxOnly4x4 = 0,
        kAv1TxLargest = 1,
        kAv1TxSelect = 2,
    };

    // "None of this is present" sentinels, used where a syntax element is
    // derived from a reference frame the still picture does not have.
    enum : uint32_t
    {
        kAv1PrimaryRefNone = 7,
        kAv1NoContextUpdate = 0,
    };

    struct Av1SequenceHeader
    {
        uint32_t profile = 0;
        bool still_picture = false;
        bool reduced_still_picture_header = false;

        uint32_t width_n_bits = 0;
        uint32_t height_n_bits = 0;
        uint32_t max_width = 0;
        uint32_t max_height = 0;

        bool use_128x128_superblock = false;
        bool enable_filter_intra = false;
        bool enable_intra_edge_filter = false;
        bool enable_interintra_compound = false;
        bool enable_masked_compound = false;
        bool enable_warped_motion = false;
        bool enable_dual_filter = false;
        bool enable_order_hint = false;
        bool enable_jnt_comp = false;
        bool enable_ref_frame_mvs = false;
        // 2 means "adaptive": the frame header carries the real flag.
        uint32_t seq_force_screen_content_tools = 0;
        uint32_t seq_force_integer_mv = 0;
        uint32_t order_hint_bits = 0;
        bool enable_superres = false;
        bool enable_cdef = false;
        bool enable_restoration = false;

        // 8, 10 or 12; derived from high_bitdepth/twelve_bit as the spec does.
        uint32_t bitdepth = 8;
        bool monochrome = false;
        bool color_description_present = false;
        uint32_t color_primaries = 2; // UNSPECIFIED
        uint32_t transfer_characteristics = 2;
        uint32_t matrix_coefficients = 2;
        uint32_t color_range = 0;
        uint32_t subsampling_x = 0;
        uint32_t subsampling_y = 0;
        bool separate_uv_delta_q = false;
        bool film_grain_params_present = false;
    };

    struct Av1FrameHeader
    {
        uint32_t frame_type = kAv1FrameKey;
        bool show_frame = false;
        bool showable_frame = false;
        bool error_resilient_mode = false;
        bool disable_cdf_update = false;
        bool allow_screen_content_tools = false;
        bool force_integer_mv = false;
        bool frame_size_override = false;
        uint32_t order_hint = 0;
        uint32_t primary_ref_frame = kAv1PrimaryRefNone;
        uint32_t refresh_frame_flags = 0;
        // Already the picture size the driver decodes, i.e.
        // frame_width_minus_1 + 1 and frame_height_minus_1 + 1.
        uint32_t width = 0;
        uint32_t height = 0;
        bool have_render_size = false;
        uint32_t render_width = 0;
        uint32_t render_height = 0;
        bool allow_intrabc = false;
        bool refresh_context = false;

        // Tiling. `tile_width_sb`/`tile_height_sb` are in superblocks, which is
        // also the unit DXVA_PicParams_AV1.tiles.widths/heights use.
        uint32_t tile_cols = 0;
        uint32_t tile_rows = 0;
        uint32_t tile_width_sb[64] = {};
        uint32_t tile_height_sb[64] = {};
        uint32_t context_update_id = kAv1NoContextUpdate;
        uint32_t tile_size_bytes = 0;

        uint32_t base_q_idx = 0;
        int32_t delta_q_y_dc = 0;
        int32_t delta_q_u_dc = 0;
        int32_t delta_q_v_dc = 0;
        int32_t delta_q_u_ac = 0;
        int32_t delta_q_v_ac = 0;
        bool using_qmatrix = false;
        uint32_t qm_y = 0;
        uint32_t qm_u = 0;
        uint32_t qm_v = 0;

        bool segmentation_enabled = false;
        bool segmentation_update_map = false;
        bool segmentation_update_data = false;
        bool segmentation_temporal_update = false;
        bool feature_enabled[8][8] = {};
        int16_t feature_value[8][8] = {};

        bool delta_q_present = false;
        uint32_t delta_q_res = 0;
        bool delta_lf_present = false;
        uint32_t delta_lf_res = 0;
        bool delta_lf_multi = false;

        // Every segment quantises to zero and no delta is coded: the frame has
        // no loop filter, cdef, restoration or tx_mode bits at all.
        bool all_lossless = false;

        uint32_t filter_level[2] = {};
        uint32_t filter_level_u = 0;
        uint32_t filter_level_v = 0;
        uint32_t sharpness_level = 0;
        bool mode_ref_delta_enabled = false;
        bool mode_ref_delta_update = false;
        int8_t ref_deltas[8] = {};
        int8_t mode_deltas[2] = {};

        // Stored as read: cdef_damping_minus_3 and the 2-bit cdef strengths.
        uint32_t cdef_damping_minus_3 = 0;
        uint32_t cdef_bits = 0;
        uint8_t cdef_y_pri_strength[8] = {};
        uint8_t cdef_y_sec_strength[8] = {};
        uint8_t cdef_uv_pri_strength[8] = {};
        uint8_t cdef_uv_sec_strength[8] = {};

        uint32_t lr_type[3] = {};
        uint32_t lr_unit_size_log2[3] = {};

        uint32_t tx_mode = kAv1TxOnly4x4;
        bool reduced_tx_set = false;

        bool film_grain_apply = false;
    };

    // One tile of the tile group: a byte range inside `Av1Picture.tile_data`.
    // Multi-tile pictures are the normal case for large stills, so the tile
    // table is a vector rather than a single range.
    struct Av1Tile
    {
        uint32_t offset = 0;
        uint32_t size = 0;
        uint32_t row = 0;
        uint32_t column = 0;
    };

    struct Av1Picture
    {
        Av1SequenceHeader seq;
        Av1FrameHeader frame;
        std::vector<Av1Tile> tiles;
        // The tile group payload, back to back, exactly as it appeared after the
        // frame header's byte alignment. This is what goes into the driver's
        // bitstream buffer, and every tile offset is relative to it.
        std::vector<uint8_t> tile_data;
    };

    // Parses one AV1 access unit (the payload of an AVIF/HEIF item: temporal
    // delimiter / sequence header / frame, in any order, one picture). Returns
    // false with a reason for anything it cannot describe: inter frames,
    // show_existing_frame, film grain, superres, monochrome, frame ids, decoder
    // model info, more than 64 tiles, partial or repeated tile groups.
    bool ParseAv1AccessUnit(const uint8_t* data, size_t size, Av1Picture& out,
        std::string& error);

} // namespace imageloader

#endif // IMAGELOADER_AV1_PARSER_H
