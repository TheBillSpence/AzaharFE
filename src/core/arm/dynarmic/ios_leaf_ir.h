// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

#include <cstdint>

namespace Dynarmic::A32 {
class IREmitter;
struct UserCallbacks;
} // namespace Dynarmic::A32

namespace Core::NativeLeaf {
// page is the directly mapped, ordinary 4 KiB page containing pc.
unsigned Emit(Dynarmic::A32::IREmitter& ir, Dynarmic::A32::UserCallbacks& callbacks,
              std::uint32_t pc, const std::uint8_t* page);
} // namespace Core::NativeLeaf
