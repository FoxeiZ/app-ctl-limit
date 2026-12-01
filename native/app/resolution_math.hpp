#ifndef ZYGISK_THROTTLER_RESOLUTION_MATH_HPP
#define ZYGISK_THROTTLER_RESOLUTION_MATH_HPP

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace throttler::resolution_math {

inline bool is_main_surface_dimension(int32_t queried, int32_t orig_dim, int32_t scaled_dim) {
    if (orig_dim <= 0)
        return true;
    // do not spoof small offscreen Pbuffers or secondary UI windows with the main display size
    if (scaled_dim > 0 && std::abs(queried - scaled_dim) <= 4)
        return true;
    return queried >= (orig_dim / 2);
}

inline int32_t compute_scaled_dim(bool enabled, float scale, int32_t fixed_dim,
                                  int32_t queried, int32_t orig_dim, int32_t scaled_dim) {
    if (!enabled)
        return queried;
    if (queried > 0 && !is_main_surface_dimension(queried, orig_dim, scaled_dim)) {
        return queried;
    }
    if (fixed_dim > 0)
        return fixed_dim;
    int32_t base = (orig_dim > 0) ? orig_dim : queried;
    if (base > 0 && scale > 0.05f && scale <= 1.0f) {
        return std::max(2, static_cast<int32_t>(base * scale)) & ~1;
    }
    return base;
}

inline bool should_upscale_viewport(int32_t src_w, int32_t src_h, int32_t surf_w, int32_t surf_h) {
    if (src_w <= 0 || src_h <= 0 || surf_w <= 0 || surf_h <= 0)
        return false;
    if (src_w > surf_w || src_h > surf_h)
        return false;
    return src_w < surf_w || src_h < surf_h;
}

} // namespace throttler::resolution_math

#endif
