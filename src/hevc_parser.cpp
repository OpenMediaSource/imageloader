#include "hevc_parser.h"

#include <cstring>
#include <utility>

#include "bit_reader.h"

namespace imageloader
{
    namespace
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

        bool IsVcl(uint32_t type) { return type < 32; }
        bool IsIrap(uint32_t type) { return type >= 16 && type <= 23; }
        bool IsIdr(uint32_t type) { return type == kNalIdrWRadl || type == kNalIdrNlp; }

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

        uint32_t CeilDiv(uint32_t value, uint32_t divisor)
        {
            return divisor == 0 ? 0 : (value + divisor - 1) / divisor;
        }

        // Uniform tile spacing: distribute |count| columns over |total| CTBs the
        // way the spec's uniform_spacing_flag does, then hand back widths in CTBs.
        void UniformTileSizes(uint32_t total, uint32_t tiles,
            std::vector<uint32_t>& sizes)
        {
            sizes.clear();
            if (tiles == 0)
                return;
            const uint32_t base = total / tiles;
            const uint32_t extra = total % tiles;
            for (uint32_t i = 0; i < tiles; ++i)
                sizes.push_back(base + (i < extra ? 1u : 0u));
        }
    } // namespace

    bool ParseHevcAccessUnit(const uint8_t* data, size_t size,
        HevcDecodeUnit& out, std::string& error)
    {
        std::vector<NalSpan> nals;
        if (!SplitBitstream(data, size, nals))
        {
            error = "hevc: no NAL units found";
            return false;
        }

        HevcSequenceParams sps;
        HevcPictureParams pps;
        bool have_sps = false;
        bool have_pps = false;
        bool picture_open = false;
        uint32_t vcl_count = 0;

        out.bitstream.clear();
        out.slices.clear();

        for (const NalSpan& nal : nals)
        {
            if (nal.size < 2)
                continue;
            const uint32_t type = (nal.data[0] >> 1) & 0x3fu;
            const uint8_t* payload = nal.data + 2;
            const size_t payload_size = nal.size - 2;

            if (type == kNalSps)
            {
                const std::vector<uint8_t> rbsp =
                    StripEmulationPrevention(payload, payload_size);
                if (!ParseSps(rbsp.data(), rbsp.size(), sps, error))
                    return false;
                have_sps = true;
                continue;
            }
            if (type == kNalPps)
            {
                const std::vector<uint8_t> rbsp =
                    StripEmulationPrevention(payload, payload_size);
                if (!ParsePps(rbsp.data(), rbsp.size(), pps, error))
                    return false;
                have_pps = true;
                continue;
            }
            if (!IsVcl(type))
                continue; // VPS/AUD/SEI/EOS carry nothing the driver needs here

            if (!have_sps || !have_pps)
            {
                error = "hevc: slice before SPS/PPS";
                return false;
            }

            // Count pictures, not slices: a picture starts at a slice whose
            // first_slice_segment_in_pic_flag is set. A second one in the same
            // block means the block is not a single picture, which is the only
            // shape this backend promises.
            const std::vector<uint8_t> rbsp =
                StripEmulationPrevention(payload, payload_size);
            BitReader slice_reader(rbsp.data(), rbsp.size());
            const bool first_slice = slice_reader.ReadFlag();
            if (!slice_reader.Valid())
            {
                error = "hevc: truncated slice segment header";
                return false;
            }
            if (first_slice)
            {
                if (picture_open)
                {
                    error = "hevc: block holds more than one picture";
                    return false;
                }
                picture_open = true;
            }
            else if (!picture_open)
            {
                error = "hevc: block starts mid-picture";
                return false;
            }

            // Slice NAL units are packed back to back, each behind a 4-byte start
            // code, and the slice table points at the start code. The decoder
            // re-reads the slice headers from these bytes.
            out.bitstream.push_back(0);
            out.bitstream.push_back(0);
            out.bitstream.push_back(0);
            out.bitstream.push_back(1);
            const uint32_t offset = static_cast<uint32_t>(out.bitstream.size());
            out.bitstream.insert(out.bitstream.end(), nal.data, nal.data + nal.size);
            DXVA_Slice_HEVC_Short slice{};
            slice.BSNALunitDataLocation = offset - 4;
            slice.SliceBytesInBuffer =
                static_cast<UINT>(out.bitstream.size() - slice.BSNALunitDataLocation);
            slice.wBadSliceChopping = 0;
            out.slices.push_back(slice);
            ++vcl_count;

            if (IsIrap(type))
                out.irap = true;
            if (IsIdr(type))
                out.idr = true;
        }

        if (!picture_open || out.slices.empty())
        {
            error = "hevc: no slice data in block";
            return false;
        }
        if (!out.irap || !out.idr)
        {
            // Inter pictures need reference lists this parser does not model, and
            // an image loader only ever meets the intra still of a container.
            error = "hevc: only IDR pictures are supported";
            return false;
        }

        out.display_width = sps.display_width;
        out.display_height = sps.display_height;
        out.coded_width = sps.coded_width;
        out.coded_height = sps.coded_height;
        out.profile_idc = sps.profile_idc;
        out.level_idc = sps.level_idc;

        const uint32_t min_cb = 1u << (sps.log2_min_luma_coding_block_size_minus3 + 3);
        const uint32_t ctb_log2 = sps.log2_min_luma_coding_block_size_minus3 + 3 +
            sps.log2_diff_max_min_luma_coding_block_size;
        const uint32_t ctb = 1u << ctb_log2;
        const uint32_t pic_ctbs_x = CeilDiv(sps.coded_width, ctb);
        const uint32_t pic_ctbs_y = CeilDiv(sps.coded_height, ctb);

        DXVA_PicParams_HEVC& params = out.params;
        params = DXVA_PicParams_HEVC{};
        params.PicWidthInMinCbsY =
            static_cast<USHORT>(CeilDiv(sps.coded_width, min_cb));
        params.PicHeightInMinCbsY =
            static_cast<USHORT>(CeilDiv(sps.coded_height, min_cb));
        params.chroma_format_idc = sps.chroma_format_idc;
        params.separate_colour_plane_flag = sps.separate_colour_plane ? 1 : 0;
        params.bit_depth_luma_minus8 = sps.bit_depth_luma - 8;
        params.bit_depth_chroma_minus8 = sps.bit_depth_chroma - 8;
        params.log2_max_pic_order_cnt_lsb_minus4 = sps.log2_max_poc_lsb_minus4;
        // A still decodes alone: no reordering, no bi-prediction.
        params.NoPicReorderingFlag = 1;
        params.NoBiPredFlag = 1;
        params.CurrPic.bPicEntry = 0;
        params.sps_max_dec_pic_buffering_minus1 =
            static_cast<UCHAR>(sps.max_dec_pic_buffering_minus1);
        params.log2_min_luma_coding_block_size_minus3 =
            static_cast<UCHAR>(sps.log2_min_luma_coding_block_size_minus3);
        params.log2_diff_max_min_luma_coding_block_size =
            static_cast<UCHAR>(sps.log2_diff_max_min_luma_coding_block_size);
        params.log2_min_transform_block_size_minus2 =
            static_cast<UCHAR>(sps.log2_min_transform_block_size_minus2);
        params.log2_diff_max_min_transform_block_size =
            static_cast<UCHAR>(sps.log2_diff_max_min_transform_block_size);
        params.max_transform_hierarchy_depth_inter =
            static_cast<UCHAR>(sps.max_transform_hierarchy_depth_inter);
        params.max_transform_hierarchy_depth_intra =
            static_cast<UCHAR>(sps.max_transform_hierarchy_depth_intra);
        params.num_short_term_ref_pic_sets =
            static_cast<UCHAR>(sps.num_short_term_ref_pic_sets);
        params.num_long_term_ref_pics_sps =
            static_cast<UCHAR>(sps.num_long_term_ref_pics_sps);
        params.num_ref_idx_l0_default_active_minus1 =
            static_cast<UCHAR>(pps.num_ref_idx_l0_default_active_minus1);
        params.num_ref_idx_l1_default_active_minus1 =
            static_cast<UCHAR>(pps.num_ref_idx_l1_default_active_minus1);
        params.init_qp_minus26 = static_cast<CHAR>(pps.init_qp_minus26);

        params.scaling_list_enabled_flag = sps.scaling_list_enabled ? 1 : 0;
        params.amp_enabled_flag = sps.amp_enabled ? 1 : 0;
        params.sample_adaptive_offset_enabled_flag = sps.sao_enabled ? 1 : 0;
        params.pcm_enabled_flag = sps.pcm_enabled ? 1 : 0;
        params.pcm_sample_bit_depth_luma_minus1 =
            sps.pcm_bit_depth_luma_minus1 & 0xfu;
        params.pcm_sample_bit_depth_chroma_minus1 =
            sps.pcm_bit_depth_chroma_minus1 & 0xfu;
        params.log2_min_pcm_luma_coding_block_size_minus3 =
            sps.log2_min_pcm_luma_coding_block_size_minus3 & 0x3u;
        params.log2_diff_max_min_pcm_luma_coding_block_size =
            sps.log2_diff_max_min_pcm_luma_coding_block_size & 0x3u;
        params.pcm_loop_filter_disabled_flag = sps.pcm_loop_filter_disabled ? 1 : 0;
        params.long_term_ref_pics_present_flag =
            sps.long_term_ref_pics_present ? 1 : 0;
        params.sps_temporal_mvp_enabled_flag = sps.temporal_mvp_enabled ? 1 : 0;
        params.strong_intra_smoothing_enabled_flag =
            sps.strong_intra_smoothing ? 1 : 0;
        params.dependent_slice_segments_enabled_flag =
            pps.dependent_slice_segments_enabled ? 1 : 0;
        params.output_flag_present_flag = pps.output_flag_present ? 1 : 0;
        params.num_extra_slice_header_bits = pps.num_extra_slice_header_bits & 0x7u;
        params.sign_data_hiding_enabled_flag =
            pps.sign_data_hiding_enabled ? 1 : 0;
        params.cabac_init_present_flag = pps.cabac_init_present ? 1 : 0;

        params.constrained_intra_pred_flag = pps.constrained_intra_pred ? 1 : 0;
        params.transform_skip_enabled_flag = pps.transform_skip_enabled ? 1 : 0;
        params.cu_qp_delta_enabled_flag = pps.cu_qp_delta_enabled ? 1 : 0;
        params.pps_slice_chroma_qp_offsets_present_flag =
            pps.slice_chroma_qp_offsets_present ? 1 : 0;
        params.weighted_pred_flag = pps.weighted_pred ? 1 : 0;
        params.weighted_bipred_flag = pps.weighted_bipred ? 1 : 0;
        params.transquant_bypass_enabled_flag =
            pps.transquant_bypass_enabled ? 1 : 0;
        params.tiles_enabled_flag = pps.tiles_enabled ? 1 : 0;
        params.entropy_coding_sync_enabled_flag =
            pps.entropy_coding_sync_enabled ? 1 : 0;
        params.uniform_spacing_flag = pps.tiles_enabled ? (pps.uniform_spacing ? 1 : 0) : 1;
        params.loop_filter_across_tiles_enabled_flag =
            pps.loop_filter_across_tiles ? 1 : 0;
        params.pps_loop_filter_across_slices_enabled_flag =
            pps.loop_filter_across_slices ? 1 : 0;
        params.deblocking_filter_override_enabled_flag =
            pps.deblocking_filter_override_enabled ? 1 : 0;
        params.pps_deblocking_filter_disabled_flag =
            pps.deblocking_filter_disabled ? 1 : 0;
        params.lists_modification_present_flag =
            pps.lists_modification_present ? 1 : 0;
        params.slice_segment_header_extension_present_flag =
            pps.slice_segment_header_extension_present ? 1 : 0;
        params.IrapPicFlag = 1;
        params.IdrPicFlag = 1;
        params.IntraPicFlag = 1;

        params.pps_cb_qp_offset = static_cast<CHAR>(pps.cb_qp_offset);
        params.pps_cr_qp_offset = static_cast<CHAR>(pps.cr_qp_offset);
        params.num_tile_columns_minus1 =
            static_cast<UCHAR>(pps.tiles_enabled ? pps.num_tile_columns_minus1 : 0);
        params.num_tile_rows_minus1 =
            static_cast<UCHAR>(pps.tiles_enabled ? pps.num_tile_rows_minus1 : 0);

        // Tile geometry in CTBs minus one, the unit the driver expects. Uniform
        // spacing is expanded here because the driver does not do it itself.
        std::vector<uint32_t> column_widths;
        std::vector<uint32_t> row_heights;
        if (pps.tiles_enabled)
        {
            if (pps.uniform_spacing)
            {
                UniformTileSizes(pic_ctbs_x, pps.num_tile_columns_minus1 + 1,
                    column_widths);
                UniformTileSizes(pic_ctbs_y, pps.num_tile_rows_minus1 + 1,
                    row_heights);
            }
            else
            {
                column_widths = pps.column_widths_minus1;
                row_heights = pps.row_heights_minus1;
                for (uint32_t& value : column_widths)
                    ++value;
                for (uint32_t& value : row_heights)
                    ++value;
            }
        }
        if (column_widths.empty())
            column_widths.push_back(pic_ctbs_x);
        if (row_heights.empty())
            row_heights.push_back(pic_ctbs_y);
        for (size_t i = 0; i < column_widths.size() && i < 19; ++i)
        {
            params.column_width_minus1[i] =
                static_cast<USHORT>(column_widths[i] > 0 ? column_widths[i] - 1 : 0);
        }
        for (size_t i = 0; i < row_heights.size() && i < 21; ++i)
        {
            params.row_height_minus1[i] =
                static_cast<USHORT>(row_heights[i] > 0 ? row_heights[i] - 1 : 0);
        }

        params.diff_cu_qp_delta_depth = static_cast<UCHAR>(pps.diff_cu_qp_delta_depth);
        params.pps_beta_offset_div2 = static_cast<CHAR>(pps.beta_offset_div2);
        params.pps_tc_offset_div2 = static_cast<CHAR>(pps.tc_offset_div2);
        params.log2_parallel_merge_level_minus2 =
            static_cast<UCHAR>(pps.log2_parallel_merge_level_minus2);
        params.CurrPicOrderCntVal = 0;

        // No reference pictures: every entry invalid, nothing to order.
        for (DXVA_PicEntry_HEVC& entry : params.RefPicList)
            entry.bPicEntry = 0xff;
        for (INT& poc : params.PicOrderCntValList)
            poc = 0;
        for (UCHAR& index : params.RefPicSetStCurrBefore)
            index = 0xff;
        for (UCHAR& index : params.RefPicSetStCurrAfter)
            index = 0xff;
        for (UCHAR& index : params.RefPicSetLtCurr)
            index = 0xff;
        params.StatusReportFeedbackNumber = 0;

        (void)vcl_count;
        return true;
    }
} // namespace imageloader
