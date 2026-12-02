#include "texture_controller.hpp"
#include "gpu_spoof_controller.hpp"
#include "hook_registry.hpp"
#include "texture_math.hpp"

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <android/log.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>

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
using EglGetCurrentContextFn = void *(*)();

TexImage2DFn orig_gles2_glTexImage2D = nullptr;
TexImage2DFn orig_gles3_glTexImage2D = nullptr;
TexImage2DFn orig_gles1_glTexImage2D = nullptr;
std::atomic<GlGetIntegervFn> s_glGetIntegerv { nullptr };
std::atomic<GlGetStringFn> s_glGetString { nullptr };
std::atomic<EglGetCurrentContextFn> s_eglGetCurrentContext { nullptr };

using texture_math::aligned_row_bytes;
using texture_math::compute_texture_target_dims;
using texture_math::convert_rgb888_to_rgb565;
using texture_math::convert_rgba8888_to_rgba4444;
using texture_math::downsample_and_convert_rgb565;
using texture_math::downsample_and_convert_rgba4444;
using texture_math::downsample_pixels;
using texture_math::resolve_16bit_internalformat;

struct ThreadScratch {
    uint8_t *data = nullptr;
    size_t capacity = 0;
};

pthread_key_t s_scratch_key;
pthread_once_t s_scratch_key_once = PTHREAD_ONCE_INIT;

void destroy_thread_scratch(void *ptr) {
    auto *buf = static_cast<ThreadScratch *>(ptr);
    if (buf) {
        std::free(buf->data);
        std::free(buf);
    }
}

void init_scratch_key() {
    pthread_key_create(&s_scratch_key, destroy_thread_scratch);
}

// per-thread reusable scratch buffer without non-trivial thread_local destructors (avoids __cxa_thread_atexit)
uint8_t *acquire_thread_scratch(size_t bytes) {
    if (bytes == 0)
        return nullptr;
    pthread_once(&s_scratch_key_once, init_scratch_key);
    auto *buf = static_cast<ThreadScratch *>(pthread_getspecific(s_scratch_key));
    if (!buf) {
        buf = static_cast<ThreadScratch *>(std::calloc(1, sizeof(ThreadScratch)));
        if (!buf)
            return nullptr;
        pthread_setspecific(s_scratch_key, buf);
    }
    if (buf->capacity < bytes) {
        auto *grown = static_cast<uint8_t *>(std::realloc(buf->data, bytes));
        if (!grown)
            return nullptr;
        buf->data = grown;
        buf->capacity = bytes;
    }
    return buf->data;
}

bool is_gles3_context(GlGetStringFn get_string_fn) {
    EglGetCurrentContextFn get_ctx = s_eglGetCurrentContext.load(std::memory_order_acquire);
    if (!get_ctx) {
        void *egl = dlopen("libEGL.so", RTLD_NOW | RTLD_NOLOAD);
        if (egl) {
            get_ctx = reinterpret_cast<EglGetCurrentContextFn>(dlsym(egl, "eglGetCurrentContext"));
            if (get_ctx)
                s_eglGetCurrentContext.store(get_ctx, std::memory_order_release);
            dlclose(egl);
        }
    }

    thread_local void *t_gles3_ctx = nullptr;
    thread_local int8_t t_gles3_cached = -1;
    void *cur_ctx = get_ctx ? get_ctx() : nullptr;
    if (cur_ctx && cur_ctx == t_gles3_ctx && t_gles3_cached >= 0) {
        return t_gles3_cached != 0;
    }

    // prefer unspoofed glGetString trampoline so gpu_spoof version overrides cannot hide ES 3.0 PBO state
    const char *ver = GpuSpoofController::get_real_gl_string(GL_VERSION);
    if (!ver && get_string_fn) {
        ver = reinterpret_cast<const char *>(get_string_fn(GL_VERSION));
    }
    bool is_es3 = (ver && strstr(ver, "OpenGL ES 3.") != nullptr);
    if (cur_ctx && ver) {
        t_gles3_ctx = cur_ctx;
        t_gles3_cached = is_es3 ? 1 : 0;
    }
    return is_es3;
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
    compute_texture_target_dims(width, height, level, cfg.downscale_factor, cfg.max_dimension, target_w, target_h);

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

        // single-pass fused downsample + 16-bit conversion when force_16bit is active
        if (cfg.force_16bit) {
            size_t dst16_bytes = aligned_row_bytes(target_w, 2, unpack_align) * static_cast<size_t>(target_h);
            uint8_t *scratch = acquire_thread_scratch(dst16_bytes);
            if (!scratch) {
                orig_fn(target, level, internalformat, width, height, border, format, type, pixels);
                return;
            }
            GLint out_internal = resolve_16bit_internalformat(internalformat, format);
            if (format == GL_RGBA) {
                if (needs_resize) {
                    downsample_and_convert_rgba4444(src_bytes, width, height, unpack_align, scratch, target_w, target_h);
                } else {
                    convert_rgba8888_to_rgba4444(src_bytes, target_w, target_h, unpack_align, scratch);
                }
                orig_fn(target, level, out_internal, target_w, target_h, border,
                        GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, scratch);
                return;
            }
            if (format == GL_RGB) {
                if (needs_resize) {
                    downsample_and_convert_rgb565(src_bytes, width, height, unpack_align, scratch, target_w, target_h);
                } else {
                    convert_rgb888_to_rgb565(src_bytes, target_w, target_h, unpack_align, scratch);
                }
                orig_fn(target, level, out_internal, target_w, target_h, border,
                        GL_RGB, GL_UNSIGNED_SHORT_5_6_5, scratch);
                return;
            }
        }

        const uint8_t *final_src = src_bytes;
        if (needs_resize) {
            size_t dst_bytes = aligned_row_bytes(target_w, channels, unpack_align) * static_cast<size_t>(target_h);
            uint8_t *scratch = acquire_thread_scratch(dst_bytes);
            if (!scratch) {
                orig_fn(target, level, internalformat, width, height, border, format, type, pixels);
                return;
            }
            downsample_pixels(src_bytes, width, height, channels, unpack_align, scratch, target_w, target_h);
            final_src = scratch;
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
