#ifndef IMAGELOADER_LOADER_CONTRACT_H
#define IMAGELOADER_LOADER_CONTRACT_H

// ImageLoader plugin - vendor-space extension of the ImagePluginSDK contract.
//
// The SDK's nine standard opcodes all mean "a full frame is already in a
// buffer, transform it once"; none of them carry "read a block by coordinate"
// or "sample a viewport from a data source". Loading therefore lives in the
// vendor space (docs/design.md section 4), which keeps the plugin inside
// IVP_PLUGIN_ABI_VERSION 1 and keeps the single exported symbol
// ivPluginGetApiV1.
//
// This header intentionally publishes numbering only. The request/response
// structs of docs/design.md section 4.3 land with the operations that use them,
// so the two can never drift apart silently.

#include "imageplugin/types.h"

#ifdef __cplusplus
extern "C" {
#endif

// Version of this vendor contract. 1 was the initial draft; 2 adds
// IVP_LOAD_READ_VIEW, the hardware-backend report and the viewport metadata.
// Append-only: fields and opcodes may be added, never reordered or removed.
#define IVP_LOAD_CONTRACT_VERSION 2u

// Product tag a license for this plugin carries. Kept here so the issuance and
// runtime sides cannot disagree on the spelling.
#define IVP_LOAD_PRODUCT "imageloader-plugin"

// Vendor opcodes. The host sends these as IVP_OP_VENDOR_BASE + n; the plugin
// advertises IVP_CAP_VENDOR in the handshake because IVP_CAP_BIT() cannot
// express an opcode above 32. The concrete set is reported by IVP_LOAD_INFO
// through contract_version and capability bits below.
enum
{
    // Reads the header and index only; never decodes pixels.
    IVP_LOAD_PROBE = IVP_OP_VENDOR_BASE + 1,
    // Opens a data source, builds the tile index and picks decoder backends.
    IVP_LOAD_OPEN = IVP_OP_VENDOR_BASE + 2,
    // Reports handle capabilities, active backend, statistics and cache state.
    IVP_LOAD_INFO = IVP_OP_VENDOR_BASE + 3,
    // Decodes one raw tile. Kept for tests and CPU fallback paths.
    IVP_LOAD_READ_TILE = IVP_OP_VENDOR_BASE + 4,
    // Prefetch hint; returns no pixels.
    IVP_LOAD_PREFETCH = IVP_OP_VENDOR_BASE + 5,
    // Releases the handle, its GPU resources and cached tiles.
    IVP_LOAD_CLOSE = IVP_OP_VENDOR_BASE + 6,
    // Selects a pyramid level, samples and scales, and returns one viewport
    // image at the requested display size. This is the normal viewing path.
    IVP_LOAD_READ_VIEW = IVP_OP_VENDOR_BASE + 7
};

// Configuration kinds, one per opcode. PROBE and OPEN take their path from
// buffer [0] instead of the config blob, because IvpConfigBlob.data points into
// host memory in-process but is a payload offset on the wire.
enum
{
    IVP_LOAD_CONFIG_PROBE = IVP_CONFIG_VENDOR_BASE + 1,
    IVP_LOAD_CONFIG_OPEN = IVP_CONFIG_VENDOR_BASE + 2,
    IVP_LOAD_CONFIG_INFO = IVP_CONFIG_VENDOR_BASE + 3,
    IVP_LOAD_CONFIG_READ_TILE = IVP_CONFIG_VENDOR_BASE + 4,
    IVP_LOAD_CONFIG_PREFETCH = IVP_CONFIG_VENDOR_BASE + 5,
    IVP_LOAD_CONFIG_CLOSE = IVP_CONFIG_VENDOR_BASE + 6,
    IVP_LOAD_CONFIG_READ_VIEW = IVP_CONFIG_VENDOR_BASE + 7
};

// Capability bits reported inside IVP_LOAD_INFO. These describe what the
// implementation can do, not which opcodes exist; opcode presence follows from
// contract_version.
enum
{
    // READ_VIEW can select a level, sample and scale in one call.
    IVP_LOAD_CAP_VIEW_SAMPLE = 1u << 0,
    // Outputs may be written into a host-provided shared arena.
    IVP_LOAD_CAP_SHARED_OUTPUT = 1u << 1,
    // At least one hardware decode backend is available in this process.
    IVP_LOAD_CAP_HARDWARE_DECODE = 1u << 2,
    // Need only IVP_FORMAT_BYTES: at least one decoder reports progress or
    // intermediate tiles before the full viewport is ready.
    IVP_LOAD_CAP_PROGRESSIVE = 1u << 3,
    // The source provides a native pyramid, so READ_VIEW can pick a coarse
    // level instead of downsampling level 0.
    IVP_LOAD_CAP_NATIVE_PYRAMID = 1u << 4
};

#ifdef __cplusplus
} // extern "C"
#endif

#endif // IMAGELOADER_LOADER_CONTRACT_H
