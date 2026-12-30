// DecodedTile's two storage modes (design §7.2.6). A hardware tile either owns
// its pixels or borrows the mapped read-back rows for as long as a lease lives;
// Bytes(), Data(), Materialize() and ClearMeta() have to stay correct for both,
// because every downstream copy size is taken from Bytes() rather than from the
// geometry. This runs on plain memory, so it holds in a build without a device.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "image_types.h"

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

    // Rows are padded to the row pitch a driver reports, so the padding is part of
    // the block: a copy that honors the width instead of the stride drops it.
    constexpr uint32_t kWidth = 64;
    constexpr uint32_t kHeight = 32;
    constexpr uint32_t kStride = kWidth * 4 + 256;

    std::vector<uint8_t> MakeRows()
    {
        std::vector<uint8_t> rows(
            static_cast<size_t>(kStride) * kHeight, 0);
        for (uint32_t y = 0; y < kHeight; ++y)
        {
            uint8_t* row = rows.data() + static_cast<size_t>(y) * kStride;
            for (uint32_t x = 0; x < kStride; ++x)
                row[x] = static_cast<uint8_t>((y * 7 + x) & 0xff);
        }
        return rows;
    }

    void CheckOwnedTile()
    {
        imageloader::DecodedTile tile;
        tile.width = kWidth;
        tile.height = kHeight;
        tile.stride = kWidth * 4;
        tile.format = 1;
        tile.pixels.assign(static_cast<size_t>(kWidth) * kHeight * 4, 0x11);

        Check(tile.Owned(), "a tile without a borrowed pointer is owned");
        Check(tile.Data() == tile.pixels.data(), "an owned tile reads its own pixels");
        Check(tile.Bytes() == tile.pixels.size(),
            "an owned tile's bytes are its pixel vector");

        const uint8_t* before = tile.pixels.data();
        const size_t size_before = tile.pixels.size();
        tile.Materialize();
        Check(tile.pixels.data() == before && tile.pixels.size() == size_before,
            "materializing an owned tile copies nothing");
        Check(tile.pixels[0] == 0x11, "materializing an owned tile keeps its pixels");
    }

    void CheckBorrowedTile()
    {
        const std::vector<uint8_t> rows = MakeRows();
        auto lease = std::make_shared<int>(0);

        imageloader::DecodedTile tile;
        tile.width = kWidth;
        tile.height = kHeight;
        tile.stride = kStride;
        tile.borrowed = rows.data();
        tile.keep_alive = lease;

        Check(!tile.Owned(), "a tile pointing at a read-back is not owned");
        Check(tile.Data() == rows.data(), "a borrowed tile reads the read-back");
        Check(tile.pixels.empty(), "a borrowed tile holds no owned pixels");
        Check(tile.Bytes() == static_cast<uint64_t>(kStride) * kHeight,
            "a borrowed tile's bytes are stride times height, padding included");
        Check(lease.use_count() == 2,
            "the tile holds the read-back lease while it borrows");

        tile.Materialize();
        Check(tile.Owned() && tile.borrowed == nullptr,
            "materializing clears the borrow");
        Check(tile.keep_alive == nullptr && lease.use_count() == 1,
            "materializing drops the read-back lease");
        Check(tile.pixels.size() == static_cast<size_t>(kStride) * kHeight,
            "the row copy keeps the padded size");
        Check(std::memcmp(tile.pixels.data(), rows.data(), tile.pixels.size()) == 0,
            "the row copy reproduces every byte, padding rows included");
        Check(tile.Bytes() == static_cast<uint64_t>(kStride) * kHeight,
            "the byte count survives the materialize");
        Check(tile.stride == kStride && tile.width == kWidth && tile.height == kHeight,
            "the geometry survives the materialize");
    }

    void CheckClearMetaReleasesLease()
    {
        const std::vector<uint8_t> rows = MakeRows();
        auto lease = std::make_shared<int>(0);

        imageloader::DecodedTile tile;
        tile.width = kWidth;
        tile.height = kHeight;
        tile.stride = kStride;
        tile.pixels.reserve(static_cast<size_t>(kWidth) * kHeight * 4);
        tile.borrowed = rows.data();
        tile.keep_alive = lease;
        const size_t capacity_before = tile.pixels.capacity();

        tile.ClearMeta();
        Check(tile.borrowed == nullptr && tile.keep_alive == nullptr,
            "clearing the metadata drops the borrow");
        Check(lease.use_count() == 1,
            "clearing the metadata returns the read-back");
        Check(tile.width == 0 && tile.height == 0 && tile.stride == 0,
            "clearing the metadata resets the geometry");
        Check(tile.pixels.capacity() == capacity_before,
            "clearing the metadata keeps the recycled buffer");
        Check(tile.Bytes() == 0, "a cleared tile reports no bytes");
    }

    void CheckDestructionReleasesLease()
    {
        const std::vector<uint8_t> rows = MakeRows();
        auto lease = std::make_shared<int>(0);
        {
            imageloader::DecodedTile tile;
            tile.stride = kStride;
            tile.height = kHeight;
            tile.borrowed = rows.data();
            tile.keep_alive = lease;
            Check(lease.use_count() == 2, "a live borrowed tile holds the lease");
        }
        Check(lease.use_count() == 1,
            "a dropped borrowed tile releases the lease");
    }
} // namespace

int main()
{
    CheckOwnedTile();
    CheckBorrowedTile();
    CheckClearMetaReleasesLease();
    CheckDestructionReleasesLease();
    if (g_failures == 0)
    {
        std::printf("decoded tile: all checks passed\n");
        return 0;
    }
    std::printf("decoded tile: %d check(s) failed\n", g_failures);
    return 1;
}
