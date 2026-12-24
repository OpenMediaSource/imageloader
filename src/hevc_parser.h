#ifndef IMAGELOADER_HEVC_PARSER_H
#define IMAGELOADER_HEVC_PARSER_H

// HEVC (H.265) parameter-set and access-unit parsing, reduced to exactly what
// the D3D11 video decoder needs. The driver parses the slice payload itself; it
// only needs the picture-level parameters (DXVA_PicParams_HEVC) plus a slice
// control table with the byte range of every slice NAL (DXVA_Slice_HEVC_Short).
//
// Scope: one access unit per call, one picture. Inter prediction is described
// only to the extent the structures demand; the intra stills an image loader
// meets (HEIF/AVIF-style single pictures) need no reference lists, and the
// parser refuses a picture that carries slices of a type it did not model
// instead of pretending it can describe them.

#include <cstdint>
#include <string>
#include <vector>

// dxva.h declares its mode GUIDs through DEFINE_GUID, so guiddef.h has to be in
// scope first; it also assumes the D3D11 video types exist.
#include <guiddef.h>
#include <d3d11.h>
#include <dxva.h>

namespace imageloader
{
    // SPS fields the picture parameters need, plus the geometry the caller
    // reports as the decoded image size.
    struct HevcSequenceParams
    {
        uint32_t sps_id = 0;
        // general_profile_idc / general_level_idc from the SPS. The driver's
        // decoder profile is a promise about which profiles it decodes (the
        // HEVC_VLD_MAIN GUID means Main only), so the parser reports what the
        // bitstream actually claims and the backend refuses a mismatch instead of
        // submitting a picture the driver would ignore.
        uint32_t profile_idc = 0;
        uint32_t level_idc = 0;
        uint32_t chroma_format_idc = 1;
        bool separate_colour_plane = false;
        // Coded size (luma samples) and display size after the conformance
        // window, which is what a still image means by its dimensions.
        uint32_t coded_width = 0;
        uint32_t coded_height = 0;
        uint32_t display_width = 0;
        uint32_t display_height = 0;
        uint32_t bit_depth_luma = 8;
        uint32_t bit_depth_chroma = 8;
        uint32_t log2_max_poc_lsb_minus4 = 0;
        uint32_t max_dec_pic_buffering_minus1 = 0;
        uint32_t max_num_reorder_pics = 0;
        uint32_t log2_min_luma_coding_block_size_minus3 = 0;
        uint32_t log2_diff_max_min_luma_coding_block_size = 0;
        uint32_t log2_min_transform_block_size_minus2 = 0;
        uint32_t log2_diff_max_min_transform_block_size = 0;
        uint32_t max_transform_hierarchy_depth_inter = 0;
        uint32_t max_transform_hierarchy_depth_intra = 0;
        bool scaling_list_enabled = false;
        bool amp_enabled = false;
        bool sao_enabled = false;
        bool pcm_enabled = false;
        uint32_t pcm_bit_depth_luma_minus1 = 0;
        uint32_t pcm_bit_depth_chroma_minus1 = 0;
        uint32_t log2_min_pcm_luma_coding_block_size_minus3 = 0;
        uint32_t log2_diff_max_min_pcm_luma_coding_block_size = 0;
        bool pcm_loop_filter_disabled = false;
        uint32_t num_short_term_ref_pic_sets = 0;
        bool long_term_ref_pics_present = false;
        uint32_t num_long_term_ref_pics_sps = 0;
        bool temporal_mvp_enabled = false;
        bool strong_intra_smoothing = false;
    };

    struct HevcPictureParams
    {
        uint32_t pps_id = 0;
        uint32_t sps_id = 0;
        bool dependent_slice_segments_enabled = false;
        bool output_flag_present = false;
        uint32_t num_extra_slice_header_bits = 0;
        bool sign_data_hiding_enabled = false;
        bool cabac_init_present = false;
        uint32_t num_ref_idx_l0_default_active_minus1 = 0;
        uint32_t num_ref_idx_l1_default_active_minus1 = 0;
        int32_t init_qp_minus26 = 0;
        bool constrained_intra_pred = false;
        bool transform_skip_enabled = false;
        bool cu_qp_delta_enabled = false;
        uint32_t diff_cu_qp_delta_depth = 0;
        int32_t cb_qp_offset = 0;
        int32_t cr_qp_offset = 0;
        bool slice_chroma_qp_offsets_present = false;
        bool weighted_pred = false;
        bool weighted_bipred = false;
        bool transquant_bypass_enabled = false;
        bool tiles_enabled = false;
        bool entropy_coding_sync_enabled = false;
        bool uniform_spacing = true;
        uint32_t num_tile_columns_minus1 = 0;
        uint32_t num_tile_rows_minus1 = 0;
        std::vector<uint32_t> column_widths_minus1;
        std::vector<uint32_t> row_heights_minus1;
        bool loop_filter_across_tiles = true;
        bool loop_filter_across_slices = true;
        bool deblocking_filter_control_present = false;
        bool deblocking_filter_override_enabled = false;
        bool deblocking_filter_disabled = false;
        int32_t beta_offset_div2 = 0;
        int32_t tc_offset_div2 = 0;
        bool lists_modification_present = false;
        uint32_t log2_parallel_merge_level_minus2 = 0;
        bool slice_segment_header_extension_present = false;
    };

    // One decoded picture, ready for the D3D11 decoder: the packed slice NAL
    // units, the slice table that points into them, and the picture parameters.
    struct HevcDecodeUnit
    {
        DXVA_PicParams_HEVC params{};
        std::vector<DXVA_Slice_HEVC_Short> slices;
        // Slice NAL units back to back, each preceded by 00 00 00 01; the slice
        // table offsets point at the start code, which is the layout the
        // hardware decoder expects (Microsoft's H.265 bitstream buffer).
        std::vector<uint8_t> bitstream;
        uint32_t display_width = 0;
        uint32_t display_height = 0;
        uint32_t coded_width = 0;
        uint32_t coded_height = 0;
        // general_profile_idc of the SPS: 1 = Main, 2 = Main 10, 3 = Main Still
        // Picture, 4 = Range Extensions, ...
        uint32_t profile_idc = 0;
        uint32_t level_idc = 0;
        bool idr = false;
        bool irap = false;
    };

    // Parses VPS/SPS/PPS (in any position before the slices) and the slice NAL
    // units of a single access unit. Returns false with a reason for anything it
    // cannot describe, including multi-picture input.
    bool ParseHevcAccessUnit(const uint8_t* data, size_t size,
        HevcDecodeUnit& out, std::string& error);

} // namespace imageloader

#endif // IMAGELOADER_HEVC_PARSER_H
