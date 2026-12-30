#ifndef IMAGELOADER_NV12_CONVERT_H
#define IMAGELOADER_NV12_CONVERT_H

// NV12 handling shared by the hardware decode backends. No D3D header appears
// here on purpose: the matrix, the "did the driver actually write anything"
// check and the conformance-window crop are plain CPU work on bytes a driver
// handed back, and keeping them independent of the graphics API means one
// implementation instead of one per backend.

#include <cstdint>
#include <string>
#include <vector>

#include "decoder_backend.h"

namespace imageloader
{
    // BT.709 limited range, 8-bit NV12 to RGBA8. Hardware decoders return NV12
    // in the video's own matrix; stills are tagged BT.709 by every encoder that
    // matters, and the tile cache stores RGBA, so the choice is made once here
    // rather than deferred to the sampler.
    //
    // The arithmetic is an exact integer restatement of the software HEVC path
    // (LimitedUnit -> BT.709 matrix -> ToSixteen -> top byte), including nearest
    // chroma at (x >> 1, y >> 1): a hardware and a software decode of one still
    // must land on the same bytes, and both `decode_test` (on the shared YUV
    // fixture) and `nv12_test` (against a literal copy of those three steps)
    // assert exactly that. Do not swap in an approximation such as the BT.601
    // table; it keeps luma right and pulls saturated colours off (design §7.2.5).
    void ConvertNv12ToRgba(const uint8_t* plane_y, uint32_t stride_y,
        const uint8_t* plane_uv, uint32_t stride_uv, uint32_t width,
        uint32_t height, std::vector<uint8_t>& rgba);

    // The Q32 integers ConvertNv12ToRgba is built from, handed out so the GPU
    // pass can upload the very same numbers instead of rebuilding its own copy of
    // the rounding. Two paths that must agree byte for byte cannot each own the
    // table; order is luma, redFromCr, greenFromCb, greenFromCr, blueFromCb
    // (design §7.2.6).
    void CopyNv12Q32Tables(int64_t out[5][256]);

    // True when the luma plane is entirely zero. A driver that reports success
    // and writes nothing leaves the surface cleared, which decodes to full
    // black: the block is served, but the caller deserves a warning instead of
    // silently wrong pixels (design §7.2.2).
    bool IsBlackLumaPlane(const uint8_t* plane_y, uint32_t stride_y,
        uint32_t width, uint32_t height);

    // Crop a decoded NV12-derived RGBA tile down to the picture size the
    // container declared. HEVC conformance windows and AV1 render sizes are
    // codec padding, not image content, so they are removed here instead of
    // being pushed to the sampler.
    //
    // A borrowed tile is refused: cropping reads `pixels`, which a borrowed tile
    // does not own, so CanBorrowReadback has to have answered false before a crop
    // is ever asked for (design §7.2.6).
    bool CropToDisplay(uint32_t display_width, uint32_t display_height,
        DecodedTile& out, std::string& error);

    // Whether a transient tile may keep the mapped read-back instead of copying
    // it into owned pixels. The two reasons to refuse are the caller's: only a
    // tile read once may borrow, and a conformance-window crop needs owned rows
    // first. A display size of 0 means the container declared none, which is the
    // coded size and therefore no crop. Hardware-free on purpose: this decides
    // whether 33 MB is copied per tile, and the answer must be testable without a
    // device (design §7.2.6).
    bool CanBorrowReadback(bool transient, uint32_t coded_width,
        uint32_t coded_height, uint32_t display_width, uint32_t display_height);

} // namespace imageloader

#endif // IMAGELOADER_NV12_CONVERT_H
