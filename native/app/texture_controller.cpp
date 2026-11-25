#include "texture_controller.hpp"
#include "hook_registry.hpp"

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <algorithm>
#include <android/log.h>
#include <cstring>
#include <vector>

#define TAG "ZygiskThrottlerTexture"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

namespace {

using TexImage2DFn = void (*)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
TexImage2DFn orig_gles2_glTexImage2D = nullptr;
TexImage2DFn orig_gles3_glTexImage2D = nullptr;
TexImage2DFn orig_gles1_glTexImage2D = nullptr;

void downsample_pixels(const uint8_t *src, int src_w, int src_h, int channels,
                       uint8_t *dst, int dst_w, int dst_h) {
    for (int y = 0; y < dst_h; ++y) {
        int sy = (y * src_h) / dst_h;
        for (int x = 0; x < dst_w; ++x) {
            int sx = (x * src_w) / dst_w;
            const uint8_t *src_pixel = src + (sy * src_w + sx) * channels;
            uint8_t *dst_pixel = dst + (y * dst_w + x) * channels;
            for (int c = 0; c < channels; ++c) {
                dst_pixel[c] = src_pixel[c];
            }
        }
    }
}

void convert_rgba8888_to_rgba4444(const uint8_t *src, uint16_t *dst, int count) {
    for (int i = 0; i < count; ++i) {
        uint8_t r = src[i * 4 + 0];
        uint8_t g = src[i * 4 + 1];
        uint8_t b = src[i * 4 + 2];
        uint8_t a = src[i * 4 + 3];
        dst[i] = static_cast<uint16_t>(((r >> 4) << 12) | ((g >> 4) << 8) | ((b >> 4) << 4) | (a >> 4));
    }
}

void handle_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                         GLsizei width, GLsizei height, GLint border,
                         GLenum format, GLenum type, const void *pixels,
                         TexImage2DFn orig_fn) {
    if (!orig_fn)
        return;

    const auto &cfg = TextureController::instance().get_config();
    if (!cfg.enabled || width <= 0 || height <= 0) {
        orig_fn(target, level, internalformat, width, height, border, format, type, pixels);
        return;
    }

    GLsizei target_w = width;
    GLsizei target_h = height;

    if (cfg.downscale_factor > 1) {
        target_w = std::max(1, static_cast<int>(width / cfg.downscale_factor));
        target_h = std::max(1, static_cast<int>(height / cfg.downscale_factor));
    }

    if (cfg.max_dimension > 0) {
        while (target_w > static_cast<GLsizei>(cfg.max_dimension) || target_h > static_cast<GLsizei>(cfg.max_dimension)) {
            target_w = std::max(1, target_w / 2);
            target_h = std::max(1, target_h / 2);
        }
    }

    // if no dimensions changed and 16-bit forcing is not active, forward directly
    if (target_w == width && target_h == height && !cfg.force_16bit) {
        orig_fn(target, level, internalformat, width, height, border, format, type, pixels);
        return;
    }

    // handle buffer allocation with no initial pixel data
    if (!pixels) {
        orig_fn(target, level, internalformat, target_w, target_h, border, format, type, nullptr);
        return;
    }

    // uncompressed 8-bit per channel textures
    if (type == GL_UNSIGNED_BYTE && (format == GL_RGBA || format == GL_RGB)) {
        int channels = (format == GL_RGBA) ? 4 : 3;

        std::vector<uint8_t> downscaled;
        const uint8_t *final_src = static_cast<const uint8_t *>(pixels);

        if (target_w != width || target_h != height) {
            downscaled.resize(static_cast<size_t>(target_w * target_h * channels));
            downsample_pixels(final_src, width, height, channels, downscaled.data(), target_w, target_h);
            final_src = downscaled.data();
        }

        // 16-bit format conversion
        if (cfg.force_16bit) {
            std::vector<uint16_t> converted_16bit(static_cast<size_t>(target_w * target_h));
            if (format == GL_RGBA) {
                convert_rgba8888_to_rgba4444(final_src, converted_16bit.data(), target_w * target_h);
                orig_fn(target, level, GL_RGBA4, target_w, target_h, border,
                        GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, converted_16bit.data());
                return;
            } else if (format == GL_RGB) {
                for (int i = 0; i < target_w * target_h; ++i) {
                    uint8_t r = final_src[i * 3 + 0];
                    uint8_t g = final_src[i * 3 + 1];
                    uint8_t b = final_src[i * 3 + 2];
                    converted_16bit[i] = static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
                }
                orig_fn(target, level, GL_RGB565, target_w, target_h, border,
                        GL_RGB, GL_UNSIGNED_SHORT_5_6_5, converted_16bit.data());
                return;
            }
        }

        orig_fn(target, level, internalformat, target_w, target_h, border, format, type, final_src);
        return;
    }

    // fallback for other formats
    orig_fn(target, level, internalformat, target_w, target_h, border, format, type, pixels);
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
