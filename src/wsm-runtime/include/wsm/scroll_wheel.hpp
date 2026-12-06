#pragma once

#include <cmath>
#include <limits>

namespace wsm::runtime {

// The QEMU USB tablet reports vertical wheel clicks. Carry sub-click touchpad
// motion across callbacks while preserving three clicks per full wheel unit.
class ScrollWheel {
public:
    int consume(float delta_y) {
        const double total = remainder_ + 3.0 * delta_y;
        if (!std::isfinite(total) || std::abs(total) > std::numeric_limits<int>::max()) return 0;
        const int clicks = static_cast<int>(total);
        remainder_ = total - clicks;
        return clicks;
    }

private:
    double remainder_ = 0;
};

} // namespace wsm::runtime
