#ifndef IMAGELOADER_VIEW_RENDERER_H
#define IMAGELOADER_VIEW_RENDERER_H

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "imageplugin/plugin.h"
#include "imageloader/loader_contract.h"
#include "source.h"

namespace imageloader
{
    class ThreadPool;

    struct ViewPlan
    {
        uint32_t level = 0;
        uint32_t out_width = 0;
        uint32_t out_height = 0;
        uint32_t format = IVP_FORMAT_UNKNOWN;
        uint32_t internal_format = IVP_FORMAT_RGBA8;
        uint32_t info_flags = 0;
        uint32_t rotation = 0;
        uint32_t filter = IVP_LOAD_FILTER_AUTO;
        uint32_t effective_filter = IVP_LOAD_FILTER_BILINEAR;
        uint32_t quality = IVP_LOAD_QUALITY_NORMAL;
        bool native_crop = false;
        bool upscaled = false;
        bool partial_allowed = false;
        bool no_cache = false;
        bool flip_x = false;
        bool flip_y = false;
        double lx0 = 0.0;
        double ly0 = 0.0;
        double lw = 0.0;
        double lh = 0.0;
        double footprint_x = 0.0;
        double footprint_y = 0.0;
        // Adjacent-level blend: when `level` is coarser than the view needs, the
        // next finer level is mixed in with `blend_weight` (0..1). `blend_level
        // == level` means no blend.
        uint32_t blend_level = 0;
        double blend_weight = 0.0;
        double bx0 = 0.0;
        double by0 = 0.0;
        double bw = 0.0;
        double bh = 0.0;
    };

    IvpStatus PlanView(const Source& source, const IvpLoadViewRequest& request,
        ViewPlan& plan, std::string& error);

    // `pool` may be null (tests, no-GPU builds): tile misses and the sampling
    // pass are then run inline. With a pool the misses fan out and the output
    // rows are split into disjoint bands on that same pool, so the returned
    // pixels are independent of the worker count.
    //
    // Pixels go straight into the host buffer (`dst`, `dst_stride` bytes per row,
    // at least `out_width * bpp`). That buffer is normally the shared arena, so
    // the plugin never allocates or copies a second viewport-sized image.
    //
    // `superseded` reports that a newer host gesture replaced this view: pending
    // tiles are dropped and the frame comes back as `IVP_LOAD_INFO_PARTIAL`
    // instead of holding the pool for a result nobody will show. Rows after the
    // cut are zero-filled so a partial frame never exposes stale arena content.
    IvpStatus RenderView(Source& source, const ViewPlan& plan, ThreadPool* pool,
        uint8_t* dst, size_t dst_stride, IvpLoadViewInfo& info,
        const std::function<bool()>& cancelled,
        const std::function<bool()>& superseded, std::string& error);

    // Convenience wrapper for callers that keep pixels in a vector (tests): sizes
    // `pixels` to the viewport and renders through the pointer form above.
    IvpStatus RenderView(Source& source, const ViewPlan& plan, ThreadPool* pool,
        std::vector<uint8_t>& pixels, IvpLoadViewInfo& info,
        const std::function<bool()>& cancelled,
        const std::function<bool()>& superseded, std::string& error);
} // namespace imageloader

#endif // IMAGELOADER_VIEW_RENDERER_H
