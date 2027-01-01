// Pins the numbering the host will call. Runs without a GPU, a source file or a
// sandbox process: it only checks that the contract header and the handshake
// agree, which is the one thing a wrong edit here would break silently at
// runtime instead of at build time.

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "imageplugin/plugin.h"
#include "imageloader/loader_contract.h"
#include "loader_contract_names.h"

namespace
{
    int g_failures = 0;

    void Check(bool condition, const char* what)
    {
        if (condition)
            return;
        std::printf("FAIL %s\n", what);
        ++g_failures;
    }
} // namespace

int main()
{
    using namespace imageloader;

    // The vendor opcodes are a contiguous block starting right after the base;
    // a gap would make IsSupportedOpcode() a lie.
    Check(IVP_LOAD_PROBE == IVP_OP_VENDOR_BASE + 1, "PROBE is vendor base + 1");
    Check(IVP_LOAD_SET_BUDGET == IVP_LOAD_PROBE + 7, "eight contiguous opcodes");
    Check(IsSupportedOpcode(IVP_LOAD_PROBE), "PROBE is supported");
    Check(IsSupportedOpcode(IVP_LOAD_READ_VIEW), "READ_VIEW is supported");
    Check(IsSupportedOpcode(IVP_LOAD_SET_BUDGET), "SET_BUDGET is supported");
    Check(!IsSupportedOpcode(IVP_OP_SCALE), "standard ops are not served here");
    Check(!IsSupportedOpcode(IVP_LOAD_SET_BUDGET + 1), "past the last opcode");

    // Config kinds mirror the opcodes one to one.
    Check(IVP_LOAD_CONFIG_SET_BUDGET == IVP_LOAD_CONFIG_PROBE + 7, "config kinds mirror opcodes");
    for (uint32_t i = 0; i < 8; ++i)
    {
        const uint32_t opcode = IVP_LOAD_PROBE + i;
        const uint32_t kind = IVP_LOAD_CONFIG_PROBE + i;
        Check(OpCodeName(opcode) != nullptr, "every opcode has a name");
        Check(ConfigKindName(kind) != nullptr, "every config kind has a name");
    }

    // Names must be unique: they end up in error_text and in host logs.
    for (uint32_t i = 0; i < 8; ++i)
    {
        for (uint32_t j = i + 1; j < 8; ++j)
        {
            Check(std::strcmp(OpCodeName(IVP_LOAD_PROBE + i),
                      OpCodeName(IVP_LOAD_PROBE + j)) != 0,
                "opcode names are unique");
        }
    }

    Check(IVP_LOAD_CONTRACT_VERSION == 4, "contract version is 4");
    Check(std::strcmp(IVP_LOAD_PRODUCT, "imageloader-plugin") == 0, "product tag");

    // Host budgets travel in append-only structs; the sizes are part of the wire
    // layout, so a field added without a version bump shows up here first.
    Check(sizeof(IvpLoadOpenRequest) == 24, "OPEN request stays 24 bytes");
    Check(sizeof(IvpLoadBudgetRequest) == 32, "budget request stays 32 bytes");
    Check(sizeof(IvpLoadInstanceDesc) == 136, "instance desc grew by the peak fields");

    // The handshake cannot express these bits through IVP_CAP_BIT(), so the
    // plugin must advertise IVP_CAP_VENDOR and nothing else.
    Check((IVP_CAP_VENDOR & IVP_CAP_FORMAT_CONVERT) == 0, "vendor bit does not collide");
    Check(IVP_LOAD_CAP_VIEW_SAMPLE != IVP_LOAD_CAP_SHARED_OUTPUT, "view caps are distinct bits");
    Check(IVP_LOAD_CAP_HOST_BUDGET == (IVP_LOAD_CAP_NATIVE_PYRAMID << 1),
        "host budget is the next capability bit");

    if (g_failures == 0)
        std::printf("imageloader contract test: OK\n");
    else
        std::printf("imageloader contract test: %d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
