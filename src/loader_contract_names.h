#ifndef IMAGELOADER_LOADER_CONTRACT_NAMES_H
#define IMAGELOADER_LOADER_CONTRACT_NAMES_H

#include <cstdint>

namespace imageloader
{
    // Human-readable name for an IVP_LOAD_* opcode, or nullptr when the opcode
    // is not part of this contract. Used for error_text and by the contract
    // test, so diagnostics and tests never disagree on the spelling.
    const char* OpCodeName(uint32_t opcode);

    // Human-readable name for an IVP_LOAD_CONFIG_* kind, or nullptr.
    const char* ConfigKindName(uint32_t kind);

    // True when the opcode is one of the vendor opcodes this plugin serves.
    bool IsSupportedOpcode(uint32_t opcode);
} // namespace imageloader

#endif // IMAGELOADER_LOADER_CONTRACT_NAMES_H
