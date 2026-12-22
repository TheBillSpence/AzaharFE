// Copyright 2026 AzaharFE contributors
// Licensed under GPLv3 or any later version.
#pragma once

namespace Vulkan {
// Only fuse opaque, disjoint rectangles. Ordering of the two instances is
// immaterial in this case, including when the user swaps the screens.
template <class Layout>
bool CanPairScreens(const Layout& layout) {
    const auto& a = layout.top_screen;
    const auto& b = layout.bottom_screen;
    return layout.top_screen_enabled && layout.bottom_screen_enabled &&
           !layout.additional_screen_enabled && layout.top_opacity == 1 &&
           layout.bottom_opacity == 1 && a.right > a.left && a.bottom > a.top && b.right > b.left &&
           b.bottom > b.top &&
           (a.right <= b.left || b.right <= a.left || a.bottom <= b.top || b.bottom <= a.top);
}
} // namespace Vulkan
