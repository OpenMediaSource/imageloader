#include "loader_contract_names.h"

#include "imageloader/loader_contract.h"

namespace imageloader
{
    const char* OpCodeName(uint32_t opcode)
    {
        switch (opcode)
        {
        case IVP_LOAD_PROBE: return "PROBE";
        case IVP_LOAD_OPEN: return "OPEN";
        case IVP_LOAD_INFO: return "INFO";
        case IVP_LOAD_READ_TILE: return "READ_TILE";
        case IVP_LOAD_PREFETCH: return "PREFETCH";
        case IVP_LOAD_CLOSE: return "CLOSE";
        case IVP_LOAD_READ_VIEW: return "READ_VIEW";
        case IVP_LOAD_SET_BUDGET: return "SET_BUDGET";
        default: return nullptr;
        }
    }

    const char* ConfigKindName(uint32_t kind)
    {
        switch (kind)
        {
        case IVP_LOAD_CONFIG_PROBE: return "IVP_LOAD_CONFIG_PROBE";
        case IVP_LOAD_CONFIG_OPEN: return "IVP_LOAD_CONFIG_OPEN";
        case IVP_LOAD_CONFIG_INFO: return "IVP_LOAD_CONFIG_INFO";
        case IVP_LOAD_CONFIG_READ_TILE: return "IVP_LOAD_CONFIG_READ_TILE";
        case IVP_LOAD_CONFIG_PREFETCH: return "IVP_LOAD_CONFIG_PREFETCH";
        case IVP_LOAD_CONFIG_CLOSE: return "IVP_LOAD_CONFIG_CLOSE";
        case IVP_LOAD_CONFIG_READ_VIEW: return "IVP_LOAD_CONFIG_READ_VIEW";
        case IVP_LOAD_CONFIG_SET_BUDGET: return "IVP_LOAD_CONFIG_SET_BUDGET";
        default: return nullptr;
        }
    }

    bool IsSupportedOpcode(uint32_t opcode)
    {
        return opcode >= IVP_LOAD_PROBE && opcode <= IVP_LOAD_SET_BUDGET;
    }
} // namespace imageloader
