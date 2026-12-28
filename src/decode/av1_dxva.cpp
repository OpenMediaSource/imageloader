#include "av1_dxva.h"

#include <windows.h>

#include <guiddef.h>
#include <d3d11.h>
#include <dxva.h>

#include <cstring>
#include <string>
#include <vector>

#include "av1_parser.h"

namespace imageloader
{
    namespace
    {
        // DXVA_PicParams_AV1::loop_filter.log2_restoration_unit_size when the
        // frame uses no loop restoration at all: the reference tells hosts to
        // write 8 there rather than the "not coded" zero.
        constexpr uint16_t kNoRestorationUnitLog2 = 8;
        // AV1_VLD_PROFILE0 is the 8-bit 4:2:0 profile; the driver exposes no
        // profile for 4:4:4 and this build has no P010 path for 10-bit.
        constexpr uint32_t kAv1VldProfile0 = 0;
    } // namespace

    const char* Av1DxvaCodecName()
    {
        return "av1-profile0";
    }

    bool Av1DxvaSupported(const Av1Picture& picture, std::string& error)
    {
        const Av1SequenceHeader& seq = picture.seq;
        const Av1FrameHeader& frame = picture.frame;

        if (seq.profile != kAv1VldProfile0)
        {
            // Profile 1 is 4:4:4/8-bit and profile 2 covers 4:2:2 and 12-bit;
            // D3D11 Video defines AV1_VLD_Profile0 only, and its NV12 output is
            // 8-bit 4:2:0.
            error = "av1-dxva: seq_profile " + std::to_string(seq.profile) +
                " has no D3D11 decoder profile (Profile0 only)";
            return false;
        }
        if (seq.bitdepth != 8)
        {
            error = "av1-dxva: " + std::to_string(seq.bitdepth) +
                "-bit samples need a P010 surface, which this backend has not";
            return false;
        }
        if (seq.monochrome)
        {
            // The tile cache stores RGBA and the NV12 plumbing assumes the
            // chroma planes exist.
            error = "av1-dxva: monochrome pictures are not supported";
            return false;
        }
        if (seq.subsampling_x != 1 || seq.subsampling_y != 1)
        {
            error = "av1-dxva: " + std::to_string(seq.subsampling_x ? 4 : 0) +
                std::to_string(seq.subsampling_y ? 2 : 0) +
                "0 chroma is not NV12";
            return false;
        }
        if ((frame.width & 1u) != 0 || (frame.height & 1u) != 0)
        {
            error = "av1-dxva: NV12 output needs even coded dimensions, got " +
                std::to_string(frame.width) + "x" + std::to_string(frame.height);
            return false;
        }
        if (frame.film_grain_apply)
        {
            error = "av1-dxva: film grain is applied by the CPU decoder";
            return false;
        }
        if (picture.tiles.empty() || picture.tiles.size() > 64)
        {
            error = "av1-dxva: tile grid of " +
                std::to_string(picture.tiles.size()) + " tiles is not decodable";
            return false;
        }
        return true;
    }

    void FillAv1PicParams(const Av1Picture& picture,
        uint8_t curr_pic_texture_index, DXVA_PicParams_AV1& params)
    {
        const Av1SequenceHeader& seq = picture.seq;
        const Av1FrameHeader& frame = picture.frame;
        std::memset(&params, 0, sizeof(params));

        // width/height are the coded picture, which is what the decoder
        // reconstructs; superres (refused earlier) is the only thing that would
        // make them differ from the upscaled size.
        params.width = frame.width;
        params.height = frame.height;
        params.max_width = seq.max_width;
        params.max_height = seq.max_height;
        params.CurrPicTextureIndex = curr_pic_texture_index;
        params.superres_denom = 8;
        params.bitdepth = static_cast<UCHAR>(seq.bitdepth);
        params.seq_profile = static_cast<UCHAR>(seq.profile);

        params.tiles.cols = static_cast<UCHAR>(frame.tile_cols);
        params.tiles.rows = static_cast<UCHAR>(frame.tile_rows);
        params.tiles.context_update_id =
            static_cast<USHORT>(frame.context_update_id);
        for (uint32_t i = 0; i < frame.tile_cols && i < 64; ++i)
            params.tiles.widths[i] = static_cast<USHORT>(frame.tile_width_sb[i]);
        for (uint32_t i = 0; i < frame.tile_rows && i < 64; ++i)
            params.tiles.heights[i] = static_cast<USHORT>(frame.tile_height_sb[i]);

        // Coding tools. The sequence header owns the ones a frame cannot change;
        // the rest come from this frame's header, which for a key frame leaves
        // the inter-only tools at zero.
        params.coding.use_128x128_superblock = seq.use_128x128_superblock;
        params.coding.intra_edge_filter = seq.enable_intra_edge_filter;
        params.coding.interintra_compound = seq.enable_interintra_compound;
        params.coding.masked_compound = seq.enable_masked_compound;
        // allow_warped_motion is only coded for inter frames, so a key frame
        // leaves the driver flag clear even when the sequence enables it.
        params.coding.warped_motion = 0;
        params.coding.dual_filter = seq.enable_dual_filter;
        params.coding.jnt_comp = seq.enable_jnt_comp;
        params.coding.screen_content_tools = frame.allow_screen_content_tools;
        params.coding.integer_mv = frame.force_integer_mv;
        params.coding.cdef = seq.enable_cdef;
        params.coding.restoration = seq.enable_restoration;
        params.coding.film_grain = seq.film_grain_params_present;
        params.coding.intrabc = frame.allow_intrabc;
        params.coding.filter_intra = seq.enable_filter_intra;
        params.coding.disable_cdf_update = frame.disable_cdf_update;
        params.coding.reduced_tx_set = frame.reduced_tx_set;
        params.coding.tx_mode = frame.tx_mode;
        params.coding.enable_ref_frame_mvs = seq.enable_ref_frame_mvs;
        // A key frame that is displayed does perform the reference update
        // process (spec 7.20); only show_existing_frame with key frames takes
        // the other branch, and those never reach a backend here.
        params.coding.reference_frame_update = 1;

        params.format.frame_type = static_cast<UCHAR>(frame.frame_type);
        params.format.show_frame = frame.show_frame;
        params.format.showable_frame = frame.showable_frame;
        params.format.subsampling_x = static_cast<UCHAR>(seq.subsampling_x);
        params.format.subsampling_y = static_cast<UCHAR>(seq.subsampling_y);
        params.format.mono_chrome = seq.monochrome;

        // A still picture has no reference frames: every slot is marked free
        // (0xFF index) exactly as FFmpeg does for a key frame with no history.
        params.primary_ref_frame = static_cast<UCHAR>(frame.primary_ref_frame);
        params.order_hint = static_cast<UCHAR>(frame.order_hint);
        params.order_hint_bits = seq.enable_order_hint
            ? static_cast<UCHAR>(seq.order_hint_bits)
            : 0;
        std::memset(params.RefFrameMapTextureIndex, 0xFF,
            sizeof(params.RefFrameMapTextureIndex));
        for (DXVA_PicEntry_AV1& entry : params.frame_refs)
            entry.Index = 0xFF;

        params.loop_filter.filter_level[0] =
            static_cast<UCHAR>(frame.filter_level[0]);
        params.loop_filter.filter_level[1] =
            static_cast<UCHAR>(frame.filter_level[1]);
        params.loop_filter.filter_level_u = static_cast<UCHAR>(frame.filter_level_u);
        params.loop_filter.filter_level_v = static_cast<UCHAR>(frame.filter_level_v);
        params.loop_filter.sharpness_level =
            static_cast<UCHAR>(frame.sharpness_level);
        params.loop_filter.mode_ref_delta_enabled = frame.mode_ref_delta_enabled;
        params.loop_filter.mode_ref_delta_update = frame.mode_ref_delta_update;
        params.loop_filter.delta_lf_multi = frame.delta_lf_multi;
        params.loop_filter.delta_lf_present = frame.delta_lf_present;
        params.loop_filter.delta_lf_res = static_cast<UCHAR>(frame.delta_lf_res);
        for (int i = 0; i < 8; ++i)
            params.loop_filter.ref_deltas[i] = frame.ref_deltas[i];
        params.loop_filter.mode_deltas[0] = frame.mode_deltas[0];
        params.loop_filter.mode_deltas[1] = frame.mode_deltas[1];
        // The reference states these carry the AV1 specification's own
        // FrameRestorationType values, so the parser's numbering is copied
        // unchanged.
        for (int i = 0; i < 3; ++i)
        {
            params.loop_filter.frame_restoration_type[i] =
                static_cast<UCHAR>(frame.lr_type[i]);
            params.loop_filter.log2_restoration_unit_size[i] = frame.lr_type[0] ||
                    frame.lr_type[1] || frame.lr_type[2]
                ? static_cast<USHORT>(frame.lr_unit_size_log2[i])
                : kNoRestorationUnitLog2;
        }

        params.quantization.delta_q_present = frame.delta_q_present;
        params.quantization.delta_q_res = static_cast<UCHAR>(frame.delta_q_res);
        params.quantization.base_qindex = static_cast<UCHAR>(frame.base_q_idx);
        params.quantization.y_dc_delta_q = static_cast<CHAR>(frame.delta_q_y_dc);
        params.quantization.u_dc_delta_q = static_cast<CHAR>(frame.delta_q_u_dc);
        params.quantization.v_dc_delta_q = static_cast<CHAR>(frame.delta_q_v_dc);
        params.quantization.u_ac_delta_q = static_cast<CHAR>(frame.delta_q_u_ac);
        params.quantization.v_ac_delta_q = static_cast<CHAR>(frame.delta_q_v_ac);
        // 0xFF means "no quantiser matrix", not index 255.
        params.quantization.qm_y = frame.using_qmatrix
            ? static_cast<UCHAR>(frame.qm_y)
            : 0xFF;
        params.quantization.qm_u = frame.using_qmatrix
            ? static_cast<UCHAR>(frame.qm_u)
            : 0xFF;
        params.quantization.qm_v = frame.using_qmatrix
            ? static_cast<UCHAR>(frame.qm_v)
            : 0xFF;

        // damping stores cdef_damping_minus_3 as read, and the strength arrays
        // are already split into the 4-bit priority and 2-bit secondary members.
        params.cdef.damping = static_cast<UCHAR>(frame.cdef_damping_minus_3);
        params.cdef.bits = static_cast<UCHAR>(frame.cdef_bits);
        for (int i = 0; i < 8; ++i)
        {
            params.cdef.y_strengths[i].primary = frame.cdef_y_pri_strength[i];
            params.cdef.y_strengths[i].secondary = frame.cdef_y_sec_strength[i];
            params.cdef.uv_strengths[i].primary = frame.cdef_uv_pri_strength[i];
            params.cdef.uv_strengths[i].secondary = frame.cdef_uv_sec_strength[i];
        }

        // Key frames code no interpolation_filter, so the field stays zero.
        params.interp_filter = 0;

        params.segmentation.enabled = frame.segmentation_enabled;
        params.segmentation.update_map = frame.segmentation_update_map;
        params.segmentation.update_data = frame.segmentation_update_data;
        params.segmentation.temporal_update = frame.segmentation_temporal_update;
        for (int segment = 0; segment < 8; ++segment)
        {
            for (int feature = 0; feature < 8; ++feature)
            {
                if (frame.feature_enabled[segment][feature])
                    params.segmentation.feature_mask[segment].mask |=
                        static_cast<UCHAR>(1u << feature);
                params.segmentation.feature_data[segment][feature] =
                    frame.feature_value[segment][feature];
            }
        }

        // Film grain is refused before this point, so the sub-structure stays
        // zeroed; StatusReportFeedbackNumber is deliberately left at zero
        // because filling it breaks decoding on some drivers.
    }

    void FillAv1Tiles(const Av1Picture& picture, std::vector<DXVA_Tile_AV1>& tiles)
    {
        tiles.assign(picture.tiles.size(), DXVA_Tile_AV1{});
        for (size_t i = 0; i < picture.tiles.size(); ++i)
        {
            const Av1Tile& tile = picture.tiles[i];
            DXVA_Tile_AV1& entry = tiles[i];
            entry.DataOffset = tile.offset;
            entry.DataSize = tile.size;
            entry.row = static_cast<USHORT>(tile.row);
            entry.column = static_cast<USHORT>(tile.column);
            // No reference frame to anchor tile decoding against.
            entry.anchor_frame = 0xFF;
        }
    }

} // namespace imageloader
