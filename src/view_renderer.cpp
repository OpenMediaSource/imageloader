#include "view_renderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "pixel_format.h"
#include "thread_pool.h"
#include "view_compose.h"

namespace imageloader
{
    namespace
    {
        constexpr uint32_t kAllowedViewFlags =
            IVP_LOAD_VIEW_ALLOW_PARTIAL | IVP_LOAD_VIEW_ALLOW_UPSCALE |
            IVP_LOAD_VIEW_NATIVE_CROP | IVP_LOAD_VIEW_FLIP_X |
            IVP_LOAD_VIEW_FLIP_Y | IVP_LOAD_VIEW_NO_CACHE;

        // Smallest row count worth its own band. One row costs about a hundred
        // microseconds at 1080p output, so 16 rows amortises the task hand-off and
        // keeps a short viewport on a single band instead of spreading noise.
        constexpr uint32_t kMinRowsPerBand = 16;

        bool IsFinite(double v)
        {
            return std::isfinite(v) != 0;
        }

        bool FormatHasAlpha(uint32_t format)
        {
            return format == IVP_FORMAT_RGBA8 || format == IVP_FORMAT_BGRA8 ||
                format == IVP_FORMAT_RGBA16;
        }

        uint64_t AlignTileKey(uint32_t tx, uint32_t ty)
        {
            return (static_cast<uint64_t>(tx) << 32) | ty;
        }

        bool TileRange(const LevelInfo& level, double left, double top,
            double right, double bottom, uint32_t& tx0, uint32_t& ty0,
            uint32_t& tx1, uint32_t& ty1)
        {
            const double w = static_cast<double>(level.width);
            const double h = static_cast<double>(level.height);
            if (!(right > 0.0 && bottom > 0.0 && left < w && top < h))
                return false;
            left = std::max(0.0, left);
            top = std::max(0.0, top);
            right = std::min(w, right);
            bottom = std::min(h, bottom);
            if (!(right > left && bottom > top))
                return false;
            const double tile_w = level.tile_width == 0
                ? static_cast<double>(level.width)
                : static_cast<double>(level.tile_width);
            const double tile_h = level.tile_height == 0
                ? static_cast<double>(level.height)
                : static_cast<double>(level.tile_height);
            const uint32_t tiles_x = level.tile_width == 0 ? 1u : level.tiles_x;
            const uint32_t tiles_y = level.tile_height == 0 ? 1u : level.tiles_y;
            const double last_x = std::nextafter(right, 0.0);
            const double last_y = std::nextafter(bottom, 0.0);
            const double fx0 = std::floor(left / tile_w);
            const double fy0 = std::floor(top / tile_h);
            const double fx1 = std::floor(last_x / tile_w);
            const double fy1 = std::floor(last_y / tile_h);
            tx0 = static_cast<uint32_t>(std::max(0.0, std::min(fx0,
                static_cast<double>(tiles_x - 1))));
            ty0 = static_cast<uint32_t>(std::max(0.0, std::min(fy0,
                static_cast<double>(tiles_y - 1))));
            tx1 = static_cast<uint32_t>(std::max(0.0, std::min(fx1,
                static_cast<double>(tiles_x - 1))));
            ty1 = static_cast<uint32_t>(std::max(0.0, std::min(fy1,
                static_cast<double>(tiles_y - 1))));
            return true;
        }

        // Sampling used to resolve every tap through an unordered_map lookup, a
        // pixels.size() recheck and a ReadRgba16 call. At 125 ns/px that overhead
        // dominated the frame (§13 P1-6), so each level's decoded tiles are laid
        // out once as a sparse grid: index math plus one pointer dereference per
        // tap, and the tile's format/stride/readability resolved at build time.
        enum class CellKind : uint32_t
        {
            None,
            Rgba8,
            Bgra8,
            Rgb8,
            Bgr8,
            Gray8,
            Gray16,
            Rgba16,
            Rgb16,
        };

        struct GridCell
        {
            const DecodedTile* tile = nullptr;
            uint32_t bpp = 0;
            CellKind kind = CellKind::None;
        };

        struct LevelGrid
        {
            uint32_t width = 0;
            uint32_t height = 0;
            uint32_t tile_w = 1;
            uint32_t tile_h = 1;
            uint32_t tx0 = 0;
            uint32_t ty0 = 0;
            uint32_t cols = 0;
            uint32_t rows = 0;
            std::vector<GridCell> cells;
        };

        CellKind ClassifyTileFormat(uint32_t format, uint32_t& bpp)
        {
            switch (format)
            {
            case IVP_FORMAT_RGBA8: bpp = 4; return CellKind::Rgba8;
            case IVP_FORMAT_BGRA8: bpp = 4; return CellKind::Bgra8;
            case IVP_FORMAT_RGB8: bpp = 3; return CellKind::Rgb8;
            case IVP_FORMAT_BGR8: bpp = 3; return CellKind::Bgr8;
            case IVP_FORMAT_GRAY8: bpp = 1; return CellKind::Gray8;
            case IVP_FORMAT_GRAY16: bpp = 2; return CellKind::Gray16;
            case IVP_FORMAT_RGBA16: bpp = 8; return CellKind::Rgba16;
            case IVP_FORMAT_RGB16: bpp = 6; return CellKind::Rgb16;
            default: bpp = 0; return CellKind::None;
            }
        }

        void BuildGrid(const LevelInfo& level,
            const std::unordered_map<uint64_t,
                std::shared_ptr<const DecodedTile>>& tiles,
            LevelGrid& grid)
        {
            grid = LevelGrid{};
            grid.width = level.width;
            grid.height = level.height;
            grid.tile_w = level.tile_width == 0 ? level.width : level.tile_width;
            grid.tile_h = level.tile_height == 0 ? level.height : level.tile_height;
            if (grid.tile_w == 0)
                grid.tile_w = 1;
            if (grid.tile_h == 0)
                grid.tile_h = 1;
            if (tiles.empty())
                return;
            uint32_t min_tx = UINT32_MAX;
            uint32_t max_tx = 0;
            uint32_t min_ty = UINT32_MAX;
            uint32_t max_ty = 0;
            for (const auto& entry : tiles)
            {
                const uint32_t tx = static_cast<uint32_t>(entry.first >> 32);
                const uint32_t ty = static_cast<uint32_t>(entry.first & 0xffffffffu);
                min_tx = std::min(min_tx, tx);
                max_tx = std::max(max_tx, tx);
                min_ty = std::min(min_ty, ty);
                max_ty = std::max(max_ty, ty);
            }
            grid.tx0 = min_tx;
            grid.ty0 = min_ty;
            grid.cols = max_tx - min_tx + 1;
            grid.rows = max_ty - min_ty + 1;
            grid.cells.assign(static_cast<size_t>(grid.cols) * grid.rows,
                GridCell{});
            for (const auto& entry : tiles)
            {
                if (!entry.second)
                    continue;
                const DecodedTile& tile = *entry.second;
                uint32_t bpp = 0;
                const CellKind kind = ClassifyTileFormat(tile.format, bpp);
                if (kind == CellKind::None || tile.width == 0 ||
                    tile.height == 0 || tile.stride < bpp)
                {
                    continue;
                }
                // The only size check ReadRgba16 made per pixel was monotone in
                // the row, so proving it for the last row covers every row.
                const size_t need = static_cast<size_t>(tile.height - 1) *
                        tile.stride +
                    static_cast<size_t>(tile.width) * bpp;
                if (tile.Bytes() < need)
                    continue;
                const uint32_t tx = static_cast<uint32_t>(entry.first >> 32);
                const uint32_t ty = static_cast<uint32_t>(entry.first & 0xffffffffu);
                GridCell& cell = grid.cells[static_cast<size_t>(ty - grid.ty0) *
                        grid.cols + (tx - grid.tx0)];
                cell.tile = &tile;
                cell.bpp = bpp;
                cell.kind = kind;
            }
        }

        inline const GridCell* CellAt(const LevelGrid& grid, uint32_t tx,
            uint32_t ty)
        {
            if (tx < grid.tx0 || ty < grid.ty0)
                return nullptr;
            const uint32_t cx = tx - grid.tx0;
            const uint32_t cy = ty - grid.ty0;
            if (cx >= grid.cols || cy >= grid.rows)
                return nullptr;
            return &grid.cells[static_cast<size_t>(cy) * grid.cols + cx];
        }

        inline void ReadCellPixel(const GridCell& cell, uint32_t x, uint32_t y,
            Rgba16& out)
        {
            const DecodedTile& tile = *cell.tile;
            const uint8_t* src = tile.Data() +
                static_cast<size_t>(y) * tile.stride +
                static_cast<size_t>(x) * cell.bpp;
            switch (cell.kind)
            {
            case CellKind::Rgba8:
                out = {static_cast<uint16_t>(src[0] * 257u),
                    static_cast<uint16_t>(src[1] * 257u),
                    static_cast<uint16_t>(src[2] * 257u),
                    static_cast<uint16_t>(src[3] * 257u)};
                break;
            case CellKind::Bgra8:
                out = {static_cast<uint16_t>(src[2] * 257u),
                    static_cast<uint16_t>(src[1] * 257u),
                    static_cast<uint16_t>(src[0] * 257u),
                    static_cast<uint16_t>(src[3] * 257u)};
                break;
            case CellKind::Rgb8:
                out = {static_cast<uint16_t>(src[0] * 257u),
                    static_cast<uint16_t>(src[1] * 257u),
                    static_cast<uint16_t>(src[2] * 257u), 0xffffu};
                break;
            case CellKind::Bgr8:
                out = {static_cast<uint16_t>(src[2] * 257u),
                    static_cast<uint16_t>(src[1] * 257u),
                    static_cast<uint16_t>(src[0] * 257u), 0xffffu};
                break;
            case CellKind::Gray8:
            {
                const uint16_t g = static_cast<uint16_t>(src[0] * 257u);
                out = {g, g, g, 0xffffu};
                break;
            }
            case CellKind::Gray16:
            {
                const uint16_t g = static_cast<uint16_t>(src[0]) |
                    static_cast<uint16_t>(static_cast<uint16_t>(src[1]) << 8);
                out = {g, g, g, 0xffffu};
                break;
            }
            case CellKind::Rgba16:
            {
                uint16_t v[4];
                std::memcpy(v, src, sizeof(v));
                out = {v[0], v[1], v[2], v[3]};
                break;
            }
            case CellKind::Rgb16:
            {
                uint16_t v[3];
                std::memcpy(v, src, sizeof(v));
                out = {v[0], v[1], v[2], 0xffffu};
                break;
            }
            default:
                out = {0, 0, 0, 0};
                break;
            }
        }

        inline bool FetchPixel(const LevelGrid& grid, int64_t ix, int64_t iy,
            Rgba16& out)
        {
            if (ix < 0 || iy < 0 ||
                ix >= static_cast<int64_t>(grid.width) ||
                iy >= static_cast<int64_t>(grid.height))
                return false;
            const uint32_t ux = static_cast<uint32_t>(ix);
            const uint32_t uy = static_cast<uint32_t>(iy);
            const uint32_t tx = ux / grid.tile_w;
            const uint32_t ty = uy / grid.tile_h;
            const GridCell* cell = CellAt(grid, tx, ty);
            if (cell == nullptr || cell->tile == nullptr)
                return false;
            const uint32_t lx = ux - tx * grid.tile_w;
            const uint32_t ly = uy - ty * grid.tile_h;
            if (lx >= cell->tile->width || ly >= cell->tile->height)
                return false;
            ReadCellPixel(*cell, lx, ly, out);
            return true;
        }

        uint16_t Quantize(double value)
        {
            if (value <= 0.0)
                return 0;
            if (value >= 65535.0)
                return 65535;
            return static_cast<uint16_t>(value + 0.5);
        }

        // Bilinear taps come in horizontal pairs on the same source row, so the
        // tile row is resolved once for both samples.
        bool FetchRowPair(const LevelGrid& grid, int64_t ix0, int64_t ix1,
            int64_t iy, Rgba16& out0, Rgba16& out1)
        {
            if (iy < 0 || iy >= static_cast<int64_t>(grid.height))
                return false;
            const uint32_t uy = static_cast<uint32_t>(iy);
            const uint32_t ty = uy / grid.tile_h;
            const uint32_t ly = uy - ty * grid.tile_h;
            const auto one = [&](int64_t ix, Rgba16& out) -> bool {
                if (ix < 0 || ix >= static_cast<int64_t>(grid.width))
                    return false;
                const uint32_t ux = static_cast<uint32_t>(ix);
                const uint32_t tx = ux / grid.tile_w;
                const GridCell* cell = CellAt(grid, tx, ty);
                if (cell == nullptr || cell->tile == nullptr)
                    return false;
                const uint32_t lx = ux - tx * grid.tile_w;
                if (lx >= cell->tile->width || ly >= cell->tile->height)
                    return false;
                ReadCellPixel(*cell, lx, ly, out);
                return true;
            };
            const bool left = one(ix0, out0);
            const bool right = one(ix1, out1);
            return left | right;
        }

        // Area kernel with a per-row tile cursor: the source row is resolved once
        // and the tile pointer only changes when the x run crosses a tile edge,
        // so a 4x4 tap block costs one multiply-add per tap and no lookup. The
        // accumulation order and rounding are identical to the per-pixel path.
        bool SampleArea(const LevelGrid& grid, double sx, double sy, double fw_x,
            double fw_y, Rgba16& out)
        {
            const double x0 = sx - fw_x * 0.5;
            const double x1 = sx + fw_x * 0.5;
            const double y0 = sy - fw_y * 0.5;
            const double y1 = sy + fw_y * 0.5;
            const double total_w = (x1 - x0) * (y1 - y0);
            if (!(total_w > 0.0))
                return false;
            const int64_t w = static_cast<int64_t>(grid.width);
            const int64_t h = static_cast<int64_t>(grid.height);
            // Clamping the tap range up front replaces the per-tap bounds test;
            // the interior taps then all weigh exactly 1.0, so only the first and
            // last row/column of the kernel need the partial-overlap arithmetic.
            const int64_t ix_lo = std::max<int64_t>(0,
                static_cast<int64_t>(std::floor(x0)));
            const int64_t ix_hi = std::min<int64_t>(w,
                static_cast<int64_t>(std::ceil(x1)));
            const int64_t iy_lo = std::max<int64_t>(0,
                static_cast<int64_t>(std::floor(y0)));
            const int64_t iy_hi = std::min<int64_t>(h,
                static_cast<int64_t>(std::ceil(y1)));
            if (ix_lo >= ix_hi || iy_lo >= iy_hi)
            {
                out = {0, 0, 0, 0};
                return true;
            }
            const uint32_t tile_w = grid.tile_w;
            const uint32_t tile_h = grid.tile_h;
            double acc_r = 0.0;
            double acc_g = 0.0;
            double acc_b = 0.0;
            double acc_a = 0.0;
            for (int64_t iy = iy_lo; iy < iy_hi; ++iy)
            {
                const double wy = (iy == iy_lo || iy == iy_hi - 1)
                    ? std::min(y1, static_cast<double>(iy + 1)) -
                        std::max(y0, static_cast<double>(iy))
                    : 1.0;
                if (wy <= 0.0)
                    continue;
                const uint32_t uy = static_cast<uint32_t>(iy);
                const uint32_t ty = uy / tile_h;
                const uint32_t ly = uy - ty * tile_h;
                const GridCell* cell = nullptr;
                uint32_t tx = 0;
                uint32_t run_end = 0;
                for (int64_t ix = ix_lo; ix < ix_hi; ++ix)
                {
                    const double wx = (ix == ix_lo || ix == ix_hi - 1)
                        ? std::min(x1, static_cast<double>(ix + 1)) -
                            std::max(x0, static_cast<double>(ix))
                        : 1.0;
                    if (wx <= 0.0)
                        continue;
                    const uint32_t ux = static_cast<uint32_t>(ix);
                    if (cell == nullptr || ux >= run_end)
                    {
                        tx = ux / tile_w;
                        run_end = (tx + 1) * tile_w;
                        cell = CellAt(grid, tx, ty);
                        if (cell == nullptr || cell->tile == nullptr)
                            continue;
                    }
                    const uint32_t lx = ux - tx * tile_w;
                    if (lx >= cell->tile->width || ly >= cell->tile->height)
                        continue;
                    Rgba16 p{0, 0, 0, 0};
                    ReadCellPixel(*cell, lx, ly, p);
                    // The 1/65535 alpha scale is common to every tap and cancels in
                    // acc/acc_a, so the kernel keeps integer alpha and drops one
                    // division per tap.
                    const double weighted = wx * wy * static_cast<double>(p.a);
                    acc_r += static_cast<double>(p.r) * weighted;
                    acc_g += static_cast<double>(p.g) * weighted;
                    acc_b += static_cast<double>(p.b) * weighted;
                    acc_a += weighted;
                }
            }
            if (acc_a <= 0.0)
            {
                out = {0, 0, 0, 0};
                return true;
            }
            out = {Quantize(acc_r / acc_a), Quantize(acc_g / acc_a),
                Quantize(acc_b / acc_a), Quantize(acc_a / total_w)};
            return true;
        }

        bool SampleGrid(const LevelGrid& grid, double sx, double sy, double fw_x,
            double fw_y, uint32_t filter, Rgba16& out)
        {
            const double w = static_cast<double>(grid.width);
            const double h = static_cast<double>(grid.height);
            if (!(sx >= 0.0 && sx < w && sy >= 0.0 && sy < h))
                return false;
            if (filter == IVP_LOAD_FILTER_NEAREST)
            {
                const int64_t ix = static_cast<int64_t>(std::floor(sx));
                const int64_t iy = static_cast<int64_t>(std::floor(sy));
                if (!FetchPixel(grid, ix, iy, out))
                {
                    out = {0, 0, 0, 0};
                    return false;
                }
                return true;
            }
            if (filter == IVP_LOAD_FILTER_AREA &&
                (fw_x > 1.0 || fw_y > 1.0) &&
                std::ceil(std::min(fw_x, 64.0)) <= 32.0 &&
                std::ceil(std::min(fw_y, 64.0)) <= 32.0)
            {
                return SampleArea(grid, sx, sy, fw_x, fw_y, out);
            }

            const double fx = sx - 0.5;
            const double fy = sy - 0.5;
            const int64_t x0 = static_cast<int64_t>(std::floor(fx));
            const int64_t y0 = static_cast<int64_t>(std::floor(fy));
            const double ax = fx - static_cast<double>(x0);
            const double ay = fy - static_cast<double>(y0);
            const auto clamp_x = [&](int64_t x) -> int64_t {
                return std::max<int64_t>(0, std::min<int64_t>(
                    static_cast<int64_t>(grid.width) - 1, x));
            };
            const auto clamp_y = [&](int64_t y) -> int64_t {
                return std::max<int64_t>(0, std::min<int64_t>(
                    static_cast<int64_t>(grid.height) - 1, y));
            };
            const int64_t cx0 = clamp_x(x0);
            const int64_t cx1 = clamp_x(x0 + 1);
            const int64_t cy0 = clamp_y(y0);
            const int64_t cy1 = clamp_y(y0 + 1);
            Rgba16 p00{0, 0, 0, 0};
            Rgba16 p10{0, 0, 0, 0};
            Rgba16 p01{0, 0, 0, 0};
            Rgba16 p11{0, 0, 0, 0};
            const bool any = FetchRowPair(grid, cx0, cx1, cy0, p00, p10) |
                FetchRowPair(grid, cx0, cx1, cy1, p01, p11);
            if (!any)
                return false;
            const Rgba16 samples[4] = {p00, p10, p01, p11};
            const double weights[4] = {
                (1.0 - ax) * (1.0 - ay), ax * (1.0 - ay),
                (1.0 - ax) * ay, ax * ay};
            double sum_r = 0.0;
            double sum_g = 0.0;
            double sum_b = 0.0;
            double sum_a = 0.0;
            // Same 1/65535 cancellation as the area kernel: weighting by integer
            // alpha keeps the colour ratio intact and makes the accumulated alpha
            // already the 0..65535 coverage value.
            for (size_t i = 0; i < 4; ++i)
            {
                const double weighted = weights[i] * static_cast<double>(samples[i].a);
                sum_r += static_cast<double>(samples[i].r) * weighted;
                sum_g += static_cast<double>(samples[i].g) * weighted;
                sum_b += static_cast<double>(samples[i].b) * weighted;
                sum_a += weighted;
            }
            if (sum_a <= 0.0)
            {
                out = {0, 0, 0, 0};
                return true;
            }
            out = {Quantize(sum_r / sum_a), Quantize(sum_g / sum_a),
                Quantize(sum_b / sum_a), Quantize(sum_a)};
            return true;
        }
    } // namespace

    IvpStatus PlanView(const Source& source, const IvpLoadViewRequest& request,
        ViewPlan& plan, std::string& error)
    {
        if (!IsFinite(request.src_x) || !IsFinite(request.src_y) ||
            !IsFinite(request.src_width) || !IsFinite(request.src_height))
        {
            error = "view coordinates must be finite";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        if (!(request.src_width > 0.0) || !(request.src_height > 0.0) ||
            request.dst_width == 0 || request.dst_height == 0)
        {
            error = "view extents and destination size must be positive";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        if (request.rotation != 0 && request.rotation != 90 &&
            request.rotation != 180 && request.rotation != 270)
        {
            error = "rotation must be 0, 90, 180 or 270";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        if (request.filter > IVP_LOAD_FILTER_LANCZOS3)
        {
            error = "unknown viewport filter";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        if (request.quality > IVP_LOAD_QUALITY_HIGH)
        {
            error = "unknown viewport quality";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        if ((request.flags & ~kAllowedViewFlags) != 0)
        {
            error = "unknown viewport flags";
            return IVP_STATUS_INVALID_ARGUMENT;
        }
        if (source.LevelCount() == 0)
        {
            error = "source has no levels";
            return IVP_STATUS_PLUGIN_ERROR;
        }

        plan = ViewPlan{};
        plan.rotation = request.rotation;
        plan.filter = request.filter;
        plan.quality = request.quality;
        plan.partial_allowed = (request.flags & IVP_LOAD_VIEW_ALLOW_PARTIAL) != 0;
        plan.no_cache = (request.flags & IVP_LOAD_VIEW_NO_CACHE) != 0;
        plan.flip_x = (request.flags & IVP_LOAD_VIEW_FLIP_X) != 0;
        plan.flip_y = (request.flags & IVP_LOAD_VIEW_FLIP_Y) != 0;

        const LevelInfo& base = source.Level(0);
        if (base.width == 0 || base.height == 0)
        {
            error = "level 0 has zero dimensions";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        const bool rotated_quarter = request.rotation == 90 ||
            request.rotation == 270;
        const double dst_x_extent = rotated_quarter
            ? request.src_height
            : request.src_width;
        const double dst_y_extent = rotated_quarter
            ? request.src_width
            : request.src_height;
        const double scale_x = static_cast<double>(request.dst_width) /
            dst_x_extent;
        const double scale_y = static_cast<double>(request.dst_height) /
            dst_y_extent;
        const double scale = std::max(scale_x, scale_y);

        uint32_t chosen = 0;
        if (source.LevelCount() > 1)
        {
            double best_f = 1.0;
            for (uint32_t i = 1; i < source.LevelCount(); ++i)
            {
                const LevelInfo& li = source.Level(i);
                const double fx = static_cast<double>(li.width) /
                    static_cast<double>(base.width);
                const double fy = static_cast<double>(li.height) /
                    static_cast<double>(base.height);
                const double f = std::min(fx, fy);
                if (f + 1e-9 < scale || f >= 1.0)
                    continue;
                if (f < best_f)
                {
                    best_f = f;
                    chosen = i;
                }
            }
        }
        const uint32_t proportional = chosen;
        // A DRAFT frame is the first half of a two-stage hand-off: the host shows
        // it while the gesture is still moving and then asks again at NORMAL with
        // a newer view_id. Making that first stage actually cheaper on sources
        // that carry real levels (J2K resolution levels, the JPEG XL DC step, an
        // AVIF/HEIF thmb item) means allowing one level coarser than the
        // proportional rule -- but only while the upscale stays within 2x, since
        // past that the draft is unreadable and the saving is not worth the wait.
        if (request.quality == IVP_LOAD_QUALITY_DRAFT &&
            chosen + 1 < source.LevelCount())
        {
            const LevelInfo& coarser = source.Level(chosen + 1);
            const double fx = static_cast<double>(coarser.width) /
                static_cast<double>(base.width);
            const double fy = static_cast<double>(coarser.height) /
                static_cast<double>(base.height);
            const double f = std::min(fx, fy);
            if (f > 0.0 && f < 1.0 && scale / f <= 2.0)
                chosen = chosen + 1;
        }
        const LevelInfo& level = source.Level(chosen);
        plan.level = chosen;
        const double lx_scale = static_cast<double>(level.width) /
            static_cast<double>(base.width);
        const double ly_scale = static_cast<double>(level.height) /
            static_cast<double>(base.height);
        plan.lx0 = request.src_x * lx_scale;
        plan.ly0 = request.src_y * ly_scale;
        plan.lw = request.src_width * lx_scale;
        plan.lh = request.src_height * ly_scale;

        const bool native_crop = (request.flags & IVP_LOAD_VIEW_NATIVE_CROP) != 0
            && scale > 1.0 + 1e-12;
        if (native_crop)
        {
            const double cw = std::ceil(request.src_width - 1e-9);
            const double ch = std::ceil(request.src_height - 1e-9);
            if (!(cw >= 1.0) || !(ch >= 1.0) || cw > static_cast<double>(UINT32_MAX) ||
                ch > static_cast<double>(UINT32_MAX))
            {
                error = "native crop dimensions are out of range";
                return IVP_STATUS_INVALID_ARGUMENT;
            }
            plan.out_width = static_cast<uint32_t>(rotated_quarter ? ch : cw);
            plan.out_height = static_cast<uint32_t>(rotated_quarter ? cw : ch);
            plan.native_crop = true;
        }
        else
        {
            if (scale > 1.0 + 1e-12 &&
                (request.flags & IVP_LOAD_VIEW_ALLOW_UPSCALE) == 0)
            {
                error = "upscaling viewport requires ALLOW_UPSCALE or NATIVE_CROP";
                return IVP_STATUS_UNSUPPORTED;
            }
            plan.out_width = request.dst_width;
            plan.out_height = request.dst_height;
            if (scale > 1.0 + 1e-12)
            {
                plan.upscaled = true;
                plan.info_flags |= IVP_LOAD_INFO_UPSCALED;
            }
        }

        const uint32_t target_format = request.format == IVP_FORMAT_UNKNOWN
            ? (IsSupportedOutputFormat(level.format)
                   ? ChooseDisplayFormat(level.format)
                   : IVP_FORMAT_RGBA8)
            : request.format;
        if (!IsSupportedOutputFormat(target_format))
        {
            error = "requested viewport format is not supported";
            return IVP_STATUS_UNSUPPORTED;
        }
        plan.format = target_format;
        plan.internal_format = IsSixteenBitFormat(level.format)
            ? IVP_FORMAT_RGBA16
            : IVP_FORMAT_RGBA8;

        const uint64_t out_pixels = static_cast<uint64_t>(plan.out_width) *
            plan.out_height;
        if (out_pixels == 0 ||
            out_pixels > 512ull * 1024ull * 1024ull)
        {
            error = "viewport output size is too large";
            return IVP_STATUS_OUT_OF_MEMORY;
        }
        const uint64_t out_bytes = out_pixels * FormatBytesPerPixel(plan.format);
        if (out_bytes > 256ull * 1024ull * 1024ull)
        {
            error = "viewport output exceeds the default 256 MiB payload budget";
            return IVP_STATUS_OUT_OF_MEMORY;
        }
        if (source.IsSingleBlock() &&
            static_cast<uint64_t>(level.width) * level.height > 64ull * 1024ull * 1024ull)
        {
            error = "single-block source exceeds the full-decode budget; pretiling required";
            return IVP_STATUS_OUT_OF_MEMORY;
        }

        plan.footprint_x = (rotated_quarter ? plan.lh : plan.lw) /
            static_cast<double>(plan.out_width);
        plan.footprint_y = (rotated_quarter ? plan.lw : plan.lh) /
            static_cast<double>(plan.out_height);

        uint32_t eff = request.filter;
        if (eff == IVP_LOAD_FILTER_AUTO)
        {
            if (request.quality == IVP_LOAD_QUALITY_DRAFT)
                eff = IVP_LOAD_FILTER_NEAREST;
            else if (std::max(plan.footprint_x, plan.footprint_y) > 1.0 + 1e-12)
                eff = IVP_LOAD_FILTER_AREA;
            else
                eff = IVP_LOAD_FILTER_BILINEAR;
        }
        if (eff == IVP_LOAD_FILTER_LANCZOS3 ||
            eff == IVP_LOAD_FILTER_BICUBIC)
        {
            // v0.1 uses the antialiased AREA kernel for shrinking and bilinear
            // for enlargement; both preserve full-resolution coverage.
            eff = std::max(plan.footprint_x, plan.footprint_y) > 1.0 + 1e-12
                ? IVP_LOAD_FILTER_AREA
                : IVP_LOAD_FILTER_BILINEAR;
        }
        if (request.quality == IVP_LOAD_QUALITY_DRAFT &&
            request.filter == IVP_LOAD_FILTER_AUTO)
            eff = IVP_LOAD_FILTER_NEAREST;
        // DRAFT is only an approximation when it actually gave up something: a
        // coarser level than the proportional rule, an upscaled frame, or a
        // shrunk view sampled with NEAREST. A DRAFT request that lands on the
        // same level at 1:1 is the final answer, and claiming APPROXIMATE there
        // would send the host off to ask a second time for nothing.
        if (request.quality == IVP_LOAD_QUALITY_DRAFT &&
            (chosen != proportional || plan.upscaled ||
                std::max(plan.footprint_x, plan.footprint_y) > 1.0 + 1e-9))
        {
            plan.info_flags |= IVP_LOAD_INFO_APPROXIMATE;
        }
        plan.effective_filter = eff;

        // Adjacent-level blend (§8.2): a pyramid level picked for a shrinking
        // view always has a level-space footprint >= 1, so the coarse level shows
        // up as a soft upscale. Mixing in the next finer level, weighted by
        // log2(footprint), restores detail without decoding level 0.
        plan.blend_level = chosen;
        plan.blend_weight = 0.0;
        const double footprint = std::max(plan.footprint_x, plan.footprint_y);
        if (chosen > 0 && eff != IVP_LOAD_FILTER_NEAREST &&
            footprint > 1.0 + 1e-9)
        {
            const double weight = std::min(1.0, std::log2(footprint));
            const LevelInfo& fine = source.Level(chosen - 1);
            // A blend pulls a window out of the finer level. When that level is
            // one opaque block (JPEG XL's DC level, a single-tile J2K codestream)
            // the "window" is the whole level, and at the ratios where a coarse
            // level is chosen that is the full image — exactly the decode the
            // coarse level was picked to avoid. So the pull is allowed only when
            // the finer level is tiled (a window is then a fraction of it) or when
            // its whole extent costs no more than this viewport.
            const uint64_t fine_pixels =
                static_cast<uint64_t>(fine.width) * fine.height;
            const uint64_t view_pixels =
                static_cast<uint64_t>(plan.out_width) * plan.out_height;
            const bool fine_pull_bounded =
                static_cast<uint64_t>(fine.tiles_x) * fine.tiles_y > 1 ||
                fine_pixels <= view_pixels * 4;
            if (weight > 0.02 && fine_pull_bounded)
            {
                const double fx = static_cast<double>(fine.width) /
                    static_cast<double>(base.width);
                const double fy = static_cast<double>(fine.height) /
                    static_cast<double>(base.height);
                plan.blend_level = chosen - 1;
                plan.blend_weight = weight;
                plan.bx0 = request.src_x * fx;
                plan.by0 = request.src_y * fy;
                plan.bw = request.src_width * fx;
                plan.bh = request.src_height * fy;
                plan.info_flags |= IVP_LOAD_INFO_LOD_BLEND;
            }
        }

        const double base_w = static_cast<double>(base.width);
        const double base_h = static_cast<double>(base.height);
        const double eps = 1e-9;
        if (request.src_x < -eps || request.src_y < -eps ||
            request.src_x + request.src_width > base_w + eps ||
            request.src_y + request.src_height > base_h + eps)
        {
            plan.info_flags |= IVP_LOAD_INFO_OUT_OF_BOUNDS;
        }
        return IVP_STATUS_OK;
    }

    IvpStatus RenderView(Source& source, const ViewPlan& plan, ThreadPool* pool,
        uint8_t* dst, size_t dst_stride, IvpLoadViewInfo& info,
        const std::function<bool()>& cancelled,
        const std::function<bool()>& superseded, std::string& error)
    {
        const auto start = std::chrono::steady_clock::now();
        const uint32_t bpp = FormatBytesPerPixel(plan.format);
        if (bpp == 0 || plan.out_width == 0 || plan.out_height == 0)
        {
            error = "invalid viewport plan";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        const size_t row_bytes = static_cast<size_t>(plan.out_width) * bpp;
        if (dst == nullptr || dst_stride < row_bytes)
        {
            error = "viewport destination is too small";
            return IVP_STATUS_INVALID_ARGUMENT;
        }

        const LevelInfo& level = source.Level(plan.level);
        const bool has_blend = plan.blend_level != plan.level &&
            plan.blend_weight > 0.0 && plan.blend_level < source.LevelCount();
        const LevelInfo& blend_level_info =
            source.Level(has_blend ? plan.blend_level : plan.level);

        const double margin = 2.0;

        std::unordered_map<uint64_t, std::shared_ptr<const DecodedTile>> tiles;
        std::unordered_map<uint64_t, std::shared_ptr<const DecodedTile>>
            blend_tiles;
        uint64_t hits = 0;
        uint64_t decoded = 0;
        uint64_t missing = 0;
        uint64_t source_bytes = 0;
        bool partial = false;

        // What the tile-acquisition phase cost, as wall time: this is the number
        // the host needs to separate "still paying for decode" from "paying for
        // resampling" (info.decode_us), and it is wall time rather than summed
        // thread time because the workers overlap.
        uint32_t decode_us = 0;

        struct TileSlot
        {
            uint32_t tx = 0;
            uint32_t ty = 0;
            bool blend = false;
            bool hit = false;
            bool superseded = false;
            uint64_t bytes = 0;
            IvpStatus status = IVP_STATUS_OK;
            std::shared_ptr<const DecodedTile> tile;
            std::string error;
        };

        std::vector<TileSlot> slots;
        const auto collect = [&slots, margin](const LevelInfo& lv, double x0,
                                double y0, double w, double h, bool blend) {
            uint32_t tx0 = 0;
            uint32_t ty0 = 0;
            uint32_t tx1 = 0;
            uint32_t ty1 = 0;
            if (!TileRange(lv, x0 - margin, y0 - margin, x0 + w + margin,
                    y0 + h + margin, tx0, ty0, tx1, ty1))
            {
                return;
            }
            const uint32_t columns = tx1 - tx0 + 1;
            const uint32_t rows = ty1 - ty0 + 1;
            for (uint32_t row = 0; row < rows; ++row)
            {
                for (uint32_t col = 0; col < columns; ++col)
                {
                    TileSlot slot;
                    slot.tx = tx0 + col;
                    slot.ty = ty0 + row;
                    slot.blend = blend;
                    slots.push_back(std::move(slot));
                }
            }
        };
        collect(level, plan.lx0, plan.ly0, plan.lw, plan.lh, false);
        if (has_blend)
        {
            collect(blend_level_info, plan.bx0, plan.by0, plan.bw, plan.bh,
                true);
        }

        // Pins are taken by GetTile(pin = true) as each tile arrives, so a decode
        // that lands early is already protected while its siblings are still being
        // worked on. The key list therefore covers every slot up front, and the
        // guard releases exactly those pins on every return path.
        std::vector<TileKey> pinned;
        pinned.reserve(slots.size());
        for (const TileSlot& slot : slots)
        {
            pinned.push_back(TileKey{slot.blend ? plan.blend_level : plan.level,
                slot.tx, slot.ty, plan.internal_format});
        }
        struct PinGuard
        {
            Source& source;
            const std::vector<TileKey>& keys;
            ~PinGuard() { source.UnpinTiles(keys); }
        } pin_guard{source, pinned};

        const auto decode_start = std::chrono::steady_clock::now();
        if (!slots.empty())
        {
            // Every worker owns exactly one slot, so decoding needs no lock; the
            // aggregation below runs back on the calling thread and keeps the
            // result independent of the worker count and finish order.
            auto decode_one = [&slots, &source, &plan, &cancelled,
                                  &superseded](uint32_t index) {
                TileSlot& slot = slots[index];
                if (cancelled && cancelled())
                {
                    slot.status = IVP_STATUS_CANCELLED;
                    slot.error = "request cancelled";
                    return;
                }
                if (superseded && superseded())
                {
                    slot.superseded = true;
                    return;
                }
                const uint32_t layer = slot.blend ? plan.blend_level : plan.level;
                slot.status = source.GetTile(layer, slot.tx, slot.ty,
                    plan.internal_format, kDefaultMaxTilePixels, plan.no_cache,
                    slot.tile, slot.hit, slot.bytes, slot.error, cancelled,
                    true);
            };
            const uint32_t slot_count = static_cast<uint32_t>(slots.size());
            if (pool != nullptr)
                pool->RunParallel(slot_count, decode_one);
            else
            {
                for (uint32_t i = 0; i < slot_count; ++i)
                    decode_one(i);
            }

            for (TileSlot& slot : slots)
            {
                if (slot.superseded)
                {
                    // Counted as missing so the caller sees PARTIAL rather than
                    // a silently complete-looking frame.
                    ++missing;
                    partial = true;
                    continue;
                }
                if (slot.status == IVP_STATUS_CANCELLED)
                {
                    error = slot.error;
                    return IVP_STATUS_CANCELLED;
                }
                if (slot.status != IVP_STATUS_OK)
                {
                    if (!plan.partial_allowed)
                    {
                        error = slot.error;
                        return slot.status;
                    }
                    ++missing;
                    partial = true;
                    continue;
                }
                source_bytes += slot.bytes;
                if (slot.hit)
                    ++hits;
                else
                    ++decoded;
                auto& target = slot.blend ? blend_tiles : tiles;
                target.emplace(AlignTileKey(slot.tx, slot.ty),
                    std::move(slot.tile));
            }
        }
        {
            const uint64_t us = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - decode_start).count());
            decode_us = us > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(us);
        }

        LevelGrid coarse_grid;
        BuildGrid(level, tiles, coarse_grid);
        LevelGrid fine_grid;
        if (has_blend)
            BuildGrid(blend_level_info, blend_tiles, fine_grid);

        const double d_out_w = static_cast<double>(plan.out_width);
        const double d_out_h = static_cast<double>(plan.out_height);
        const bool output_has_alpha = FormatHasAlpha(plan.format);
        // RGBA8 is the common display format; keeping it out of the dispatched
        // writer removes a call plus two switches from every output pixel.
        const bool rgba8_output = plan.format == IVP_FORMAT_RGBA8;
        const double fw_x = plan.footprint_x;
        const double fw_y = plan.footprint_y;
        const bool rotated_view = plan.rotation == 90 || plan.rotation == 270;
        const double bfw_x = has_blend
            ? (rotated_view ? plan.bh : plan.bw) / d_out_w
            : 1.0;
        const double bfw_y = has_blend
            ? (rotated_view ? plan.bw : plan.bh) / d_out_h
            : 1.0;
        const double coarse_weight = 1.0 - plan.blend_weight;

        // Trilinear mix in premultiplied space so alpha and colour stay
        // consistent when the two levels disagree on coverage.
        const auto blend_levels = [](const Rgba16& a, double wa, const Rgba16& b,
                                      double wb) -> Rgba16 {
            const double aa = (static_cast<double>(a.a) / 65535.0) * wa;
            const double ab = (static_cast<double>(b.a) / 65535.0) * wb;
            const double sum = aa + ab;
            if (!(sum > 1e-9))
                return Rgba16{0, 0, 0, 0};
            const auto mix = [aa, ab, sum](uint16_t va, uint16_t vb) {
                const double v = (static_cast<double>(va) * aa +
                                     static_cast<double>(vb) * ab) /
                    sum;
                return static_cast<uint16_t>(v + 0.5);
            };
            const double alpha = std::min(65535.0, sum * 65535.0);
            return Rgba16{mix(a.r, b.r), mix(a.g, b.g), mix(a.b, b.b),
                static_cast<uint16_t>(alpha + 0.5)};
        };

        // Sampling is fanned out over the same pool that decodes the tiles: each
        // band owns a disjoint range of destination rows, and an output pixel
        // integrates only source pixels inside its own footprint, so the bytes do
        // not depend on the worker count. `stopped_at` is the first row a band did
        // not sample, which is what makes a superseded frame safe to hand back.
        struct BandState
        {
            uint32_t first_row = 0;
            uint32_t end_row = 0;
            uint32_t stopped_at = 0;
            bool cancelled = false;
        };
        uint32_t band_count = 1;
        if (pool != nullptr && plan.out_height > kMinRowsPerBand)
        {
            const uint32_t workers = std::max<uint32_t>(1, pool->WorkerCount());
            const uint32_t by_rows = plan.out_height / kMinRowsPerBand;
            band_count = std::min(workers, by_rows);
        }
        std::vector<BandState> bands(band_count);
        {
            const uint32_t base = plan.out_height / band_count;
            const uint32_t extra = plan.out_height % band_count;
            uint32_t next_row = 0;
            for (uint32_t index = 0; index < band_count; ++index)
            {
                bands[index].first_row = next_row;
                next_row += base + (index < extra ? 1u : 0u);
                bands[index].end_row = next_row;
                bands[index].stopped_at = next_row;
            }
        }

        const auto render_band = [&](uint32_t index)
        {
            BandState& band = bands[index];
            band.stopped_at = band.first_row;
            for (uint32_t dy = band.first_row; dy < band.end_row; ++dy)
            {
                if (((dy - band.first_row) & 63u) == 0)
                {
                    if (cancelled && cancelled())
                    {
                        band.cancelled = true;
                        return;
                    }
                    if (superseded && superseded())
                    {
                        // The rest of this frame would never be displayed; keep
                        // the rows sampled so far and report it incomplete.
                        return;
                    }
                }
                uint8_t* row = dst + static_cast<size_t>(dy) * dst_stride;
                const double v = (static_cast<double>(dy) + 0.5) / d_out_h;
                for (uint32_t dx = 0; dx < plan.out_width; ++dx)
                {
                    const double u = (static_cast<double>(dx) + 0.5) / d_out_w;
                    double u0 = u;
                    double v0 = v;
                    switch (plan.rotation)
                    {
                    case 90: u0 = v; v0 = 1.0 - u; break;
                    case 180: u0 = 1.0 - u; v0 = 1.0 - v; break;
                    case 270: u0 = 1.0 - v; v0 = u; break;
                    default: break;
                    }
                    if (plan.flip_x)
                        u0 = 1.0 - u0;
                    if (plan.flip_y)
                        v0 = 1.0 - v0;
                    const double sx = plan.lx0 + u0 * plan.lw;
                    const double sy = plan.ly0 + v0 * plan.lh;
                    Rgba16 pixel{0, 0, 0, 0};
                    if (!SampleGrid(coarse_grid, sx, sy, fw_x, fw_y,
                            plan.effective_filter, pixel))
                        pixel = {0, 0, 0, 0};
                    if (has_blend)
                    {
                        const double bx = plan.bx0 + u0 * plan.bw;
                        const double by = plan.by0 + v0 * plan.bh;
                        Rgba16 fine{0, 0, 0, 0};
                        if (SampleGrid(fine_grid, bx, by, bfw_x, bfw_y,
                                plan.effective_filter, fine))
                        {
                            pixel = blend_levels(pixel, coarse_weight, fine,
                                plan.blend_weight);
                        }
                    }
                    if (!output_has_alpha && pixel.a < 65535)
                    {
                        const double alpha =
                            static_cast<double>(pixel.a) / 65535.0;
                        pixel.r = static_cast<uint16_t>(pixel.r * alpha + 0.5);
                        pixel.g = static_cast<uint16_t>(pixel.g * alpha + 0.5);
                        pixel.b = static_cast<uint16_t>(pixel.b * alpha + 0.5);
                        pixel.a = 65535;
                    }
                    if (rgba8_output)
                    {
                        uint8_t* px = row + static_cast<size_t>(dx) * 4;
                        px[0] = static_cast<uint8_t>(pixel.r >> 8);
                        px[1] = static_cast<uint8_t>(pixel.g >> 8);
                        px[2] = static_cast<uint8_t>(pixel.b >> 8);
                        px[3] = static_cast<uint8_t>(pixel.a >> 8);
                    }
                    else
                    {
                        WriteRgba16(plan.format, row, dx, pixel);
                    }
                }
                band.stopped_at = dy + 1;
            }
        };

        // The GPU half of the sampler (design §8.4.1): one dispatch over a texture
        // atlas of the region this view touches, in place of the per-pixel kernel.
        // It claims a whole frame only when three things hold -- the kernel is one
        // the shader transcribes (NEAREST, whose result is a texel copy and so is
        // byte-identical on both sides; BILINEAR, which re-does SampleGrid's
        // alpha-weighted four taps; AREA, which re-does its weighted box), the
        // frame and the tiles are RGBA8, and the measured cost model says the taps
        // cost more than the two transfers (WorthIt). Everything else -- the
        // adjacent-level blend, 16-bit output, a BICUBIC/LANCZOS3 request that the
        // plan mapped onto a kernel the shader does not have -- stays on the CPU,
        // and a failed compose falls back to it without the host ever seeing an
        // error.
        bool gpu_done = false;
        const bool compose_filter =
            plan.effective_filter == IVP_LOAD_FILTER_NEAREST ||
            plan.effective_filter == IVP_LOAD_FILTER_BILINEAR ||
            plan.effective_filter == IVP_LOAD_FILTER_AREA;
        if (!has_blend && rgba8_output && !partial && !slots.empty() &&
            compose_filter)
        {
            uint32_t gx0 = 0;
            uint32_t gy0 = 0;
            uint32_t gx1 = 0;
            uint32_t gy1 = 0;
            if (TileRange(level, plan.lx0 - margin, plan.ly0 - margin,
                    plan.lx0 + plan.lw + margin, plan.ly0 + plan.lh + margin,
                    gx0, gy0, gx1, gy1))
            {
                view_compose::Request request;
                request.level_width = level.width;
                request.level_height = level.height;
                request.out_width = plan.out_width;
                request.out_height = plan.out_height;
                // A single-block level reports tile_width/height as 0, meaning
                // "the block is the tile" -- TileRange reads it that way, and so
                // must the region arithmetic, or the rect collapses to nothing
                // and the pass rejects a frame it could have taken.
                const uint32_t tile_w = level.tile_width == 0
                    ? level.width
                    : level.tile_width;
                const uint32_t tile_h = level.tile_height == 0
                    ? level.height
                    : level.tile_height;
                request.region_x = gx0 * tile_w;
                request.region_y = gy0 * tile_h;
                request.region_width = std::min(level.width, (gx1 + 1) * tile_w) -
                    request.region_x;
                request.region_height = std::min(level.height, (gy1 + 1) * tile_h) -
                    request.region_y;
                request.lx0 = plan.lx0;
                request.ly0 = plan.ly0;
                request.lw = plan.lw;
                request.lh = plan.lh;
                request.filter = plan.effective_filter;
                request.fw_x = fw_x;
                request.fw_y = fw_y;
                request.rotation = plan.rotation;
                request.flip_x = plan.flip_x;
                request.flip_y = plan.flip_y;
                request.out_format = plan.format;
                request.tile_format = plan.internal_format;
                request.dst_stride = dst_stride;

                std::vector<view_compose::TileRef> refs;
                refs.reserve(tiles.size());
                uint64_t covered = 0;
                for (const auto& entry : tiles)
                {
                    const std::shared_ptr<const DecodedTile>& tile = entry.second;
                    // A borrowed tile is write-combined read-back memory; the
                    // upload would read it at PCIe speed and the CPU kernel would
                    // still walk the same bytes afterwards. Only owned pixels go
                    // up (design §7.2.6). The map is what carries the tiles: the
                    // slot list has already moved its pointers into it.
                    if (!tile || !tile->Owned())
                    {
                        refs.clear();
                        break;
                    }
                    view_compose::TileRef ref;
                    ref.pixels = tile->Data();
                    ref.stride = tile->stride;
                    ref.x = static_cast<uint32_t>(entry.first >> 32) * tile_w;
                    ref.y = static_cast<uint32_t>(entry.first & 0xffffffffu) *
                        tile_h;
                    ref.width = tile->width;
                    ref.height = tile->height;
                    covered += static_cast<uint64_t>(ref.width) * ref.height;
                    refs.push_back(ref);
                }

                std::string compose_reason;
                const bool compose_supported =
                    !refs.empty() && view_compose::Supported(request, &compose_reason);
                if (!compose_supported && compose_reason.empty())
                {
                    compose_reason = refs.empty()
                        ? (slots.empty() ? "no tiles" : "a tile is borrowed or missing")
                        : "unsupported";
                }
                const bool compose_worth =
                    compose_supported && view_compose::WorthIt(request, covered);
                if (!compose_worth &&
                    std::getenv("IMAGELOADER_D3D12_TRACE") != nullptr)
                {
                    // One line saying why this frame stayed on the CPU. Without
                    // it a fallback and a "never asked" look identical from
                    // outside, which is exactly the confusion the compose pass
                    // cannot afford.
                    std::fprintf(stderr,
                        "imageloader: gpu view skipped (%s) %ux%u filter %u "
                        "covered %llu\n",
                        compose_supported
                            ? "cost model prefers the CPU kernel"
                            : (compose_reason.empty() ? "unsupported"
                                                      : compose_reason.c_str()),
                        request.out_width, request.out_height, request.filter,
                        static_cast<unsigned long long>(covered));
                }
                if (compose_worth)
                {
                    if (cancelled && cancelled())
                    {
                        error = "request cancelled";
                        return IVP_STATUS_CANCELLED;
                    }
                    std::string compose_error;
                    if (view_compose::Compose(request, refs, dst, compose_error))
                    {
                        gpu_done = true;
                        if (std::getenv("IMAGELOADER_D3D12_TRACE") != nullptr)
                        {
                            // The numbers the dispatch was given, so a frame that
                            // differs from the CPU can be traced back to a rect or
                            // an atlas origin instead of guessed at.
                            std::fprintf(stderr,
                                "imageloader: gpu view %ux%u filter %u region "
                                "%u,%u %ux%u rect %.1f,%.1f %.1fx%.1f tiles %zu\n",
                                request.out_width, request.out_height,
                                request.filter, request.region_x, request.region_y,
                                request.region_width, request.region_height,
                                request.lx0, request.ly0, request.lw, request.lh,
                                refs.size());
                        }
                        // The dispatch cannot look at the gesture generation, so
                        // the check happens here: a frame that went stale while it
                        // was being composed is complete but no longer wanted, and
                        // saying so keeps INFO's PARTIAL honest.
                        if (superseded && superseded())
                            partial = true;
                    }
                }
            }
        }

        if (gpu_done)
        {
            // Every output pixel was written by the dispatch. The bands keep their
            // `stopped_at == end_row`, which is what the completion check below
            // reads, so the frame reports itself complete without a second pass.
        }
        else if (band_count > 1)
            pool->RunParallel(band_count, render_band);
        else
            render_band(0);

        for (const BandState& band : bands)
        {
            if (band.cancelled)
            {
                error = "request cancelled";
                return IVP_STATUS_CANCELLED;
            }
            if (band.stopped_at < band.end_row)
            {
                // A superseded band only owns the rows it sampled; the rest of
                // its slice is cleared so the arena's previous frame cannot be
                // mistaken for this one. Bands are disjoint, so no valid row is
                // dropped.
                partial = true;
                std::memset(dst + static_cast<size_t>(band.stopped_at) * dst_stride,
                    0, static_cast<size_t>(band.end_row - band.stopped_at) *
                        dst_stride);
            }
        }

        const auto end = std::chrono::steady_clock::now();
        const uint64_t us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                end - start).count());
        source.SetLastViewUs(us);

        info = IvpLoadViewInfo{};
        info.struct_size = sizeof(IvpLoadViewInfo);
        info.level = plan.level;
        // Report what this call actually did: a plan that asks for a blend but
        // whose second level produced nothing must not claim LOD_BLEND.
        info.flags = (plan.info_flags & ~IVP_LOAD_INFO_LOD_BLEND) |
            (has_blend ? IVP_LOAD_INFO_LOD_BLEND : 0u) |
            (partial ? IVP_LOAD_INFO_PARTIAL : 0u);
        info.quality_achieved = plan.quality;
        info.source_bytes = source_bytes;
        info.tiles_hit = hits;
        info.tiles_decoded = decoded;
        info.tiles_missing = missing;
        info.elapsed_us = us > UINT32_MAX ? UINT32_MAX
                                          : static_cast<uint32_t>(us);
        // Acquiring tiles versus everything after it: the sampling, blending and
        // assembly of the frame are elapsed_us - decode_us. Clamped, since a
        // clock that reads coarse on a tiny frame must not produce a negative
        // implied sample time for the host.
        info.decode_us = decode_us > info.elapsed_us ? info.elapsed_us : decode_us;
        return IVP_STATUS_OK;
    }

    IvpStatus RenderView(Source& source, const ViewPlan& plan, ThreadPool* pool,
        std::vector<uint8_t>& pixels, IvpLoadViewInfo& info,
        const std::function<bool()>& cancelled,
        const std::function<bool()>& superseded, std::string& error)
    {
        const uint32_t bpp = FormatBytesPerPixel(plan.format);
        if (bpp == 0 || plan.out_width == 0 || plan.out_height == 0)
        {
            error = "invalid viewport plan";
            return IVP_STATUS_PLUGIN_ERROR;
        }
        const size_t stride = static_cast<size_t>(plan.out_width) * bpp;
        pixels.assign(static_cast<size_t>(plan.out_height) * stride, 0);
        return RenderView(source, plan, pool, pixels.data(), stride, info,
            cancelled, superseded, error);
    }
} // namespace imageloader
