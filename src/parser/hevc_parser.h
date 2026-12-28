#ifndef IMAGELOADER_HEVC_PARSER_H
#define IMAGELOADER_HEVC_PARSER_H

// HEVC (H.265) parameter-set and access-unit parsing, reduced to exactly what
// the hardware video decoder needs. The driver parses the slice payload itself;
// it only needs the picture-level parameters (DXVA_PicParams_HEVC) plus a slice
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

#include "hevc_headers.h"

// dxva.h uses the WINAPI scalar types (WORD/DWORD/BYTE) and declares its mode
// GUIDs through DEFINE_GUID, so windows.h and guiddef.h have to be in scope
// first. It carries its own layout types beyond that, so no D3D header is needed
// here.
#include <windows.h>

#include <guiddef.h>
#include <dxva.h>

namespace imageloader
{
    // One decoded picture, ready for the hardware decoder: the packed slice NAL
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
