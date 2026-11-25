#include "texture_controller.hpp"
#include "hook_registry.hpp"

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <android/log.h>
#include <atomic>
#include <cstring>
#include <dlfcn.h>
#include <vector>

#define TAG "ZygiskThrottlerTexture"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

namespace {

using TexImage2DFn = void (*)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
using GlGetIntegervFn = void (*)(GLenum, GLint *);
using GlGetStringFn = const GLubyte *(*)(GLenum);

TexImage2DFn orig_gles2_glTexImage2D = nullptr;
TexImage2DFn orig_gles3_glTexImage2D = nullptr;
TexImage2DFn orig_gles1_glTexImage2D = nullptr;
std::atomic<GlGetIntegervFn> s_glGetIntegerv { nullptr };
std::atomic<GlGetStringFn> s_glGetString { nullptr };

size_t aligned_row_bytes(int width, int bytes_per_pixel, int alignment) {
    size_t raw = static_cast<size_t>(width) * static_cast<size_t>(bytes_per_pixel);
    if (alignment <= 1)
        return raw;
    size_t align = static_cast<size_t>(alignment);
    return ((raw + align - 1) / align) * align;
}

void downsample_pixels(const uint8_t *src, int src_w, int src_h, int channels,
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

void convert_rgba8888_to_rgba4444(const uint8_t *src, int w, int h, int unpack_align, uint8_t *dst) {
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

void convert_rgb888_to_rgb565(const uint8_t *src, int w, int h, int unpack_align, uint8_t *dst) {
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

void downsample_and_convert_rgba4444(const uint8_t *src, int src_w, int src_h,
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

void downsample_and_convert_rgb565(const uint8_t *src, int src_w, int src_h,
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

bool is_gles3_context(GlGetStringFn get_string_fn) {
    if (!get_string_fn)
        return false;
    const char *ver = reinterpret_cast<const char *>(get_string_fn(GL_VERSION));
    return ver && strstr(ver, "OpenGL ES 3.") != nullptr;
}

bool has_non_standard_unpack_state(int &out_align) {
    out_align = 4;
    GlGetIntegervFn get_int = s_glGetIntegerv.load(std::memory_order_acquire);
    GlGetStringFn get_str = s_glGetString.load(std::memory_order_acquire);
    if (!get_int || !get_str) {
        void *gles = dlopen("libGLESv2.so", RTLD_NOW | RTLD_NOLOAD);
        if (gles) {
            if (!get_int) {
                get_int = reinterpret_cast<GlGetIntegervFn>(dlsym(gles, "glGetIntegerv"));
                if (get_int)
                    s_glGetIntegerv.store(get_int, std::memory_order_release);
            }
            if (!get_str) {
                get_str = reinterpret_cast<GlGetStringFn>(dlsym(gles, "glGetString"));
                if (get_str)
                    s_glGetString.store(get_str, std::memory_order_release);
            }
            dlclose(gles);
        }
    }
    if (!get_int)
        return false;

    // only query ES 3.0 unpack state on ES 3.0+ contexts so ES 2.0 does not get GL_INVALID_ENUM
    if (is_gles3_context(get_str)) {
        GLint pbo = 0;
        get_int(GL_PIXEL_UNPACK_BUFFER_BINDING, &pbo);
        if (pbo != 0) {
            // pixels is a GPU buffer offset, not a CPU pointer; never dereference
            return true;
        }

        GLint row_len = 0;
        get_int(GL_UNPACK_ROW_LENGTH, &row_len);
        if (row_len != 0) {
            return true;
        }

        GLint skip_pixels = 0;
        get_int(GL_UNPACK_SKIP_PIXELS, &skip_pixels);
        if (skip_pixels != 0) {
            return true;
        }

        GLint skip_rows = 0;
        get_int(GL_UNPACK_SKIP_ROWS, &skip_rows);
        if (skip_rows != 0) {
            return true;
        }
    }

    GLint align = 4;
    get_int(GL_UNPACK_ALIGNMENT, &align);
    if (align == 1 || align == 2 || align == 4 || align == 8) {
        out_align = align;
    }
    return false;
}

GLint resolve_16bit_internalformat(GLint orig_internalformat, GLenum format) {
    // preserve unsized internalformats for GLES 2.0 compatibility
    if (orig_internalformat == static_cast<GLint>(format)) {
        return orig_internalformat;
    }
    return (format == GL_RGBA) ? GL_RGBA4 : GL_RGB565;
}

void handle_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                         GLsizei width, GLsizei height, GLint border,
                         GLenum format, GLenum type, const void *pixels,
                         TexImage2DFn orig_fn) {
    if (!orig_fn)
        return;

    const auto &cfg = TextureController::instance().get_config();
    if (!cfg.enabled || width <= 0 || height <= 0 || level < 0) {
        orig_fn(target, level, internalformat, width, height, border, format, type, pixels);
        return;
    }

    // never resize null-pixel allocations (covers PBO offset 0, FBO attachments, and glTexSubImage2D atlases)
    if (!pixels) {
        orig_fn(target, level, internalformat, width, height, border, format, type, nullptr);
        return;
    }

    GLsizei target_w = width;
    GLsizei target_h = height;

    if (cfg.downscale_factor > 1) {
        target_w = std::max(1, static_cast<int>(width / cfg.downscale_factor));
        target_h = std::max(1, static_cast<int>(height / cfg.downscale_factor));
    }

    if (cfg.max_dimension > 0) {
        GLsizei level_max = std::max(1, static_cast<GLsizei>(cfg.max_dimension >> std::min(level, 15)));
        while (target_w > level_max || target_h > level_max) {
            target_w = std::max(1, target_w / 2);
            target_h = std::max(1, target_h / 2);
        }
    }

    // if no dimensions changed and 16-bit forcing is not active, forward directly
    if (target_w == width && target_h == height && !cfg.force_16bit) {
        orig_fn(target, level, internalformat, width, height, border, format, type, pixels);
        return;
    }

    // uncompressed 8-bit per channel textures
    if (type == GL_UNSIGNED_BYTE && (format == GL_RGBA || format == GL_RGB)) {
        int unpack_align = 4;
        if (has_non_standard_unpack_state(unpack_align)) {
            orig_fn(target, level, internalformat, width, height, border, format, type, pixels);
            return;
        }

        int channels = (format == GL_RGBA) ? 4 : 3;
        const auto *src_bytes = static_cast<const uint8_t *>(pixels);
        bool needs_resize = (target_w != width || target_h != height);

        // reuse thread-local scratch buffers to avoid per-upload heap churn
        static thread_local std::vector<uint8_t> t_scratch;

        // single-pass fused downsample + 16-bit conversion when force_16bit is active
        if (cfg.force_16bit) {
            size_t dst16_bytes = aligned_row_bytes(target_w, 2, unpack_align) * static_cast<size_t>(target_h);
            t_scratch.resize(dst16_bytes);
            GLint out_internal = resolve_16bit_internalformat(internalformat, format);
            if (format == GL_RGBA) {
                if (needs_resize) {
                    downsample_and_convert_rgba4444(src_bytes, width, height, unpack_align, t_scratch.data(), target_w, target_h);
                } else {
                    convert_rgba8888_to_rgba4444(src_bytes, target_w, target_h, unpack_align, t_scratch.data());
                }
                orig_fn(target, level, out_internal, target_w, target_h, border,
                        GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, t_scratch.data());
                return;
            }
            if (format == GL_RGB) {
                if (needs_resize) {
                    downsample_and_convert_rgb565(src_bytes, width, height, unpack_align, t_scratch.data(), target_w, target_h);
                } else {
                    convert_rgb888_to_rgb565(src_bytes, target_w, target_h, unpack_align, t_scratch.data());
                }
                orig_fn(target, level, out_internal, target_w, target_h, border,
                        GL_RGB, GL_UNSIGNED_SHORT_5_6_5, t_scratch.data());
                return;
            }
        }

        const uint8_t *final_src = src_bytes;
        if (needs_resize) {
            size_t dst_bytes = aligned_row_bytes(target_w, channels, unpack_align) * static_cast<size_t>(target_h);
            t_scratch.resize(dst_bytes);
            downsample_pixels(src_bytes, width, height, channels, unpack_align, t_scratch.data(), target_w, target_h);
            final_src = t_scratch.data();
        }

        orig_fn(target, level, internalformat, target_w, target_h, border, format, type, final_src);
        return;
    }

    // unsupported format: forward original dimensions untouched so buffer stride stays valid
    orig_fn(target, level, internalformat, width, height, border, format, type, pixels);
}

void hooked_gles2_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                               GLsizei width, GLsizei height, GLint border,
                               GLenum format, GLenum type, const void *pixels) {
    handle_glTexImage2D(target, level, internalformat, width, height, border, format, type, pixels, orig_gles2_glTexImage2D);
}

void hooked_gles3_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                               GLsizei width, GLsizei height, GLint border,
                               GLenum format, GLenum type, const void *pixels) {
    handle_glTexImage2D(target, level, internalformat, width, height, border, format, type, pixels, orig_gles3_glTexImage2D);
}

void hooked_gles1_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                               GLsizei width, GLsizei height, GLint border,
                               GLenum format, GLenum type, const void *pixels) {
    handle_glTexImage2D(target, level, internalformat, width, height, border, format, type, pixels, orig_gles1_glTexImage2D);
}

} // namespace

TextureController &TextureController::instance() {
    static TextureController ctrl;
    return ctrl;
}

bool TextureController::init(const AppConfig &config) {
    config_ = config.texture;
    return true;
}

void TextureController::install_hooks() {
    if (hooks_installed_)
        return;
    hooks_installed_ = true;

    auto &reg = HookRegistry::instance();
    LOGI("installing texture control hooks");

    reg.hook_symbol("libGLESv2.so", "glTexImage2D",
                    reinterpret_cast<void *>(hooked_gles2_glTexImage2D),
                    reinterpret_cast<void **>(&orig_gles2_glTexImage2D));

    reg.hook_symbol("libGLESv3.so", "glTexImage2D",
                    reinterpret_cast<void *>(hooked_gles3_glTexImage2D),
                    reinterpret_cast<void **>(&orig_gles3_glTexImage2D));

    reg.hook_symbol("libGLESv1_CM.so", "glTexImage2D",
                    reinterpret_cast<void *>(hooked_gles1_glTexImage2D),
                    reinterpret_cast<void **>(&orig_gles1_glTexImage2D));
}

void TextureController::post_specialize() {
    if (config_.enabled) {
        install_hooks();
    }
}

void TextureController::shutdown() {
}

} // namespace throttler
