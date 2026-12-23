// ImageLoader plugin entry point: implements imageplugin/plugin.h (ABI v1).
//
// The host loads this DLL through ivplugin-host. Loading is not one of the SDK's
// nine standard opcodes (they all transform a frame that is already in a
// buffer), so the plugin advertises IVP_CAP_VENDOR and serves the
// IVP_LOAD_* opcodes of include/imageloader/loader_contract.h. Every request is
// forwarded to the session; the session owns the handle table and, once the
// decoders land, the tile cache and viewport pipeline.
//
// There is deliberately no license gate yet: docs/design.md leaves the license
// question open ("待定" in README), and the imagegl-plugin gate needs a magic
// string plus a key pair of its own. Adding it later is a POST_BUILD signing
// step and one call in PluginInvoke, not a structural change.

#include <cstring>
#include <new>

#include "imageplugin/plugin.h"
#include "imageloader/loader_contract.h"
#include "loader_contract_names.h"
#include "loader_session.h"

namespace
{
    // Name and version are informational: the host's manifest entry ID is a
    // configuration choice, and the sandbox only compares the ABI version.
    const IvpPluginInfo kInfo = {
        sizeof(IvpPluginInfo),
        IVP_PLUGIN_ABI_VERSION,
        static_cast<uint32_t>(IVP_CAP_VENDOR),
        0,
        "imageviewer.loader",
        "0.1.0"
    };

    const IvpPluginInfo* PluginInfo(void)
    {
        return &kInfo;
    }

    IvpStatus PluginCreate(void** outInstance)
    {
        if (outInstance == nullptr)
            return IVP_STATUS_INVALID_ARGUMENT;
        // A failed allocation must not throw across the C boundary.
        auto* session = new (std::nothrow) imageloader::Session();
        if (session == nullptr)
            return IVP_STATUS_OUT_OF_MEMORY;
        *outInstance = session;
        return IVP_STATUS_OK;
    }

    void PluginDestroy(void* instance)
    {
        delete static_cast<imageloader::Session*>(instance);
    }

    IvpStatus PluginInvoke(void* instance, const IvpInvokeRequest* request,
        IvpInvokeResponse* response)
    {
        if (instance == nullptr || request == nullptr || response == nullptr)
            return IVP_STATUS_NO_INSTANCE;

        // Both sides pin one SDK, but a struct_size mismatch still has to fail
        // loudly instead of reading past the caller's layout.
        if (request->struct_size < sizeof(IvpInvokeRequest) ||
            response->struct_size < sizeof(IvpInvokeResponse))
        {
            response->status = static_cast<uint32_t>(IVP_STATUS_INVALID_ARGUMENT);
            std::strncpy(response->error_text, "struct_size is too small",
                IVP_MAX_ERROR_TEXT - 1);
            response->error_text[IVP_MAX_ERROR_TEXT - 1] = '\0';
            return IVP_STATUS_INVALID_ARGUMENT;
        }

        auto* session = static_cast<imageloader::Session*>(instance);
        if (!imageloader::IsSupportedOpcode(request->opcode))
        {
            // Standard ops belong to the other plugins; this one only answers
            // its own vendor range.
            response->status = static_cast<uint32_t>(IVP_STATUS_UNSUPPORTED);
            std::strncpy(response->error_text,
                "imageloader serves IVP_LOAD_* vendor opcodes only",
                IVP_MAX_ERROR_TEXT - 1);
            response->error_text[IVP_MAX_ERROR_TEXT - 1] = '\0';
            return IVP_STATUS_UNSUPPORTED;
        }

        return session->Dispatch(*request, *response);
    }

    void PluginCancel(void* instance, uint32_t requestId)
    {
        if (instance == nullptr)
            return;
        static_cast<imageloader::Session*>(instance)->Cancel(requestId);
    }

    const char* PluginLastError(void* instance)
    {
        if (instance == nullptr)
            return "";
        return static_cast<imageloader::Session*>(instance)->LastError();
    }

    const IvpPluginApi kApi = {
        sizeof(IvpPluginApi),
        IVP_PLUGIN_ABI_VERSION,
        PluginInfo,
        PluginCreate,
        PluginDestroy,
        PluginInvoke,
        PluginCancel,
        PluginLastError
    };
} // namespace

extern "C" IVP_PLUGIN_EXPORT const IvpPluginApi* ivPluginGetApiV1(
    uint32_t hostAbiVersion)
{
    if (hostAbiVersion < IVP_PLUGIN_ABI_VERSION)
        return nullptr;
    return &kApi;
}
