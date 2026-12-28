#include "av1_parser.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "bit_reader.h"

namespace imageloader
{
    namespace
    {
        // OBU types (spec 6.2.2), named after the ones this parser accepts.
        enum : uint32_t
        {
            kObuSequenceHeader = 1,
            kObuTemporalDelimiter = 2,
            kObuFrameHeader = 3,
            kObuTileGroup = 4,
            kObuMetadata = 5,
            kObuFrame = 6,
            kObuRedundantFrameHeader = 7,
            kObuPadding = 15,
        };

        struct ObuSpan
        {
            uint32_t type = 0;
            const uint8_t* payload = nullptr;
            size_t size = 0;
        };

        bool ReadLeb128(const uint8_t* data, size_t size, uint64_t& value,
            size_t& consumed)
        {
            value = 0;
            for (size_t i = 0; i < size && i < 8; ++i)
            {
                const uint8_t byte = data[i];
                value |= static_cast<uint64_t>(byte & 0x7f) << (7 * i);
                if ((byte & 0x80) == 0)
                {
                    consumed = i + 1;
                    return true;
                }
            }
            return false;
        }

        // Splits the access unit into OBU payloads. The header is one byte plus
        // the optional extension byte and the LEB128 size field; an OBU without a
        // size field must be the last one, which is the one shape a still picture
        // item does not use but a bare .obu file can.
        bool WalkObus(const uint8_t* data, size_t size, std::vector<ObuSpan>& out,
            std::string& error)
        {
            size_t pos = 0;
            while (pos < size)
            {
                const uint8_t header = data[pos++];
                if ((header & 0x80) != 0)
                {
                    error = "av1: obu_forbidden_bit is set";
                    return false;
                }
                ObuSpan span;
                span.type = (header >> 3) & 0x0f;
                const bool has_extension = (header & 0x04) != 0;
                const bool has_size = (header & 0x02) != 0;
                if ((header & 0x01) != 0)
                {
                    error = "av1: obu_reserved_1bit is set";
                    return false;
                }
                if (has_extension)
                {
                    if (size - pos < 1)
                    {
                        error = "av1: obu extension header is truncated";
                        return false;
                    }
                    ++pos;
                }
                size_t payload = 0;
                if (has_size)
                {
                    uint64_t length = 0;
                    size_t consumed = 0;
                    if (!ReadLeb128(data + pos, size - pos, length, consumed))
                    {
                        error = "av1: obu size field is truncated";
                        return false;
                    }
                    pos += consumed;
                    if (length > size - pos)
                    {
                        error = "av1: obu_size points past the end of the block";
                        return false;
                    }
                    payload = static_cast<size_t>(length);
                }
                else
                {
                    payload = size - pos;
                }
                span.payload = data + pos;
                span.size = payload;
                out.push_back(span);
                pos += payload;
            }
            return true;
        }

        // ceil(log2(target / sz)), the tile grid's helper (spec 6.8.14).
        int32_t TileLog2(int32_t sz, int32_t target)
        {
            int32_t k = 0;
            while ((sz << k) < target)
                ++k;
            return k;
        }

        // Truncated binary code, the distribution av1 uses for non-uniform tile
        // sizes (https://arxiv.org/abs/1708.06093). dav1d_get_uniform reads it the
        // same way; the two must agree or every later field lands off by a bit.
        uint32_t ReadUniform(BitReader& reader, uint32_t max)
        {
            int32_t bits = 0;
            while ((1u << (bits + 1)) <= max)
                ++bits;
            ++bits;
            const uint32_t cut = (1u << bits) - max;
            const uint32_t value = reader.ReadBits(bits - 1);
            if (value < cut)
                return value;
            return (value << 1) - cut + (reader.ReadFlag() ? 1u : 0u);
        }

        int32_t ReadSigned(BitReader& reader, int bits)
        {
            const uint32_t value = reader.ReadBits(bits);
            const uint32_t sign = 1u << (bits - 1);
            if ((value & sign) != 0)
                return static_cast<int32_t>(value) -
                    static_cast<int32_t>(1u << bits);
            return static_cast<int32_t>(value);
        }

        bool ParseSequenceHeader(BitReader& reader, Av1SequenceHeader& seq,
            std::string& error)
        {
            seq.profile = reader.ReadBits(3);
            if (seq.profile > 2)
            {
                error = "av1: seq_profile " + std::to_string(seq.profile) +
                    " does not exist";
                return false;
            }
            seq.still_picture = reader.ReadFlag();
            seq.reduced_still_picture_header = reader.ReadFlag();
            if (seq.reduced_still_picture_header && !seq.still_picture)
            {
                error = "av1: reduced_still_picture_header without still_picture";
                return false;
            }

            if (seq.reduced_still_picture_header)
            {
                // One operating point, no idc, no tier above level 3.9.
                reader.ReadBits(3); // seq_level_idx
                reader.ReadBits(2); // seq_level_idx minor
            }
            else
            {
                if (reader.ReadFlag())
                {
                    // Timing info drags in 32-bit tick counts, an equal-picture
                    // interval and the decoder model. A still picture never
                    // carries it, and half-reading it would desynchronise every
                    // field after it, so the header is refused instead.
                    error = "av1: sequence header carries timing info, "
                            "which a still picture does not have";
                    return false;
                }
                const bool display_model_info = reader.ReadFlag();
                const uint32_t operating_points = reader.ReadBits(5) + 1;
                for (uint32_t i = 0; i < operating_points; ++i)
                {
                    const uint32_t idc = reader.ReadBits(12);
                    if (idc != 0 && ((idc & 0xff) == 0 || (idc & 0xf00) == 0))
                    {
                        error = "av1: operating_point_idc has an empty layer";
                        return false;
                    }
                    const uint32_t major = 2 + reader.ReadBits(3);
                    reader.ReadBits(2); // minor_level
                    if (major > 3)
                        reader.ReadFlag(); // seq_tier
                    bool display_param = false;
                    if (display_model_info)
                        display_param = reader.ReadFlag();
                    if (display_param)
                        reader.ReadBits(4); // initial_display_delay_minus_1
                }
            }

            seq.width_n_bits = reader.ReadBits(4) + 1;
            seq.height_n_bits = reader.ReadBits(4) + 1;
            seq.max_width = reader.ReadBits(seq.width_n_bits) + 1;
            seq.max_height = reader.ReadBits(seq.height_n_bits) + 1;
            if (seq.max_width == 0 || seq.max_height == 0)
            {
                error = "av1: sequence header declares an empty picture";
                return false;
            }

            if (!seq.reduced_still_picture_header)
            {
                if (reader.ReadFlag())
                {
                    // Frame ids tie every frame to the reference slots that carry
                    // them; a still picture has none, and reading them would need
                    // the reference state this parser deliberately does not keep.
                    error = "av1: frame_id_numbers_present, which needs reference "
                            "state a still picture does not have";
                    return false;
                }
            }

            seq.use_128x128_superblock = reader.ReadFlag();
            seq.enable_filter_intra = reader.ReadFlag();
            seq.enable_intra_edge_filter = reader.ReadFlag();
            if (seq.reduced_still_picture_header)
            {
                seq.seq_force_screen_content_tools = 2; // adaptive
                seq.seq_force_integer_mv = 2;
            }
            else
            {
                seq.enable_interintra_compound = reader.ReadFlag();
                seq.enable_masked_compound = reader.ReadFlag();
                seq.enable_warped_motion = reader.ReadFlag();
                seq.enable_dual_filter = reader.ReadFlag();
                seq.enable_order_hint = reader.ReadFlag();
                if (seq.enable_order_hint)
                {
                    seq.enable_jnt_comp = reader.ReadFlag();
                    seq.enable_ref_frame_mvs = reader.ReadFlag();
                }
                seq.seq_force_screen_content_tools = reader.ReadFlag()
                    ? 2u
                    : reader.ReadBits(1);
                if (seq.seq_force_screen_content_tools != 0)
                {
                    seq.seq_force_integer_mv = reader.ReadFlag()
                        ? 2u
                        : reader.ReadBits(1);
                }
                else
                {
                    seq.seq_force_integer_mv = 2;
                }
                if (seq.enable_order_hint)
                    seq.order_hint_bits = reader.ReadBits(3) + 1;
            }
            seq.enable_superres = reader.ReadFlag();
            seq.enable_cdef = reader.ReadFlag();
            seq.enable_restoration = reader.ReadFlag();

            uint32_t high_bitdepth = reader.ReadFlag() ? 1u : 0u;
            if (seq.profile == 2 && high_bitdepth != 0)
                high_bitdepth += reader.ReadFlag() ? 1u : 0u;
            seq.bitdepth = high_bitdepth == 0 ? 8u : (high_bitdepth == 2 ? 12u : 10u);
            if (seq.profile != 1)
                seq.monochrome = reader.ReadFlag();
            seq.color_description_present = reader.ReadFlag();
            if (seq.color_description_present)
            {
                seq.color_primaries = reader.ReadBits(8);
                seq.transfer_characteristics = reader.ReadBits(8);
                seq.matrix_coefficients = reader.ReadBits(8);
            }
            if (seq.monochrome)
            {
                seq.color_range = reader.ReadFlag() ? 1u : 0u;
                seq.subsampling_x = 1;
                seq.subsampling_y = 1;
            }
            else if (seq.color_primaries == 1 &&
                seq.transfer_characteristics == 13 && seq.matrix_coefficients == 0)
            {
                // RGB with the identity matrix: 4:4:4 full range, and no
                // color_range bit is coded at all.
                seq.subsampling_x = 0;
                seq.subsampling_y = 0;
                seq.color_range = 1;
                if (seq.profile == 0)
                {
                    error = "av1: identity matrix in profile 0, which is 4:2:0 only";
                    return false;
                }
            }
            else
            {
                seq.color_range = reader.ReadFlag() ? 1u : 0u;
                if (seq.profile == 0)
                {
                    seq.subsampling_x = 1;
                    seq.subsampling_y = 1;
                }
                else if (seq.profile == 1)
                {
                    seq.subsampling_x = 0;
                    seq.subsampling_y = 0;
                }
                else if (high_bitdepth == 2)
                {
                    seq.subsampling_x = reader.ReadFlag() ? 1u : 0u;
                    seq.subsampling_y = seq.subsampling_x != 0
                        ? (reader.ReadFlag() ? 1u : 0u)
                        : 0u;
                }
                else
                {
                    seq.subsampling_x = 1;
                    seq.subsampling_y = 1;
                }
                if (seq.subsampling_x != 0 && seq.subsampling_y != 0)
                    reader.ReadBits(2); // chroma_sample_position
            }
            if (!seq.monochrome)
                seq.separate_uv_delta_q = reader.ReadFlag();
            seq.film_grain_params_present = reader.ReadFlag();

            if (!reader.Valid())
            {
                error = "av1: sequence header is truncated";
                return false;
            }
            return true;
        }

        // Checks the one trailing bit every OBU body ends with (spec 5.3). The
        // rest of the byte must be zero; tolerating garbage here would hide a
        // header that was parsed off by more than a few bits.
        bool CheckTrailingBits(BitReader& reader)
        {
            if (!reader.ReadFlag())
                return false;
            while (!reader.ByteAligned())
            {
                if (reader.ReadFlag())
                    return false;
            }
            return reader.Valid();
        }

        void SetDefaultLoopFilterDeltas(Av1FrameHeader& frame)
        {
            // Spec 7.8: the deltas a frame starts from when it does not inherit
            // them from a primary reference frame.
            const int8_t ref[8] = {1, 0, 0, 0, -1, 0, -1, -1};
            for (int i = 0; i < 8; ++i)
                frame.ref_deltas[i] = ref[i];
            frame.mode_deltas[0] = 0;
            frame.mode_deltas[1] = 0;
        }

        bool ParseTiling(BitReader& reader, const Av1SequenceHeader& seq,
            Av1FrameHeader& frame, std::string& error)
        {
            const bool uniform = reader.ReadFlag();
            const int32_t sbsz_min1 = (64 << (seq.use_128x128_superblock ? 1 : 0)) - 1;
            const int32_t sbsz_log2 = 6 + (seq.use_128x128_superblock ? 1 : 0);
            const int32_t sbw = (static_cast<int32_t>(frame.width) + sbsz_min1) >> sbsz_log2;
            const int32_t sbh = (static_cast<int32_t>(frame.height) + sbsz_min1) >> sbsz_log2;
            const int32_t max_tile_width_sb = 4096 >> sbsz_log2;
            const int32_t max_tile_area_sb = (4096 * 2304) >> (2 * sbsz_log2);
            const int32_t min_log2_cols = TileLog2(max_tile_width_sb, sbw);
            const int32_t max_log2_cols = TileLog2(1, std::min<int32_t>(sbw, 64));
            const int32_t max_log2_rows = TileLog2(1, std::min<int32_t>(sbh, 64));
            const int32_t min_log2_tiles = std::max(
                TileLog2(max_tile_area_sb, sbw * sbh), min_log2_cols);

            int32_t col_start[65] = {};
            int32_t row_start[65] = {};
            int32_t cols = 0;
            int32_t rows = 0;
            int32_t log2_cols = 0;
            int32_t log2_rows = 0;

            if (uniform)
            {
                log2_cols = min_log2_cols;
                while (log2_cols < max_log2_cols && reader.ReadFlag())
                    ++log2_cols;
                const int32_t tile_w = 1 + ((sbw - 1) >> log2_cols);
                for (int32_t sbx = 0; sbx < sbw; sbx += tile_w, ++cols)
                    col_start[cols] = sbx;
                const int32_t min_log2_rows =
                    std::max(min_log2_tiles - log2_cols, 0);
                log2_rows = min_log2_rows;
                while (log2_rows < max_log2_rows && reader.ReadFlag())
                    ++log2_rows;
                const int32_t tile_h = 1 + ((sbh - 1) >> log2_rows);
                for (int32_t sby = 0; sby < sbh; sby += tile_h, ++rows)
                    row_start[rows] = sby;
            }
            else
            {
                // Explicit tile sizes. Even a 2x2 grid of a large still is common,
                // and every size costs one truncated-binary value.
                int32_t widest_tile = 0;
                int32_t area_sb = sbw * sbh;
                for (int32_t sbx = 0; sbx < sbw && cols < 64; ++cols)
                {
                    const int32_t tile_width_sb =
                        std::min(sbw - sbx, max_tile_width_sb);
                    const int32_t tile_w = tile_width_sb > 1
                        ? 1 + static_cast<int32_t>(ReadUniform(reader,
                            static_cast<uint32_t>(tile_width_sb)))
                        : 1;
                    col_start[cols] = sbx;
                    sbx += tile_w;
                    widest_tile = std::max(widest_tile, tile_w);
                }
                log2_cols = TileLog2(1, cols);
                if (min_log2_tiles != 0)
                    area_sb >>= min_log2_tiles + 1;
                const int32_t max_tile_height_sb =
                    std::max(area_sb / std::max(widest_tile, 1), 1);
                for (int32_t sby = 0; sby < sbh && rows < 64; ++rows)
                {
                    const int32_t tile_height_sb =
                        std::min(sbh - sby, max_tile_height_sb);
                    const int32_t tile_h = tile_height_sb > 1
                        ? 1 + static_cast<int32_t>(ReadUniform(reader,
                            static_cast<uint32_t>(tile_height_sb)))
                        : 1;
                    row_start[rows] = sby;
                    sby += tile_h;
                }
                log2_rows = TileLog2(1, rows);
            }
            if (!reader.Valid() || cols == 0 || rows == 0)
            {
                error = "av1: tiling is truncated";
                return false;
            }
            // DXVA_PicParams_AV1 carries 64 column and 64 row slots, and a still
            // picture is one frame: more tiles than that is refused rather than
            // silently truncated.
            if (cols > 64 || rows > 64 || cols * rows > 64)
            {
                error = "av1: " + std::to_string(cols) + "x" +
                    std::to_string(rows) + " tiles exceeds the 64-tile DXVA limit";
                return false;
            }

            col_start[cols] = sbw;
            row_start[rows] = sbh;
            frame.tile_cols = static_cast<uint32_t>(cols);
            frame.tile_rows = static_cast<uint32_t>(rows);
            for (int32_t i = 0; i < cols; ++i)
                frame.tile_width_sb[i] =
                    static_cast<uint32_t>(col_start[i + 1] - col_start[i]);
            for (int32_t i = 0; i < rows; ++i)
                frame.tile_height_sb[i] =
                    static_cast<uint32_t>(row_start[i + 1] - row_start[i]);

            frame.tile_size_bytes = 1;
            if (log2_cols != 0 || log2_rows != 0)
            {
                frame.context_update_id = reader.ReadBits(log2_cols + log2_rows);
                if (frame.context_update_id >=
                    static_cast<uint32_t>(cols * rows))
                {
                    error = "av1: context_update_tile_id is outside the tile grid";
                    return false;
                }
                frame.tile_size_bytes = reader.ReadBits(2) + 1;
            }
            return true;
        }

        bool ParseQuantization(BitReader& reader, const Av1SequenceHeader& seq,
            Av1FrameHeader& frame)
        {
            frame.base_q_idx = reader.ReadBits(8);
            if (reader.ReadFlag())
                frame.delta_q_y_dc = ReadSigned(reader, 7);
            if (!seq.monochrome)
            {
                const bool diff_uv_delta = seq.separate_uv_delta_q
                    ? reader.ReadFlag()
                    : false;
                if (reader.ReadFlag())
                    frame.delta_q_u_dc = ReadSigned(reader, 7);
                if (reader.ReadFlag())
                    frame.delta_q_u_ac = ReadSigned(reader, 7);
                if (diff_uv_delta)
                {
                    if (reader.ReadFlag())
                        frame.delta_q_v_dc = ReadSigned(reader, 7);
                    if (reader.ReadFlag())
                        frame.delta_q_v_ac = ReadSigned(reader, 7);
                }
                else
                {
                    frame.delta_q_v_dc = frame.delta_q_u_dc;
                    frame.delta_q_v_ac = frame.delta_q_u_ac;
                }
            }
            frame.using_qmatrix = reader.ReadFlag();
            if (frame.using_qmatrix)
            {
                frame.qm_y = reader.ReadBits(4);
                frame.qm_u = reader.ReadBits(4);
                frame.qm_v = seq.separate_uv_delta_q
                    ? reader.ReadBits(4)
                    : frame.qm_u;
            }
            return reader.Valid();
        }

        void ParseSegmentation(BitReader& reader, Av1FrameHeader& frame)
        {
            frame.segmentation_enabled = reader.ReadFlag();
            if (!frame.segmentation_enabled)
                return;
            // primary_ref_frame is NONE for a key frame, so both updates are
            // implied by the spec and no bits are coded for them.
            frame.segmentation_update_map = true;
            frame.segmentation_update_data = true;
            frame.segmentation_temporal_update = false;
            for (int segment = 0; segment < 8; ++segment)
            {
                if (reader.ReadFlag())
                {
                    frame.feature_enabled[segment][0] = true;
                    frame.feature_value[segment][0] =
                        static_cast<int16_t>(ReadSigned(reader, 9));
                }
                for (int feature = 1; feature <= 4; ++feature)
                {
                    if (reader.ReadFlag())
                    {
                        frame.feature_enabled[segment][feature] = true;
                        frame.feature_value[segment][feature] =
                            static_cast<int16_t>(ReadSigned(reader, 7));
                    }
                }
                if (reader.ReadFlag())
                {
                    frame.feature_enabled[segment][5] = true;
                    frame.feature_value[segment][5] =
                        static_cast<int16_t>(reader.ReadBits(3));
                }
                if (reader.ReadFlag())
                    frame.feature_enabled[segment][6] = true;
                if (reader.ReadFlag())
                    frame.feature_enabled[segment][7] = true;
            }
        }

        bool ParseLoopFilter(BitReader& reader, const Av1SequenceHeader& seq,
            Av1FrameHeader& frame)
        {
            if (frame.all_lossless || frame.allow_intrabc)
            {
                frame.mode_ref_delta_enabled = true;
                frame.mode_ref_delta_update = true;
                SetDefaultLoopFilterDeltas(frame);
                return true;
            }
            frame.filter_level[0] = reader.ReadBits(6);
            frame.filter_level[1] = reader.ReadBits(6);
            if (!seq.monochrome &&
                (frame.filter_level[0] != 0 || frame.filter_level[1] != 0))
            {
                frame.filter_level_u = reader.ReadBits(6);
                frame.filter_level_v = reader.ReadBits(6);
            }
            frame.sharpness_level = reader.ReadBits(3);
            SetDefaultLoopFilterDeltas(frame);
            frame.mode_ref_delta_enabled = reader.ReadFlag();
            if (frame.mode_ref_delta_enabled)
            {
                frame.mode_ref_delta_update = reader.ReadFlag();
                if (frame.mode_ref_delta_update)
                {
                    for (int i = 0; i < 8; ++i)
                    {
                        if (reader.ReadFlag())
                            frame.ref_deltas[i] =
                                static_cast<int8_t>(ReadSigned(reader, 7));
                    }
                    for (int i = 0; i < 2; ++i)
                    {
                        if (reader.ReadFlag())
                            frame.mode_deltas[i] =
                                static_cast<int8_t>(ReadSigned(reader, 7));
                    }
                }
            }
            return reader.Valid();
        }

        void ParseCdef(BitReader& reader, const Av1SequenceHeader& seq,
            Av1FrameHeader& frame)
        {
            if (frame.all_lossless || !seq.enable_cdef || frame.allow_intrabc)
                return;
            frame.cdef_damping_minus_3 = reader.ReadBits(2);
            frame.cdef_bits = reader.ReadBits(2);
            const uint32_t strengths = 1u << frame.cdef_bits;
            for (uint32_t i = 0; i < strengths; ++i)
            {
                // The bitstream codes priority and secondary strength as one
                // 6-bit field; DXVA splits them into a 4-bit and a 2-bit member.
                const uint32_t y = reader.ReadBits(6);
                frame.cdef_y_pri_strength[i] = static_cast<uint8_t>(y >> 2);
                frame.cdef_y_sec_strength[i] = static_cast<uint8_t>(y & 3u);
                if (!seq.monochrome)
                {
                    const uint32_t uv = reader.ReadBits(6);
                    frame.cdef_uv_pri_strength[i] = static_cast<uint8_t>(uv >> 2);
                    frame.cdef_uv_sec_strength[i] = static_cast<uint8_t>(uv & 3u);
                }
            }
        }

        void ParseRestoration(BitReader& reader, const Av1SequenceHeader& seq,
            Av1FrameHeader& frame)
        {
            frame.lr_unit_size_log2[0] = 8;
            frame.lr_unit_size_log2[1] = 8;
            frame.lr_unit_size_log2[2] = 8;
            if (frame.all_lossless || !seq.enable_restoration || frame.allow_intrabc)
                return;
            frame.lr_type[0] = reader.ReadBits(2);
            if (!seq.monochrome)
            {
                frame.lr_type[1] = reader.ReadBits(2);
                frame.lr_type[2] = reader.ReadBits(2);
            }
            if (frame.lr_type[0] == 0 && frame.lr_type[1] == 0 &&
                frame.lr_type[2] == 0)
                return;
            uint32_t unit = 6 + (seq.use_128x128_superblock ? 1u : 0u);
            if (reader.ReadFlag())
            {
                ++unit;
                if (!seq.use_128x128_superblock)
                    unit += reader.ReadFlag() ? 1u : 0u;
            }
            frame.lr_unit_size_log2[0] = unit;
            frame.lr_unit_size_log2[1] = unit;
            frame.lr_unit_size_log2[2] = unit;
            if ((frame.lr_type[1] != 0 || frame.lr_type[2] != 0) &&
                seq.subsampling_x != 0 && seq.subsampling_y != 0 &&
                reader.ReadFlag() && unit > 0)
            {
                frame.lr_unit_size_log2[1] = unit - 1;
                frame.lr_unit_size_log2[2] = unit - 1;
            }
        }

        bool ParseFrameHeader(BitReader& reader, const Av1SequenceHeader& seq,
            Av1FrameHeader& frame, std::string& error)
        {
            if (!seq.reduced_still_picture_header && reader.ReadFlag())
            {
                // show_existing_frame only re-displays a reference slot; a still
                // picture has none, so nothing can be decoded from it here.
                error = "av1: show_existing_frame, a picture with no data of its own";
                return false;
            }
            if (seq.reduced_still_picture_header)
            {
                frame.frame_type = kAv1FrameKey;
                frame.show_frame = true;
            }
            else
            {
                frame.frame_type = reader.ReadBits(2);
                frame.show_frame = reader.ReadFlag();
            }
            if (frame.frame_type != kAv1FrameKey)
            {
                error = "av1: frame_type " + std::to_string(frame.frame_type) +
                    " is not a key frame, which needs reference frames";
                return false;
            }
            if (!frame.show_frame)
            {
                // A key frame that is not displayed cannot be the picture of a
                // still image item, and decoding it would only fill reference
                // slots this parser does not model.
                error = "av1: key frame with show_frame=0";
                return false;
            }
            frame.showable_frame = false;
            frame.error_resilient_mode = true; // key frame and displayed

            frame.disable_cdf_update = reader.ReadFlag();
            if (seq.seq_force_screen_content_tools == 2)
                frame.allow_screen_content_tools = reader.ReadFlag();
            else
                frame.allow_screen_content_tools =
                    seq.seq_force_screen_content_tools != 0;
            if (frame.allow_screen_content_tools)
            {
                if (seq.seq_force_integer_mv == 2)
                    frame.force_integer_mv = reader.ReadFlag();
                else
                    frame.force_integer_mv = seq.seq_force_integer_mv != 0;
            }
            frame.force_integer_mv = true; // key and intra frames always use it
            if (!seq.reduced_still_picture_header)
                frame.frame_size_override = reader.ReadFlag();
            if (seq.enable_order_hint)
                frame.order_hint = reader.ReadBits(seq.order_hint_bits);
            frame.primary_ref_frame = kAv1PrimaryRefNone;
            frame.refresh_frame_flags = 0xff; // key frame that is displayed

            if (frame.frame_size_override)
            {
                frame.width = reader.ReadBits(seq.width_n_bits) + 1;
                frame.height = reader.ReadBits(seq.height_n_bits) + 1;
            }
            else
            {
                frame.width = seq.max_width;
                frame.height = seq.max_height;
            }
            if (seq.enable_superres && reader.ReadFlag())
            {
                // Superres re-scales the coded picture, and the driver's NV12
                // surface would have to be built at the upscaled size with a
                // denominator the sampler then has to honour; not modelled yet.
                error = "av1: use_superres, which this backend does not rescale";
                return false;
            }
            frame.have_render_size = reader.ReadFlag();
            if (frame.have_render_size)
            {
                frame.render_width = reader.ReadBits(16) + 1;
                frame.render_height = reader.ReadBits(16) + 1;
            }
            else
            {
                frame.render_width = frame.width;
                frame.render_height = frame.height;
            }
            if (frame.allow_screen_content_tools)
                frame.allow_intrabc = reader.ReadFlag();

            if (!seq.reduced_still_picture_header && !frame.disable_cdf_update)
                frame.refresh_context = !reader.ReadFlag();

            if (!ParseTiling(reader, seq, frame, error))
                return false;

            if (!ParseQuantization(reader, seq, frame))
            {
                error = "av1: quantisation parameters are truncated";
                return false;
            }
            ParseSegmentation(reader, frame);
            if (!reader.Valid())
            {
                error = "av1: segmentation parameters are truncated";
                return false;
            }

            if (frame.base_q_idx != 0)
            {
                frame.delta_q_present = reader.ReadFlag();
                if (frame.delta_q_present)
                {
                    frame.delta_q_res = reader.ReadBits(2);
                    if (!frame.allow_intrabc)
                    {
                        frame.delta_lf_present = reader.ReadFlag();
                        if (frame.delta_lf_present)
                        {
                            frame.delta_lf_res = reader.ReadBits(2);
                            frame.delta_lf_multi = reader.ReadFlag();
                        }
                    }
                }
            }

            // Spec 7.8: a frame is lossless when every segment quantises to zero
            // and no quantiser delta is coded; the filter, cdef, restoration and
            // tx_mode fields are then absent altogether.
            const bool delta_lossless = frame.delta_q_y_dc == 0 &&
                frame.delta_q_u_dc == 0 && frame.delta_q_u_ac == 0 &&
                frame.delta_q_v_dc == 0 && frame.delta_q_v_ac == 0;
            frame.all_lossless = true;
            for (int segment = 0; segment < 8; ++segment)
            {
                int64_t qindex = frame.base_q_idx;
                if (frame.segmentation_enabled && frame.feature_enabled[segment][0])
                    qindex += frame.feature_value[segment][0];
                qindex = std::min<int64_t>(255, std::max<int64_t>(0, qindex));
                if (qindex != 0 || !delta_lossless)
                    frame.all_lossless = false;
            }

            if (!ParseLoopFilter(reader, seq, frame))
            {
                error = "av1: loop filter parameters are truncated";
                return false;
            }
            ParseCdef(reader, seq, frame);
            ParseRestoration(reader, seq, frame);
            if (!frame.all_lossless)
                frame.tx_mode = reader.ReadFlag() ? kAv1TxSelect : kAv1TxLargest;
            frame.reduced_tx_set = reader.ReadFlag();

            if (seq.film_grain_params_present &&
                (frame.show_frame || frame.showable_frame))
            {
                if (reader.ReadFlag())
                {
                    // Applying film grain changes the displayed samples, and the
                    // driver does it only when handed the whole grain parameter
                    // set; a still picture that carries it stays on the CPU
                    // decoder (dav1d applies grain itself).
                    error = "av1: film grain parameters present";
                    return false;
                }
            }
            if (!reader.Valid())
            {
                error = "av1: frame header is truncated";
                return false;
            }
            return true;
        }

        // Reads a tile group: the tile start/end flags, then the byte sizes and
        // byte ranges of the tiles. `data` starts at the tile group body, i.e.
        // after the frame header (for a frame OBU) or at the OBU payload.
        bool ParseTileGroup(const uint8_t* data, size_t size,
            const Av1FrameHeader& frame, Av1Picture& out, std::string& error)
        {
            const uint32_t num_tiles = frame.tile_cols * frame.tile_rows;
            if (num_tiles == 0 || num_tiles > 64)
            {
                error = "av1: tile grid is empty";
                return false;
            }
            BitReader reader(data, size);
            uint32_t tg_start = 0;
            uint32_t tg_end = num_tiles - 1;
            if (num_tiles > 1 && reader.ReadFlag())
            {
                const int bits = static_cast<int>(frame.tile_size_bytes) * 8;
                tg_start = reader.ReadBits(bits);
                tg_end = reader.ReadBits(bits);
            }
            reader.AlignToByte();
            if (!reader.Valid())
            {
                error = "av1: tile group header is truncated";
                return false;
            }
            if (tg_start != 0 || tg_end != num_tiles - 1)
            {
                // Partial and repeated tile groups exist for streaming; a still
                // picture item either carries every tile or none.
                error = "av1: tile group covers " + std::to_string(tg_start) +
                    ".." + std::to_string(tg_end) + " of " +
                    std::to_string(num_tiles) + " tiles";
                return false;
            }

            size_t pos = reader.BytePosition();
            out.tiles.clear();
            out.tile_data.clear();
            for (uint32_t tile = tg_start; tile <= tg_end; ++tile)
            {
                uint32_t tile_size = 0;
                if (tile < tg_end)
                {
                    if (pos + frame.tile_size_bytes > size)
                    {
                        error = "av1: tile size field runs past the tile group";
                        return false;
                    }
                    uint32_t value = 0;
                    for (uint32_t i = 0; i < frame.tile_size_bytes; ++i)
                        value = (value << 8) | data[pos + i];
                    pos += frame.tile_size_bytes;
                    tile_size = value + 1;
                }
                else
                {
                    tile_size = static_cast<uint32_t>(size - pos);
                }
                if (size - pos < tile_size)
                {
                    error = "av1: tile payload runs past the tile group";
                    return false;
                }
                Av1Tile entry;
                entry.offset = static_cast<uint32_t>(out.tile_data.size());
                entry.size = tile_size;
                entry.row = tile / frame.tile_cols;
                entry.column = tile % frame.tile_cols;
                out.tile_data.insert(out.tile_data.end(), data + pos,
                    data + pos + tile_size);
                out.tiles.push_back(entry);
                pos += tile_size;
            }
            return true;
        }
    } // namespace

    bool ParseAv1AccessUnit(const uint8_t* data, size_t size, Av1Picture& out,
        std::string& error)
    {
        if (data == nullptr || size == 0)
        {
            error = "av1: empty block";
            return false;
        }
        std::vector<ObuSpan> obus;
        if (!WalkObus(data, size, obus, error))
            return false;

        bool have_sequence = false;
        bool have_frame_header = false;
        bool have_tile_data = false;
        for (const ObuSpan& obu : obus)
        {
            switch (obu.type)
            {
            case kObuTemporalDelimiter:
            case kObuPadding:
            case kObuMetadata:
                // Nothing in these changes the picture the driver decodes.
                break;
            case kObuSequenceHeader:
            {
                if (have_sequence)
                {
                    error = "av1: more than one sequence header in one block";
                    return false;
                }
                BitReader reader(obu.payload, obu.size);
                if (!ParseSequenceHeader(reader, out.seq, error))
                    return false;
                if (!CheckTrailingBits(reader))
                {
                    error = "av1: sequence header trailing bits are malformed";
                    return false;
                }
                have_sequence = true;
                break;
            }
            case kObuRedundantFrameHeader:
                // A duplicate of the frame header already parsed; the spec only
                // allows it to repeat identical content, so it carries nothing.
                if (!have_frame_header)
                {
                    error = "av1: redundant frame header before the frame header";
                    return false;
                }
                break;
            case kObuFrameHeader:
            case kObuFrame:
            {
                if (!have_sequence)
                {
                    error = "av1: frame before the sequence header";
                    return false;
                }
                if (have_frame_header)
                {
                    error = "av1: more than one frame in one block";
                    return false;
                }
                BitReader reader(obu.payload, obu.size);
                if (!ParseFrameHeader(reader, out.seq, out.frame, error))
                    return false;
                if (obu.type == kObuFrameHeader)
                {
                    if (!CheckTrailingBits(reader))
                    {
                        error = "av1: frame header trailing bits are malformed";
                        return false;
                    }
                    have_frame_header = true;
                    break;
                }
                // A frame OBU carries header and tile group together, with a byte
                // alignment between them (spec 5.10).
                reader.AlignToByte();
                if (!reader.Valid())
                {
                    error = "av1: frame OBU ends inside the frame header";
                    return false;
                }
                const size_t offset = reader.BytePosition();
                if (!ParseTileGroup(obu.payload + offset, obu.size - offset,
                        out.frame, out, error))
                    return false;
                have_frame_header = true;
                have_tile_data = true;
                break;
            }
            case kObuTileGroup:
            {
                if (!have_sequence || !have_frame_header)
                {
                    error = "av1: tile group before the frame header";
                    return false;
                }
                if (have_tile_data)
                {
                    error = "av1: more than one tile group in one block";
                    return false;
                }
                if (!ParseTileGroup(obu.payload, obu.size, out.frame, out, error))
                    return false;
                have_tile_data = true;
                break;
            }
            default:
                error = "av1: obu type " + std::to_string(obu.type) +
                    " is not part of a still picture";
                return false;
            }
        }
        if (!have_sequence)
        {
            error = "av1: block has no sequence header";
            return false;
        }
        if (!have_tile_data)
        {
            error = "av1: block has no tile group";
            return false;
        }
        if (out.tiles.empty() || out.tile_data.empty())
        {
            error = "av1: tile group is empty";
            return false;
        }
        return true;
    }

} // namespace imageloader
