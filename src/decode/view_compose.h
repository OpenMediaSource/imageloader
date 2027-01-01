#ifndef IMAGELOADER_VIEW_COMPOSE_H
#define IMAGELOADER_VIEW_COMPOSE_H

// GPU half of the viewport sampler (design §8.4): the sampling kernels that
// RenderView performs per output pixel -- NEAREST and BILINEAR -- run as one
// compute dispatch over a texture atlas of the level region the view touches,
// then read back into the caller's frame.
//
// Why this module owns its own device: the pass has to work on a machine that
// decodes nothing on the GPU -- a card with no decoder profile at all, which is
// exactly the development laptop -- so it cannot ride GpuContext, whose devices
// exist only to serve video decode (they carry ID3D12VideoDevice, unavailable
// without a decode profile). This module is therefore a headless render device
// of its own, created on first use, dropped on device loss and re-created on the
// next frame.
//
// What it claims is narrow on purpose: NEAREST, BILINEAR and AREA only, RGBA8
// tiles into an RGBA8 frame, one level, no adjacent-level blend. NEAREST is a
// pure texel copy, so its output is asserted byte-identical to the CPU path.
// BILINEAR is SampleGrid's four-tap alpha-weighted kernel, re-done in the shader
// because a hardware sampler does not divide by Sum(w*a) and disagrees wherever
// tiles are transparent; it is bit-exact wherever the sample lands on a texel
// centre (the 1:1 pan, which is what AUTO picks bilinear for) and within one code
// value elsewhere, the residue of double on the CPU against float on the GPU.
// AREA is SampleArea's weighted box for shrinking, including its covered-fraction
// alpha, and it carries a second gate: the CPU only takes the box path for a
// footprint wider than one pixel and no wider than 32 taps, so the pass must
// reject every other shape rather than compute a box the CPU would not have.
//
// And it is opt-in by measurement, not by default: a 1:1 4K view costs two
// transfers (33 MB up, 33 MB back) that the CPU kernel never pays, so the pass
// only wins once the CPU kernel is slower than moving those bytes. WorthIt() is
// that test, per filter; the numbers come from the standalone probe recorded in
// §8.4.1.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace imageloader
{
    namespace view_compose
    {
        // One level-space rectangle of owned pixels: a materialised tile.
        struct TileRef
        {
            const uint8_t* pixels = nullptr;
            uint32_t stride = 0;
            uint32_t x = 0;  // level-space origin
            uint32_t y = 0;
            uint32_t width = 0;
            uint32_t height = 0;
        };

        struct Request
        {
            uint32_t level_width = 0;
            uint32_t level_height = 0;
            uint32_t out_width = 0;
            uint32_t out_height = 0;
            // The atlas rectangle: tile-aligned and inside the level. lx0/ly0
            // are rebased onto it by the module, and an output pixel whose
            // sample lands outside it is written as transparent black, which is
            // what the CPU kernel does when its grid lookup misses.
            uint32_t region_x = 0;
            uint32_t region_y = 0;
            uint32_t region_width = 0;
            uint32_t region_height = 0;
            double lx0 = 0.0;
            double ly0 = 0.0;
            double lw = 0.0;
            double lh = 0.0;
            uint32_t filter = 0;      // IVP_LOAD_FILTER_*: NEAREST, BILINEAR, AREA
            // Source pixels per output pixel, for the AREA box. The other two
            // kernels ignore it.
            double fw_x = 1.0;
            double fw_y = 1.0;
            uint32_t rotation = 0;    // 0 / 90 / 180 / 270
            bool flip_x = false;
            bool flip_y = false;
            uint32_t out_format = 0;  // IVP_FORMAT_RGBA8 only
            uint32_t tile_format = 0; // IVP_FORMAT_RGBA8 only
            size_t dst_stride = 0;    // the frame's row pitch, >= out_width * 4
        };

        struct Stats
        {
            uint64_t frames = 0;
            uint64_t fallbacks = 0;
            // What the device holds at rest: atlas + target + upload + read-back.
            uint64_t atlas_bytes = 0;
            uint64_t total_us = 0;
            std::string error;
        };

        // Build + env switch: a CPU build answers false without touching D3D, and
        // `IMAGELOADER_D3D12_GPU_VIEW=0` opts a D3D build out of the pass.
        bool Enabled();

        // Whether this request is a shape the shader reproduces and whose atlas
        // fits `IMAGELOADER_D3D12_GPU_VIEW_MAX_MB` (default 256 MiB). A `reason`
        // out-parameter exists for the trace line, not for control flow.
        bool Supported(const Request& request, std::string* reason = nullptr);

        // The measurement: the CPU kernel's estimated tap cost against the bytes
        // this pass must move. Conservative on purpose -- it would rather lose a
        // frame it could have won than take a frame that comes out slower.
        bool WorthIt(const Request& request, uint64_t covered_bytes);

        // One frame. On true, `dst` is filled completely (every output pixel,
        // including the transparent black outside any covered tile). On false,
        // `dst` was not touched and the caller must run the CPU kernel; a failure
        // here is never an error the caller reports, only a fallback.
        bool Compose(const Request& request, const std::vector<TileRef>& tiles,
            uint8_t* dst, std::string& error);

        Stats GetStats();

        // Drops the device so the next frame creates it again. Tests use it to
        // exercise the no-adapter and device-lost paths; nothing else should.
        void Reset();
    }
}

#endif
