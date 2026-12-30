// The borrow rule of the hardware tile path (design §7.2.6): a tile keeps the
// mapped read-back only when its caller reads it once AND no conformance-window
// crop is needed. That decision used to live inline in decoder_d3d12.cpp, which
// only builds with the D3D12 backend on, so nothing ever asked it the awkward
// questions. It is a plain predicate in nv12_convert.h now and this holds it
// there: same answer on both sides of the 4K line, and the crop refuses a
// borrowed tile instead of reading rows it does not own.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "nv12_convert.h"

namespace
{
    int g_failures = 0;

    void Check(bool condition, const char* what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what);
        std::fflush(stdout);
        ++g_failures;
    }

    void CheckBorrowRule()
    {
        Check(imageloader::CanBorrowReadback(true, 3840, 2160, 3840, 2160),
            "a transient 4K tile with no conformance window borrows");
        Check(imageloader::CanBorrowReadback(true, 1920, 1080, 1920, 1080),
            "the rule is not a size threshold: a 1080p tile borrows too");
        Check(imageloader::CanBorrowReadback(true, 3840, 2160, 0, 0),
            "an undeclared display size is the coded size, so nothing is cropped");
        Check(!imageloader::CanBorrowReadback(true, 3840, 2176, 3840, 2160),
            "a height conformance window refuses the borrow");
        Check(!imageloader::CanBorrowReadback(true, 3840, 2160, 3832, 2160),
            "a width conformance window refuses the borrow");
        Check(!imageloader::CanBorrowReadback(true, 3840, 2160, 4096, 2160),
            "a window wider than the picture refuses the borrow");
        Check(!imageloader::CanBorrowReadback(false, 3840, 2160, 3840, 2160),
            "a tile the caller keeps never borrows, whatever its geometry");
    }

    // A borrowed tile owns no rows: cropping it would memcpy out of an empty
    // vector. The refusal keeps that from becoming a wild read.
    void CheckCropRefusesBorrowed()
    {
        std::vector<uint8_t> readback(static_cast<size_t>(64) * 32 * 4, 0x5a);
        imageloader::DecodedTile tile;
        tile.width = 64;
        tile.height = 32;
        tile.stride = 64 * 4;
        tile.borrowed = readback.data();
        tile.pixels.clear();

        std::string error;
        Check(!imageloader::CropToDisplay(48, 24, tile, error),
            "cropping a borrowed tile is refused");
        Check(error.find("materialized") != std::string::npos,
            "the refusal says the tile has to be materialized first");
        Check(!tile.Owned() && tile.width == 64 && tile.height == 32,
            "the refused crop leaves the borrowed tile untouched");

        // The order the hardware path takes instead: materialize, then crop.
        tile.Materialize();
        Check(tile.Owned() && tile.pixels.size() == static_cast<size_t>(64) * 32 * 4,
            "materializing turns the borrowed tile into the row copy");
        std::string second;
        Check(imageloader::CropToDisplay(48, 24, tile, second),
            "the materialized tile crops");
        Check(tile.width == 48 && tile.height == 24 && tile.stride == 48 * 4,
            "the cropped tile reports the window geometry");
    }
} // namespace

int main()
{
    CheckBorrowRule();
    CheckCropRefusesBorrowed();
    if (g_failures == 0)
    {
        std::printf("nv12 borrow rule: all checks passed\n");
        return 0;
    }
    std::printf("nv12 borrow rule: %d check(s) failed\n", g_failures);
    return 1;
}
