#pragma once

namespace pm {

// Shares of the kernel's initial system memory limit on a shared-pool board.
// Dedicated application and applet pools use the sizes reported by the kernel.
inline constexpr unsigned SharedApplicationMemoryPercent = 0;
inline constexpr unsigned SharedAppletMemoryPercent = 0;
static_assert(SharedApplicationMemoryPercent + SharedAppletMemoryPercent <= 100);

}
