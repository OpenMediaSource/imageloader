#ifndef IMAGELOADER_AV1_DXVA_H
#define IMAGELOADER_AV1_DXVA_H

// Turns a parsed AV1 picture into the two structures the D3D11 video decoder
// probes for: DXVA_PicParams_AV1 and the DXVA_Tile_AV1 table. This is the only
// translation unit that knows the driver's field layout; the parser next door
// stays free of dxva.h so its syntax can be unit-tested anywhere.
//
// Field mapping follows MS Learn's DXVA_PicParams_AV1 reference, which states
// that frame_restoration_type, tx_mode and the cdef strengths carry the AV1
// specification's own numbering, and FFmpeg's libavcodec/dxva2_av1.c for the
// parts the reference leaves implicit (reference_frame_update = 1,
// anchor_frame = 0xFF, qm = 0xFF when no quantiser matrix is used,
// StatusReportFeedbackNumber left at zero because filling it upsets some
// drivers).

#include <windows.h>

#include <guiddef.h>
#include <d3d11.h>
#include <dxva.h>

#include <cstdint>
#include <string>
#include <vector>

#include "av1_parser.h"

namespace imageloader
{
    // Whether this build is willing to hand the picture to an AV1_PROFILE0
    // decoder. The restrictions are the ones the NV12 surface and the profile
    // imply: 8-bit 4:2:0 key frames that are a whole tile grid and that the
    // parser could describe exactly. An empty error means "go ahead".
    bool Av1DxvaSupported(const Av1Picture& picture, std::string& error);
    // The codec label the warnings and error strings use.
    const char* Av1DxvaCodecName();

    // Fills every field DXVA_PicParams_AV1 defines. `curr_pic_texture_index` is
    // the array slice the host bound as the decoder output. The caller must have
    // passed Av1DxvaSupported first; the fill itself never fails.
    void FillAv1PicParams(const Av1Picture& picture,
        uint8_t curr_pic_texture_index, DXVA_PicParams_AV1& params);

    // One entry per tile, in tile-group order, with DataOffset relative to the
    // start of the bitstream buffer that carries `picture.tile_data`.
    void FillAv1Tiles(const Av1Picture& picture, std::vector<DXVA_Tile_AV1>& tiles);

} // namespace imageloader

#endif // IMAGELOADER_AV1_DXVA_H
