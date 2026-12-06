// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

namespace Pica::Shader::Generator {

// Unknown operations retain all operands for compatibility with diagnostics.
template <typename Operation>
constexpr unsigned TevOperandCount(Operation operation) {
    switch (operation) {
    case Operation::Replace:
        return 1;
    case Operation::Modulate:
    case Operation::Add:
    case Operation::AddSigned:
    case Operation::Subtract:
    case Operation::Dot3_RGB:
    case Operation::Dot3_RGBA:
        return 2;
    default:
        return 3;
    }
}

} // namespace Pica::Shader::Generator
