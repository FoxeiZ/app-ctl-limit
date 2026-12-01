#ifndef ZYGISK_THROTTLER_TEXTURE_MATH_HPP
#define ZYGISK_THROTTLER_TEXTURE_MATH_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace throttler::texture_math {

constexpr uint32_t kGlRgb = 0x1907;
constexpr uint32_t kGlRgba = 0x1908;
constexpr int32_t kGlRgba4 = 0x8056;
constexpr int32_t kGlRgb565 = 0x8D62;

inline size_t aligned_row_bytes(int width, int bytes_per_pixel, int alignment) {
    size_t raw = static_cast<size_t>(width) * static_cast<size_t>(bytes_per_pixel);
    if (alignment <= 1)
        return raw;
    size_t align = static_cast<size_t>(alignment);
    return ((raw + align - 1) / align) * align;
}

inline void compute_texture_target_dims(int32_t width, int32_t height, int32_t level,
                                        uint8_t downscale_factor, uint32_t max_dimension,
                                        int32_t &out_w, int32_t &out_h) {
    int32_t target_w = width;
    int32_t target_h = height;

    if (downscale_factor > 1) {
        target_w = std::max(1, static_cast<int>(width / downscale_factor));
        target_h = std::max(1, static_cast<int>(height / downscale_factor));
    }

    if (max_dimension > 0) {
        int32_t level_max = std::max(1, static_cast<int32_t>(max_dimension >> std::min(level, 15)));
        while (target_w > level_max || target_h > level_max) {
            target_w = std::max(1, target_w / 2);
            target_h = std::max(1, target_h / 2);
        }
    }

    out_w = target_w;
    out_h = target_h;
}

inline int32_t resolve_16bit_internalformat(int32_t orig_internalformat, uint32_t format) {
    // preserve unsized internalformats for GLES 2.0 compatibility
    if (orig_internalformat == static_cast<int32_t>(format)) {
        return orig_internalformat;
    }
    return (format == kGlRgba) ? kGlRgba4 : kGlRgb565;
}

inline void downsample_pixels(const uint8_t *src, int src_w, int src_h, int channels,
                              int unpack_align, uint8_t *dst, int dst_w, int dst_h) {
    size_t src_stride = aligned_row_bytes(src_w, channels, unpack_align);
    size_t dst_stride = aligned_row_bytes(dst_w, channels, unpack_align);
    for (int y = 0; y < dst_h; ++y) {
        int sy = (y * src_h) / dst_h;
        const uint8_t *src_row = src + static_cast<size_t>(sy) * src_stride;
        uint8_t *dst_row = dst + static_cast<size_t>(y) * dst_stride;
        for (int x = 0; x < dst_w; ++x) {
            int sx = (x * src_w) / dst_w;
            const uint8_t *src_pixel = src_row + static_cast<size_t>(sx * channels);
            uint8_t *dst_pixel = dst_row + static_cast<size_t>(x * channels);
            for (int c = 0; c < channels; ++c) {
                dst_pixel[c] = src_pixel[c];
            }
        }
    }
}

inline void convert_rgba8888_to_rgba4444(const uint8_t *src, int w, int h, int unpack_align, uint8_t *dst) {
    size_t src_stride = aligned_row_bytes(w, 4, unpack_align);
    size_t dst_stride = aligned_row_bytes(w, 2, unpack_align);
    for (int y = 0; y < h; ++y) {
        const uint8_t *src_row = src + static_cast<size_t>(y) * src_stride;
        auto *dst_row = reinterpret_cast<uint16_t *>(dst + static_cast<size_t>(y) * dst_stride);
        for (int x = 0; x < w; ++x) {
            uint8_t r = src_row[x * 4 + 0];
            uint8_t g = src_row[x * 4 + 1];
            uint8_t b = src_row[x * 4 + 2];
            uint8_t a = src_row[x * 4 + 3];
            dst_row[x] = static_cast<uint16_t>(((r >> 4) << 12) | ((g >> 4) << 8) | ((b >> 4) << 4) | (a >> 4));
        }
    }
}

inline void convert_rgb888_to_rgb565(const uint8_t *src, int w, int h, int unpack_align, uint8_t *dst) {
    size_t src_stride = aligned_row_bytes(w, 3, unpack_align);
    size_t dst_stride = aligned_row_bytes(w, 2, unpack_align);
    for (int y = 0; y < h; ++y) {
        const uint8_t *src_row = src + static_cast<size_t>(y) * src_stride;
        auto *dst_row = reinterpret_cast<uint16_t *>(dst + static_cast<size_t>(y) * dst_stride);
        for (int x = 0; x < w; ++x) {
            uint8_t r = src_row[x * 3 + 0];
            uint8_t g = src_row[x * 3 + 1];
            uint8_t b = src_row[x * 3 + 2];
            dst_row[x] = static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
}

inline void downsample_and_convert_rgba4444(const uint8_t *src, int src_w, int src_h,
                                            int unpack_align, uint8_t *dst, int dst_w, int dst_h) {
    size_t src_stride = aligned_row_bytes(src_w, 4, unpack_align);
    size_t dst_stride = aligned_row_bytes(dst_w, 2, unpack_align);
    for (int y = 0; y < dst_h; ++y) {
        int sy = (y * src_h) / dst_h;
        const uint8_t *src_row = src + static_cast<size_t>(sy) * src_stride;
        auto *dst_row = reinterpret_cast<uint16_t *>(dst + static_cast<size_t>(y) * dst_stride);
        for (int x = 0; x < dst_w; ++x) {
            int sx = (x * src_w) / dst_w;
            uint8_t r = src_row[sx * 4 + 0];
            uint8_t g = src_row[sx * 4 + 1];
            uint8_t b = src_row[sx * 4 + 2];
            uint8_t a = src_row[sx * 4 + 3];
            dst_row[x] = static_cast<uint16_t>(((r >> 4) << 12) | ((g >> 4) << 8) | ((b >> 4) << 4) | (a >> 4));
        }
    }
}

inline void downsample_and_convert_rgb565(const uint8_t *src, int src_w, int src_h,
                                          int unpack_align, uint8_t *dst, int dst_w, int dst_h) {
    size_t src_stride = aligned_row_bytes(src_w, 3, unpack_align);
    size_t dst_stride = aligned_row_bytes(dst_w, 2, unpack_align);
    for (int y = 0; y < dst_h; ++y) {
        int sy = (y * src_h) / dst_h;
        const uint8_t *src_row = src + static_cast<size_t>(sy) * src_stride;
        auto *dst_row = reinterpret_cast<uint16_t *>(dst + static_cast<size_t>(y) * dst_stride);
        for (int x = 0; x < dst_w; ++x) {
            int sx = (x * src_w) / dst_w;
            uint8_t r = src_row[sx * 3 + 0];
            uint8_t g = src_row[sx * 3 + 1];
            uint8_t b = src_row[sx * 3 + 2];
            dst_row[x] = static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
}

} // namespace throttler::texture_math

#endif
