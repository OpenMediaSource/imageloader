#ifndef IMAGELOADER_HEVC_HEADERS_H
#define IMAGELOADER_HEVC_HEADERS_H

// HEVC (H.265) NAL and parameter-set parsing with no DXVA/D3D dependency, so
// the CPU-only core can read an elementary stream's SPS for PROBE/OPEN while
// the hardware backend keeps its own picture-parameter assembly on top.
//
// Scope: one SPS or PPS NAL unit per call, or the first SPS of a bounded
// bitstream prefix. Anything the picture-level DXVA structures need beyond
// these fields stays in hevc_parser.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace imageloader
{
    enum HevcNalType : uint32_t
    {
        kNalTrailN = 0,
        kNalTrailR = 1,
        kNalBlaWLp = 16,
        kNalBlaWRadl = 17,
        kNalBlaNlp = 18,
        kNalIdrWRadl = 19,
        kNalIdrNlp = 20,
        kNalCraNut = 21,
        kNalVps = 32,
        kNalSps = 33,
        kNalPps = 34,
        kNalAud = 35,
        kNalEos = 36,
        kNalEob = 37,
        kNalPrefixSei = 39,
        kNalSuffixSei = 40,
    };

    inline bool IsHevcVcl(uint32_t type) { return type < 32; }
    inline bool IsHevcIrap(uint32_t type) { return type >= 16 && type <= 23; }
    inline bool IsHevcIdr(uint32_t type)
    {
        return type == kNalIdrWRadl || type == kNalIdrNlp;
    }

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

    // `nal` includes the 2-byte NAL header; emulation prevention is removed
    // internally. Returns false with a reason for malformed input.
    bool ParseHevcSpsNal(const uint8_t* nal, size_t size,
        HevcSequenceParams& out, std::string& error);
    bool ParseHevcPpsNal(const uint8_t* nal, size_t size,
        HevcPictureParams& out, std::string& error);

    // Scans a bitstream for the first SPS NAL and parses it. `found` tells a
    // caller why a false return happened: false means the data carries no SPS
    // NAL at all (not HEVC, or the prefix was too short), true means an SPS was
    // present but malformed. Callers must bound `size` themselves (design §9).
    bool FindHevcSps(const uint8_t* data, size_t size, HevcSequenceParams& out,
        bool& found, std::string& error);
} // namespace imageloader

#endif // IMAGELOADER_HEVC_HEADERS_H
