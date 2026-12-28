#include "hevc_parser.h"

#include <cstring>
#include <utility>

#include "bit_reader.h"

namespace imageloader
{
    namespace
    {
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

        // HEVC has no picture-parameter buffer: the driver parses VPS/SPS/PPS out
        // of the bitstream itself, so they travel with the slices, in front of
        // them, each behind a 4-byte start code. Leaving them out makes a strict
        // driver reject the whole submission (E_INVALIDARG from
        // SubmitDecoderBuffers, measured on Intel UHD Graphics 630).
        const auto emit_nal = [&out](const NalSpan& nal)
        {
            out.bitstream.push_back(0);
            out.bitstream.push_back(0);
            out.bitstream.push_back(0);
            out.bitstream.push_back(1);
            out.bitstream.insert(out.bitstream.end(), nal.data, nal.data + nal.size);
        };

        for (const NalSpan& nal : nals)
        {
            if (nal.size < 2)
                continue;
            const uint32_t type = (nal.data[0] >> 1) & 0x3fu;
            const uint8_t* payload = nal.data + 2;
            const size_t payload_size = nal.size - 2;

            if (type == kNalVps)
            {
                emit_nal(nal);
                continue;
            }
            if (type == kNalSps)
            {
                if (!ParseHevcSpsNal(nal.data, nal.size, sps, error))
                    return false;
                have_sps = true;
                emit_nal(nal);
                continue;
            }
            if (type == kNalPps)
            {
                if (!ParseHevcPpsNal(nal.data, nal.size, pps, error))
                    return false;
                have_pps = true;
                emit_nal(nal);
                continue;
            }
            if (!IsHevcVcl(type))
                continue; // AUD/SEI/EOS carry nothing the driver needs here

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

            if (IsHevcIrap(type))
                out.irap = true;
            if (IsHevcIdr(type))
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
