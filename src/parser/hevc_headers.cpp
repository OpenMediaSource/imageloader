#include "hevc_headers.h"

#include <utility>

#include "bit_reader.h"

namespace imageloader
{
    namespace
    {
        // --- small syntax helpers -------------------------------------------

        bool ParseProfileTierLevel(BitReader& reader, bool profile_present,
            uint32_t max_sub_layers_minus1, uint32_t* profile_idc = nullptr,
            uint32_t* level_idc = nullptr)
        {
            if (max_sub_layers_minus1 > 7)
                return false;
            if (profile_present)
            {
                reader.SkipBits(2); // general_profile_space
                reader.SkipBits(1); // general_tier_flag
                const uint32_t idc = reader.ReadBits(5);
                if (profile_idc != nullptr)
                    *profile_idc = idc;
                reader.SkipBits(80); // compatibility flags + source flags + reserved
            }
            const uint32_t level = reader.ReadBits(8);
            if (level_idc != nullptr)
                *level_idc = level;

            bool sub_profile[8] = {};
            bool sub_level[8] = {};
            for (uint32_t i = 0; i < max_sub_layers_minus1; ++i)
            {
                sub_profile[i] = reader.ReadFlag();
                sub_level[i] = reader.ReadFlag();
            }
            if (max_sub_layers_minus1 > 0)
            {
                for (uint32_t i = max_sub_layers_minus1; i < 8; ++i)
                    reader.SkipBits(2); // reserved_zero_2bits
            }
            for (uint32_t i = 0; i < max_sub_layers_minus1; ++i)
            {
                if (sub_profile[i])
                    reader.SkipBits(88);
                if (sub_level[i])
                    reader.SkipBits(8);
            }
            return reader.Valid();
        }

        bool SkipScalingListData(BitReader& reader)
        {
            for (uint32_t size_id = 0; size_id < 4; ++size_id)
            {
                const uint32_t step = size_id == 3 ? 3 : 1;
                for (uint32_t matrix_id = 0; matrix_id < 6; matrix_id += step)
                {
                    const bool pred_mode = reader.ReadFlag();
                    if (!pred_mode)
                    {
                        reader.ReadUe(); // delta_coef
                        continue;
                    }
                    const uint32_t coef_num =
                        size_id == 0 ? 16 : 64; // 1 << (4 + (size_id << 1)), capped
                    if (size_id > 1)
                        reader.ReadSe(); // dc_coef_minus8
                    for (uint32_t i = 0; i < coef_num; ++i)
                        reader.ReadSe();
                }
            }
            return reader.Valid();
        }

        // short_term_ref_pic_set(): the parser only has to consume it correctly,
        // but the running NumDeltaPocs per set is needed because a predicted set
        // loops over the entries of the set it references.
        struct RefPicSetInfo
        {
            uint32_t num_delta_pocs = 0;
        };

        bool ParseShortTermRefPicSet(BitReader& reader, uint32_t index,
            uint32_t num_sets, std::vector<RefPicSetInfo>& sets)
        {
            bool inter_prediction = false;
            if (index != 0)
                inter_prediction = reader.ReadFlag();

            uint32_t num_delta_pocs = 0;
            if (inter_prediction)
            {
                uint32_t ref_index = index - 1;
                if (index == num_sets)
                {
                    const uint32_t delta_idx_minus1 = reader.ReadUe();
                    if (delta_idx_minus1 + 1u > index)
                        return false;
                    ref_index = index - (delta_idx_minus1 + 1u);
                }
                if (ref_index >= sets.size())
                    return false;
                reader.SkipBits(1);  // delta_rps_sign
                reader.ReadUe();     // abs_delta_rps_minus1
                const uint32_t count = sets[ref_index].num_delta_pocs;
                for (uint32_t j = 0; j <= count; ++j)
                {
                    const bool used = reader.ReadFlag();
                    if (!used)
                        reader.ReadFlag(); // use_delta_flag
                    else
                        ++num_delta_pocs;
                }
            }
            else
            {
                const uint32_t negative = reader.ReadUe();
                const uint32_t positive = reader.ReadUe();
                if (negative > 16 || positive > 16)
                    return false;
                for (uint32_t i = 0; i < negative; ++i)
                {
                    reader.ReadUe();   // delta_poc_s0_minus1
                    reader.ReadFlag(); // used_by_curr_pic_s0_flag
                }
                for (uint32_t i = 0; i < positive; ++i)
                {
                    reader.ReadUe();   // delta_poc_s1_minus1
                    reader.ReadFlag(); // used_by_curr_pic_s1_flag
                }
                num_delta_pocs = negative + positive;
            }
            sets.push_back(RefPicSetInfo{num_delta_pocs});
            return reader.Valid();
        }

        bool ParseSps(const uint8_t* rbsp, size_t size, HevcSequenceParams& sps,
            std::string& error)
        {
            BitReader reader(rbsp, size);
            reader.SkipBits(4); // sps_video_parameter_set_id
            const uint32_t max_sub_layers_minus1 = reader.ReadBits(3);
            reader.SkipBits(1); // sps_temporal_id_nesting_flag
            if (!ParseProfileTierLevel(reader, true, max_sub_layers_minus1,
                    &sps.profile_idc, &sps.level_idc))
            {
                error = "hevc: invalid profile_tier_level in SPS";
                return false;
            }
            sps.sps_id = reader.ReadUe();
            sps.chroma_format_idc = reader.ReadUe();
            if (sps.chroma_format_idc > 3)
            {
                error = "hevc: SPS chroma_format_idc out of range";
                return false;
            }
            if (sps.chroma_format_idc == 3)
                sps.separate_colour_plane = reader.ReadFlag();
            sps.coded_width = reader.ReadUe();
            sps.coded_height = reader.ReadUe();
            if (sps.coded_width == 0 || sps.coded_height == 0 ||
                sps.coded_width > 65536 || sps.coded_height > 65536)
            {
                error = "hevc: SPS picture size out of range";
                return false;
            }
            sps.display_width = sps.coded_width;
            sps.display_height = sps.coded_height;
            if (reader.ReadFlag()) // conformance_window_flag
            {
                const uint32_t left = reader.ReadUe();
                const uint32_t right = reader.ReadUe();
                const uint32_t top = reader.ReadUe();
                const uint32_t bottom = reader.ReadUe();
                const uint32_t sub_w =
                    (sps.chroma_format_idc == 1 || sps.chroma_format_idc == 2)
                    ? 2u : 1u;
                const uint32_t sub_h =
                    sps.chroma_format_idc == 1 ? 2u : 1u;
                const uint64_t width =
                    static_cast<uint64_t>(sps.coded_width) - sub_w * (left + right);
                const uint64_t height =
                    static_cast<uint64_t>(sps.coded_height) - sub_h * (top + bottom);
                if (width == 0 || height == 0)
                {
                    error = "hevc: SPS conformance window covers the picture";
                    return false;
                }
                sps.display_width = static_cast<uint32_t>(width);
                sps.display_height = static_cast<uint32_t>(height);
            }
            sps.bit_depth_luma = reader.ReadUe() + 8;
            sps.bit_depth_chroma = reader.ReadUe() + 8;
            if (sps.bit_depth_luma > 16 || sps.bit_depth_chroma > 16)
            {
                error = "hevc: SPS bit depth out of range";
                return false;
            }
            sps.log2_max_poc_lsb_minus4 = reader.ReadUe();
            const bool sub_layer_ordering =
                reader.ReadFlag();
            const uint32_t first_layer = sub_layer_ordering ? 0 : max_sub_layers_minus1;
            for (uint32_t i = first_layer; i <= max_sub_layers_minus1; ++i)
            {
                const uint32_t buffering = reader.ReadUe();
                const uint32_t reorder = reader.ReadUe();
                reader.ReadUe(); // sps_max_latency_increase_plus1
                if (i == max_sub_layers_minus1)
                {
                    sps.max_dec_pic_buffering_minus1 = buffering;
                    sps.max_num_reorder_pics = reorder;
                }
            }
            sps.log2_min_luma_coding_block_size_minus3 = reader.ReadUe();
            sps.log2_diff_max_min_luma_coding_block_size = reader.ReadUe();
            sps.log2_min_transform_block_size_minus2 = reader.ReadUe();
            sps.log2_diff_max_min_transform_block_size = reader.ReadUe();
            sps.max_transform_hierarchy_depth_inter = reader.ReadUe();
            sps.max_transform_hierarchy_depth_intra = reader.ReadUe();
            sps.scaling_list_enabled = reader.ReadFlag();
            if (sps.scaling_list_enabled)
            {
                if (reader.ReadFlag() && !SkipScalingListData(reader))
                {
                    error = "hevc: invalid scaling_list_data in SPS";
                    return false;
                }
            }
            sps.amp_enabled = reader.ReadFlag();
            sps.sao_enabled = reader.ReadFlag();
            sps.pcm_enabled = reader.ReadFlag();
            if (sps.pcm_enabled)
            {
                sps.pcm_bit_depth_luma_minus1 = reader.ReadBits(4);
                sps.pcm_bit_depth_chroma_minus1 = reader.ReadBits(4);
                sps.log2_min_pcm_luma_coding_block_size_minus3 = reader.ReadUe();
                sps.log2_diff_max_min_pcm_luma_coding_block_size = reader.ReadUe();
                sps.pcm_loop_filter_disabled = reader.ReadFlag();
            }
            sps.num_short_term_ref_pic_sets = reader.ReadUe();
            if (sps.num_short_term_ref_pic_sets > 64)
            {
                error = "hevc: SPS num_short_term_ref_pic_sets out of range";
                return false;
            }
            std::vector<RefPicSetInfo> sets;
            sets.reserve(sps.num_short_term_ref_pic_sets);
            for (uint32_t i = 0; i < sps.num_short_term_ref_pic_sets; ++i)
            {
                if (!ParseShortTermRefPicSet(reader, i,
                        sps.num_short_term_ref_pic_sets, sets))
                {
                    error = "hevc: invalid short_term_ref_pic_set in SPS";
                    return false;
                }
            }
            sps.long_term_ref_pics_present = reader.ReadFlag();
            if (sps.long_term_ref_pics_present)
            {
                sps.num_long_term_ref_pics_sps = reader.ReadUe();
                if (sps.num_long_term_ref_pics_sps > 32)
                {
                    error = "hevc: SPS num_long_term_ref_pics_sps out of range";
                    return false;
                }
                for (uint32_t i = 0; i < sps.num_long_term_ref_pics_sps; ++i)
                {
                    reader.SkipBits(
                        static_cast<int>(sps.log2_max_poc_lsb_minus4 + 4));
                    reader.ReadFlag(); // used_by_curr_pic_lt_sps_flag
                }
            }
            sps.temporal_mvp_enabled = reader.ReadFlag();
            sps.strong_intra_smoothing = reader.ReadFlag();
            // VUI and extensions are irrelevant to the picture parameters, so the
            // parse stops here; nothing below this point is needed by the driver.
            if (!reader.Valid())
            {
                error = "hevc: truncated SPS";
                return false;
            }
            return true;
        }

        bool ParsePps(const uint8_t* rbsp, size_t size, HevcPictureParams& pps,
            std::string& error)
        {
            BitReader reader(rbsp, size);
            pps.pps_id = reader.ReadUe();
            pps.sps_id = reader.ReadUe();
            pps.dependent_slice_segments_enabled = reader.ReadFlag();
            pps.output_flag_present = reader.ReadFlag();
            pps.num_extra_slice_header_bits = reader.ReadBits(3);
            pps.sign_data_hiding_enabled = reader.ReadFlag();
            pps.cabac_init_present = reader.ReadFlag();
            pps.num_ref_idx_l0_default_active_minus1 = reader.ReadUe();
            pps.num_ref_idx_l1_default_active_minus1 = reader.ReadUe();
            pps.init_qp_minus26 = reader.ReadSe();
            pps.constrained_intra_pred = reader.ReadFlag();
            pps.transform_skip_enabled = reader.ReadFlag();
            pps.cu_qp_delta_enabled = reader.ReadFlag();
            if (pps.cu_qp_delta_enabled)
                pps.diff_cu_qp_delta_depth = reader.ReadUe();
            pps.cb_qp_offset = reader.ReadSe();
            pps.cr_qp_offset = reader.ReadSe();
            pps.slice_chroma_qp_offsets_present = reader.ReadFlag();
            pps.weighted_pred = reader.ReadFlag();
            pps.weighted_bipred = reader.ReadFlag();
            pps.transquant_bypass_enabled = reader.ReadFlag();
            pps.tiles_enabled = reader.ReadFlag();
            pps.entropy_coding_sync_enabled = reader.ReadFlag();
            if (pps.tiles_enabled)
            {
                pps.num_tile_columns_minus1 = reader.ReadUe();
                pps.num_tile_rows_minus1 = reader.ReadUe();
                if (pps.num_tile_columns_minus1 > 18 || pps.num_tile_rows_minus1 > 20)
                {
                    error = "hevc: PPS tile grid out of range";
                    return false;
                }
                pps.uniform_spacing = reader.ReadFlag();
                if (!pps.uniform_spacing)
                {
                    for (uint32_t i = 0; i < pps.num_tile_columns_minus1; ++i)
                        pps.column_widths_minus1.push_back(reader.ReadUe());
                    for (uint32_t i = 0; i < pps.num_tile_rows_minus1; ++i)
                        pps.row_heights_minus1.push_back(reader.ReadUe());
                }
                pps.loop_filter_across_tiles = reader.ReadFlag();
            }
            pps.loop_filter_across_slices = reader.ReadFlag();
            pps.deblocking_filter_control_present = reader.ReadFlag();
            if (pps.deblocking_filter_control_present)
            {
                pps.deblocking_filter_override_enabled = reader.ReadFlag();
                pps.deblocking_filter_disabled = reader.ReadFlag();
                if (!pps.deblocking_filter_disabled)
                {
                    pps.beta_offset_div2 = reader.ReadSe();
                    pps.tc_offset_div2 = reader.ReadSe();
                }
            }
            if (reader.ReadFlag()) // pps_scaling_list_data_present_flag
            {
                if (!SkipScalingListData(reader))
                {
                    error = "hevc: invalid scaling_list_data in PPS";
                    return false;
                }
            }
            pps.lists_modification_present = reader.ReadFlag();
            pps.log2_parallel_merge_level_minus2 = reader.ReadUe();
            pps.slice_segment_header_extension_present = reader.ReadFlag();
            if (!reader.Valid())
            {
                error = "hevc: truncated PPS";
                return false;
            }
            return true;
        }
    } // namespace

    bool ParseHevcSpsNal(const uint8_t* nal, size_t size,
        HevcSequenceParams& out, std::string& error)
    {
        if (nal == nullptr || size < 3)
        {
            error = "hevc: SPS NAL unit is truncated";
            return false;
        }
        const uint32_t type = (nal[0] >> 1) & 0x3fu;
        if (type != kNalSps)
        {
            error = "hevc: NAL unit is not an SPS";
            return false;
        }
        const std::vector<uint8_t> rbsp =
            StripEmulationPrevention(nal + 2, size - 2);
        HevcSequenceParams sps;
        if (!ParseSps(rbsp.data(), rbsp.size(), sps, error))
            return false;
        out = std::move(sps);
        return true;
    }

    bool ParseHevcPpsNal(const uint8_t* nal, size_t size,
        HevcPictureParams& out, std::string& error)
    {
        if (nal == nullptr || size < 3)
        {
            error = "hevc: PPS NAL unit is truncated";
            return false;
        }
        const uint32_t type = (nal[0] >> 1) & 0x3fu;
        if (type != kNalPps)
        {
            error = "hevc: NAL unit is not a PPS";
            return false;
        }
        const std::vector<uint8_t> rbsp =
            StripEmulationPrevention(nal + 2, size - 2);
        HevcPictureParams pps;
        if (!ParsePps(rbsp.data(), rbsp.size(), pps, error))
            return false;
        out = std::move(pps);
        return true;
    }

    bool FindHevcSps(const uint8_t* data, size_t size, HevcSequenceParams& out,
        bool& found, std::string& error)
    {
        found = false;
        std::vector<NalSpan> nals;
        if (!SplitBitstream(data, size, nals))
        {
            error = "hevc: no NAL units found";
            return false;
        }
        for (const NalSpan& nal : nals)
        {
            if (nal.size < 2)
                continue;
            if (((nal.data[0] >> 1) & 0x3fu) != kNalSps)
                continue;
            found = true;
            return ParseHevcSpsNal(nal.data, nal.size, out, error);
        }
        error = "hevc: no SPS NAL unit found";
        return false;
    }
} // namespace imageloader
