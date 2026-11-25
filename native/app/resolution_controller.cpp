#include "resolution_controller.hpp"
#include "../config.hpp"
#include "fps_limiter_controller.hpp"
#include "hidden_api.hpp"
#include "hook_registry.hpp"
#include "jni_utils.hpp"
#include "resolution_hook_dex.hpp"
#include "thirdparty/cJSON/cJSON.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <algorithm>
#include <android/api-level.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <cmath>
#include <dlfcn.h>
#include <fstream>
#include <sstream>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#define TAG "ZygiskThrottlerResolution"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

namespace {

using SetBuffersGeometryFn = int32_t (*)(ANativeWindow *, int32_t, int32_t, int32_t);
using GetDimensionFn = int32_t (*)(ANativeWindow *);
using WindowRefFn = void (*)(ANativeWindow *);
using EglCreateWindowSurfaceFn = EGLSurface (*)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
using EglQuerySurfaceFn = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint *);
using EglMakeCurrentFn = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
using ANativeWindowFromSurfaceFn = ANativeWindow *(*)(JNIEnv *, jobject);
using VkCreateAndroidSurfaceKHRFn = VkResult (*)(VkInstance, const VkAndroidSurfaceCreateInfoKHR *, const VkAllocationCallbacks *, VkSurfaceKHR *);
using SurfaceSetScalingModeFn = int (*)(void *, int);
using GlViewportFn = void (*)(GLint, GLint, GLsizei, GLsizei);
using GlScissorFn = void (*)(GLint, GLint, GLsizei, GLsizei);
using GlBindFramebufferFn = void (*)(GLenum, GLuint);
using GlGetIntegervFn = void (*)(GLenum, GLint *);

SurfaceSetScalingModeFn s_surface_setScalingMode = nullptr;
WindowRefFn s_nw_acquire = nullptr;
WindowRefFn s_nw_release = nullptr;

thread_local GLuint t_bound_draw_fbo = 0;
thread_local bool t_fbo_tracked = false;

SetBuffersGeometryFn orig_nw_setBuffersGeometry = nullptr;
SetBuffersGeometryFn orig_android_setBuffersGeometry = nullptr;

GetDimensionFn orig_nw_getWidth = nullptr;
GetDimensionFn orig_android_getWidth = nullptr;

GetDimensionFn orig_nw_getHeight = nullptr;
GetDimensionFn orig_android_getHeight = nullptr;

GetDimensionFn orig_nw_getFormat = nullptr;
GetDimensionFn orig_android_getFormat = nullptr;

ANativeWindowFromSurfaceFn orig_nw_fromSurface = nullptr;
ANativeWindowFromSurfaceFn orig_android_fromSurface = nullptr;

EglCreateWindowSurfaceFn orig_eglCreateWindowSurface = nullptr;
EglCreateWindowSurfaceFn orig_adreno_eglCreateWindowSurface = nullptr;
EglCreateWindowSurfaceFn orig_mali_eglCreateWindowSurface = nullptr;
EglQuerySurfaceFn orig_eglQuerySurface = nullptr;
EglQuerySurfaceFn orig_adreno_eglQuerySurface = nullptr;
EglQuerySurfaceFn orig_mali_eglQuerySurface = nullptr;
EglMakeCurrentFn orig_eglMakeCurrent = nullptr;

VkCreateAndroidSurfaceKHRFn orig_vkCreateAndroidSurfaceKHR = nullptr;

GlViewportFn orig_glViewport = nullptr;
GlScissorFn orig_glScissor = nullptr;
GlBindFramebufferFn orig_glBindFramebuffer = nullptr;
std::atomic<GlGetIntegervFn> orig_glGetIntegerv { nullptr };

GLint get_current_draw_fbo() {
    if (t_fbo_tracked) {
        return static_cast<GLint>(t_bound_draw_fbo);
    }
    GlGetIntegervFn fn = orig_glGetIntegerv.load(std::memory_order_acquire);
    if (!fn) {
        void *gles = dlopen("libGLESv2.so", RTLD_NOW | RTLD_NOLOAD);
        if (gles) {
            fn = reinterpret_cast<GlGetIntegervFn>(dlsym(gles, "glGetIntegerv"));
            dlclose(gles);
            if (fn) {
                orig_glGetIntegerv.store(fn, std::memory_order_release);
            }
        }
    }
    GLint current_fbo = 0;
    if (fn) {
        fn(GL_FRAMEBUFFER_BINDING, &current_fbo);
    }
    return current_fbo;
}

EGLBoolean hooked_eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx) {
    // invalidate cached thread-local FBO tracking when EGLContext changes on this thread
    t_fbo_tracked = false;
    t_bound_draw_fbo = 0;
    return orig_eglMakeCurrent ? orig_eglMakeCurrent(dpy, draw, read, ctx) : EGL_TRUE;
}

void hooked_glBindFramebuffer(GLenum target, GLuint framebuffer) {
    if (target == GL_FRAMEBUFFER || target == 0x8CA9 /* GL_DRAW_FRAMEBUFFER */) {
        t_bound_draw_fbo = framebuffer;
        t_fbo_tracked = true;
    }
    if (orig_glBindFramebuffer) {
        orig_glBindFramebuffer(target, framebuffer);
    }
}

void acquire_window_ref(ANativeWindow *window) {
    if (window && s_nw_acquire) {
        s_nw_acquire(window);
    }
}

void release_window_ref(ANativeWindow *window) {
    if (window && s_nw_release) {
        s_nw_release(window);
    }
}

int32_t handle_setBuffersGeometry(ANativeWindow *window, int32_t width, int32_t height, int32_t format, SetBuffersGeometryFn orig_fn) {
    ResolutionConfig cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && (cfg.mode == ResolutionMode::AUTO || cfg.mode == ResolutionMode::BUFFER)) {
        if (width <= 0 || height <= 0) {
            return orig_fn ? orig_fn(window, width, height, format) : 0;
        }

        // if dimensions already match target, pass through without re-scaling
        if (ResolutionController::instance().is_target_dimension(width, height)) {
            if (s_surface_setScalingMode) {
                s_surface_setScalingMode(window, 1);
            }
            return orig_fn ? orig_fn(window, width, height, format) : 0;
        }

        // update original dimensions on larger surfaces or portrait/landscape orientation flips
        int32_t current_orig_w = ResolutionController::instance().get_orig_width();
        int32_t current_orig_h = ResolutionController::instance().get_orig_height();
        bool orientation_changed = (current_orig_w > 0 && current_orig_h > 0) &&
                                   ((width > height) != (current_orig_w > current_orig_h));
        if (current_orig_w == 0 || width > current_orig_w || height > current_orig_h || orientation_changed) {
            ResolutionController::instance().record_max_dimensions(width, height);
            current_orig_w = ResolutionController::instance().get_orig_width();
            current_orig_h = ResolutionController::instance().get_orig_height();
        }

        int32_t base_w = current_orig_w > 0 ? current_orig_w : width;
        int32_t base_h = current_orig_h > 0 ? current_orig_h : height;

        int32_t target_w = base_w;
        int32_t target_h = base_h;

        if (cfg.fixed_width > 0 && cfg.fixed_height > 0) {
            target_w = cfg.fixed_width;
            target_h = cfg.fixed_height;
        } else if (cfg.scale > 0.05f && cfg.scale <= 1.0f) {
            target_w = std::max(2, static_cast<int32_t>(base_w * cfg.scale)) & ~1;
            target_h = std::max(2, static_cast<int32_t>(base_h * cfg.scale)) & ~1;
        }

        LOGI("ANativeWindow_setBuffersGeometry: requested %dx%d (base %dx%d), scaled to %dx%d (scale=%.2f, mode=%d)",
             width, height, base_w, base_h, target_w, target_h, cfg.scale, static_cast<int>(cfg.mode));
        ResolutionController::instance().set_active_dimensions(target_w, target_h);

        if (s_surface_setScalingMode) {
            s_surface_setScalingMode(window, 1);
        }

        return orig_fn ? orig_fn(window, target_w, target_h, format) : 0;
    }

    return orig_fn ? orig_fn(window, width, height, format) : 0;
}

int32_t hooked_nw_ANativeWindow_setBuffersGeometry(ANativeWindow *window, int32_t width, int32_t height, int32_t format) {
    return handle_setBuffersGeometry(window, width, height, format, orig_nw_setBuffersGeometry);
}

int32_t hooked_android_ANativeWindow_setBuffersGeometry(ANativeWindow *window, int32_t width, int32_t height, int32_t format) {
    return handle_setBuffersGeometry(window, width, height, format, orig_android_setBuffersGeometry);
}

int32_t handle_getWidth(ANativeWindow *window, GetDimensionFn orig_fn) {
    int32_t real_w = orig_fn ? orig_fn(window) : 0;
    ResolutionConfig cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && (cfg.mode == ResolutionMode::AUTO || cfg.mode == ResolutionMode::VIEWPORT) && real_w > 0) {
        return ResolutionController::instance().get_scaled_width(real_w);
    }
    return real_w;
}

int32_t hooked_nw_ANativeWindow_getWidth(ANativeWindow *window) {
    return handle_getWidth(window, orig_nw_getWidth);
}

int32_t hooked_android_ANativeWindow_getWidth(ANativeWindow *window) {
    return handle_getWidth(window, orig_android_getWidth);
}

int32_t handle_getHeight(ANativeWindow *window, GetDimensionFn orig_fn) {
    int32_t real_h = orig_fn ? orig_fn(window) : 0;
    ResolutionConfig cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && (cfg.mode == ResolutionMode::AUTO || cfg.mode == ResolutionMode::VIEWPORT) && real_h > 0) {
        return ResolutionController::instance().get_scaled_height(real_h);
    }
    return real_h;
}

int32_t hooked_nw_ANativeWindow_getHeight(ANativeWindow *window) {
    return handle_getHeight(window, orig_nw_getHeight);
}

int32_t hooked_android_ANativeWindow_getHeight(ANativeWindow *window) {
    return handle_getHeight(window, orig_android_getHeight);
}

ANativeWindow *handle_fromSurface(JNIEnv *env, jobject surface, ANativeWindowFromSurfaceFn orig_fn) {
    ANativeWindow *win = orig_fn ? orig_fn(env, surface) : nullptr;
    if (win) {
        ResolutionController::instance().on_native_window_acquired(win);
    }
    return win;
}

ANativeWindow *hooked_nw_ANativeWindow_fromSurface(JNIEnv *env, jobject surface) {
    return handle_fromSurface(env, surface, orig_nw_fromSurface);
}

ANativeWindow *hooked_android_ANativeWindow_fromSurface(JNIEnv *env, jobject surface) {
    return handle_fromSurface(env, surface, orig_android_fromSurface);
}

EGLSurface hooked_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list) {
    if (win) {
        ResolutionController::instance().on_native_window_acquired(static_cast<ANativeWindow *>(win));
    }
    return orig_eglCreateWindowSurface ? orig_eglCreateWindowSurface(dpy, config, win, attrib_list) : EGL_NO_SURFACE;
}

EGLSurface hooked_adreno_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list) {
    if (win) {
        ResolutionController::instance().on_native_window_acquired(static_cast<ANativeWindow *>(win));
    }
    if (orig_adreno_eglCreateWindowSurface) {
        return orig_adreno_eglCreateWindowSurface(dpy, config, win, attrib_list);
    }
    return orig_eglCreateWindowSurface ? orig_eglCreateWindowSurface(dpy, config, win, attrib_list) : EGL_NO_SURFACE;
}

EGLSurface hooked_mali_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list) {
    if (win) {
        ResolutionController::instance().on_native_window_acquired(static_cast<ANativeWindow *>(win));
    }
    if (orig_mali_eglCreateWindowSurface) {
        return orig_mali_eglCreateWindowSurface(dpy, config, win, attrib_list);
    }
    return orig_eglCreateWindowSurface ? orig_eglCreateWindowSurface(dpy, config, win, attrib_list) : EGL_NO_SURFACE;
}

EGLBoolean hooked_eglQuerySurface(EGLDisplay dpy, EGLSurface surf, EGLint attribute, EGLint *value) {
    EGLBoolean ret = orig_eglQuerySurface ? orig_eglQuerySurface(dpy, surf, attribute, value) : EGL_FALSE;
    if (ret && value) {
        ResolutionController::instance().filter_surface_query(attribute, value);
    }
    return ret;
}

EGLBoolean hooked_adreno_eglQuerySurface(EGLDisplay dpy, EGLSurface surf, EGLint attribute, EGLint *value) {
    EGLBoolean ret = orig_adreno_eglQuerySurface ? orig_adreno_eglQuerySurface(dpy, surf, attribute, value) : EGL_FALSE;
    if (ret && value) {
        ResolutionController::instance().filter_surface_query(attribute, value);
    }
    return ret;
}

EGLBoolean hooked_mali_eglQuerySurface(EGLDisplay dpy, EGLSurface surf, EGLint attribute, EGLint *value) {
    EGLBoolean ret = orig_mali_eglQuerySurface ? orig_mali_eglQuerySurface(dpy, surf, attribute, value) : EGL_FALSE;
    if (ret && value) {
        ResolutionController::instance().filter_surface_query(attribute, value);
    }
    return ret;
}

VkResult hooked_vkCreateAndroidSurfaceKHR(VkInstance instance, const VkAndroidSurfaceCreateInfoKHR *pCreateInfo,
                                          const VkAllocationCallbacks *pAllocator, VkSurfaceKHR *pSurface) {
    if (pCreateInfo && pCreateInfo->window) {
        ResolutionController::instance().on_native_window_acquired(pCreateInfo->window);
    }
    return orig_vkCreateAndroidSurfaceKHR ? orig_vkCreateAndroidSurfaceKHR(instance, pCreateInfo, pAllocator, pSurface) : VK_SUCCESS;
}

void hooked_glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    auto &ctrl = ResolutionController::instance();
    if (ctrl.is_enabled() && ctrl.get_mode() == ResolutionMode::VIEWPORT) {
        if (get_current_draw_fbo() == 0) {
            int32_t active_w = ctrl.get_active_width();
            int32_t active_h = ctrl.get_active_height();
            int32_t orig_w = ctrl.get_orig_width();
            int32_t orig_h = ctrl.get_orig_height();

            if (active_w > 0 && active_h > 0 &&
                (x + width > active_w || y + height > active_h)) {
                float sx = static_cast<float>(active_w) / static_cast<float>(orig_w > 0 ? orig_w : (x + width));
                float sy = static_cast<float>(active_h) / static_cast<float>(orig_h > 0 ? orig_h : (y + height));
                GLint nx = static_cast<GLint>(x * sx);
                GLint ny = static_cast<GLint>(y * sy);
                GLsizei nw = static_cast<GLsizei>(width * sx);
                GLsizei nh = static_cast<GLsizei>(height * sy);

                static std::atomic<uint64_t> s_vp_count { 0 };
                uint64_t c = s_vp_count.fetch_add(1, std::memory_order_relaxed) + 1;
                if (c <= 5 || c % 120 == 0) {
                    LOGD("glViewport clamped FBO 0: (%d,%d %dx%d) -> (%d,%d %dx%d)",
                         x, y, width, height, nx, ny, nw, nh);
                }
                if (orig_glViewport) {
                    orig_glViewport(nx, ny, nw, nh);
                }
                return;
            }
        }
    }
    if (orig_glViewport) {
        orig_glViewport(x, y, width, height);
    }
}

void hooked_glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    auto &ctrl = ResolutionController::instance();
    if (ctrl.is_enabled() && ctrl.get_mode() == ResolutionMode::VIEWPORT) {
        if (get_current_draw_fbo() == 0) {
            int32_t active_w = ctrl.get_active_width();
            int32_t active_h = ctrl.get_active_height();
            int32_t orig_w = ctrl.get_orig_width();
            int32_t orig_h = ctrl.get_orig_height();

            if (active_w > 0 && active_h > 0 &&
                (x + width > active_w || y + height > active_h)) {
                float sx = static_cast<float>(active_w) / static_cast<float>(orig_w > 0 ? orig_w : (x + width));
                float sy = static_cast<float>(active_h) / static_cast<float>(orig_h > 0 ? orig_h : (y + height));
                GLint nx = static_cast<GLint>(x * sx);
                GLint ny = static_cast<GLint>(y * sy);
                GLsizei nw = static_cast<GLsizei>(width * sx);
                GLsizei nh = static_cast<GLsizei>(height * sy);

                if (orig_glScissor) {
                    orig_glScissor(nx, ny, nw, nh);
                }
                return;
            }
        }
    }
    if (orig_glScissor) {
        orig_glScissor(x, y, width, height);
    }
}

struct AndroidRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

using SetDestinationFrameFn = void *(*)(void *, const void *, const AndroidRect &);
SetDestinationFrameFn orig_setDestinationFrame = nullptr;

void *hooked_setDestinationFrame(void *this_ptr, const void *sc, const AndroidRect &dst) {
    int32_t w = dst.right - dst.left;
    int32_t h = dst.bottom - dst.top;
    ResolutionConfig cfg = ResolutionController::instance().get_config();

    if (w > 0 && h > 0) {
        int32_t scaled_w = ResolutionController::instance().get_active_width();
        int32_t scaled_h = ResolutionController::instance().get_active_height();
        if (!cfg.enabled || (scaled_w > 0 && (w > scaled_w || h > scaled_h))) {
            ResolutionController::instance().record_max_dimensions(w, h);
        }
    }

    if (cfg.enabled && (cfg.mode == ResolutionMode::AUTO || cfg.mode == ResolutionMode::BUFFER)) {
        int32_t orig_w = ResolutionController::instance().get_orig_width();
        int32_t orig_h = ResolutionController::instance().get_orig_height();
        // only expand surfaces that match the downscaled render target so dialogs/PIP/IME stay untouched
        if (orig_w > 0 && orig_h > 0 &&
            ResolutionController::instance().is_target_dimension_approx(w, h, 2) &&
            (w < orig_w || h < orig_h)) {
            static std::atomic<uint64_t> s_log_count { 0 };
            uint64_t c = s_log_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c <= 5 || c % 60 == 0) {
                LOGD("BLAST setDestinationFrame: intercepted [%d,%d - %d,%d] (%dx%d) -> expanded to [%d,%d - %d,%d] (%dx%d)",
                     dst.left, dst.top, dst.right, dst.bottom, w, h,
                     dst.left, dst.top, dst.left + orig_w, dst.top + orig_h, orig_w, orig_h);
            }
            AndroidRect expanded_dst { dst.left, dst.top, dst.left + orig_w, dst.top + orig_h };
            if (orig_setDestinationFrame) {
                return orig_setDestinationFrame(this_ptr, sc, expanded_dst);
            }
        }
    }
    return orig_setDestinationFrame ? orig_setDestinationFrame(this_ptr, sc, dst) : this_ptr;
}

using BbqCtorFn = void (*)(void *, const void *, bool);
BbqCtorFn orig_bbq_ctor_c1 = nullptr;
BbqCtorFn orig_bbq_ctor_c2 = nullptr;

void hooked_bbq_ctor_c1(void *this_ptr, const void *name, bool updateDestinationFrame) {
    auto &ctrl = ResolutionController::instance();
    bool mutates_buffers = ctrl.is_enabled() && ctrl.get_mode() != ResolutionMode::VIEWPORT;
    bool should_update = mutates_buffers ? true : updateDestinationFrame;
    LOGD("BLASTBufferQueue C1 ctor: this=%p, updateDestinationFrame=%d -> %d",
         this_ptr, updateDestinationFrame ? 1 : 0, should_update ? 1 : 0);
    if (orig_bbq_ctor_c1) {
        orig_bbq_ctor_c1(this_ptr, name, should_update);
    }
}

void hooked_bbq_ctor_c2(void *this_ptr, const void *name, bool updateDestinationFrame) {
    auto &ctrl = ResolutionController::instance();
    bool mutates_buffers = ctrl.is_enabled() && ctrl.get_mode() != ResolutionMode::VIEWPORT;
    bool should_update = mutates_buffers ? true : updateDestinationFrame;
    LOGD("BLASTBufferQueue C2 ctor: this=%p, updateDestinationFrame=%d -> %d",
         this_ptr, updateDestinationFrame ? 1 : 0, should_update ? 1 : 0);
    if (orig_bbq_ctor_c2) {
        orig_bbq_ctor_c2(this_ptr, name, should_update);
    }
}

using BbqUpdateFn = void (*)(void *, const void *, uint32_t, uint32_t, int32_t);
BbqUpdateFn orig_bbq_update = nullptr;

void hooked_bbq_update(void *this_ptr, const void *sc, uint32_t width, uint32_t height, int32_t format) {
    if (width > 0 && height > 0) {
        ResolutionController::instance().record_max_dimensions(static_cast<int32_t>(width), static_cast<int32_t>(height));
    }
    LOGI("BLASTBufferQueue update: %ux%u (format=%d)", width, height, format);
    if (orig_bbq_update) {
        orig_bbq_update(this_ptr, sc, width, height, format);
    }
}

} // namespace

ResolutionController &ResolutionController::instance() {
    static ResolutionController ctrl;
    return ctrl;
}

void ResolutionController::sync_atomics_locked() {
    enabled_.store(config_.enabled, std::memory_order_release);
    atomic_mode_.store(config_.mode, std::memory_order_release);
    atomic_orig_w_.store(orig_w_, std::memory_order_release);
    atomic_orig_h_.store(orig_h_, std::memory_order_release);
    atomic_scaled_w_.store(scaled_w_, std::memory_order_release);
    atomic_scaled_h_.store(scaled_h_, std::memory_order_release);
}

bool ResolutionController::init(const AppConfig &config) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config.resolution;
    package_name_ = config.package_name;
    sync_atomics_locked();
    return true;
}

ResolutionConfig ResolutionController::get_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

static bool is_main_surface_dimension(int32_t queried, int32_t orig_dim, int32_t scaled_dim) {
    if (orig_dim <= 0)
        return true;
    // do not spoof small offscreen Pbuffers or secondary UI windows with the main display size
    if (scaled_dim > 0 && std::abs(queried - scaled_dim) <= 4)
        return true;
    return queried >= (orig_dim / 2);
}

int32_t ResolutionController::get_scaled_width_locked(int32_t base_width) const {
    if (!config_.enabled)
        return base_width;
    if (base_width > 0 && !is_main_surface_dimension(base_width, orig_w_, scaled_w_)) {
        return base_width;
    }
    if (config_.fixed_width > 0)
        return config_.fixed_width;
    int32_t base = (orig_w_ > 0) ? orig_w_ : base_width;
    if (base > 0 && config_.scale > 0.05f && config_.scale <= 1.0f) {
        return std::max(2, static_cast<int32_t>(base * config_.scale)) & ~1;
    }
    return base;
}

int32_t ResolutionController::get_scaled_height_locked(int32_t base_height) const {
    if (!config_.enabled)
        return base_height;
    if (base_height > 0 && !is_main_surface_dimension(base_height, orig_h_, scaled_h_)) {
        return base_height;
    }
    if (config_.fixed_height > 0)
        return config_.fixed_height;
    int32_t base = (orig_h_ > 0) ? orig_h_ : base_height;
    if (base > 0 && config_.scale > 0.05f && config_.scale <= 1.0f) {
        return std::max(2, static_cast<int32_t>(base * config_.scale)) & ~1;
    }
    return base;
}

int32_t ResolutionController::get_scaled_width(int32_t base_width) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return get_scaled_width_locked(base_width);
}

int32_t ResolutionController::get_scaled_height(int32_t base_height) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return get_scaled_height_locked(base_height);
}

void ResolutionController::record_max_dimensions(int32_t w, int32_t h) {
    if (w <= 0 || h <= 0)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (orig_w_ == 0 || orig_h_ == 0) {
        orig_w_ = w;
        orig_h_ = h;
        sync_atomics_locked();
        return;
    }
    // reset base pair on genuine portrait/landscape flip, ignoring tiny secondary surfaces
    bool prev_landscape = (orig_w_ > orig_h_);
    bool next_landscape = (w > h);
    if (prev_landscape != next_landscape) {
        int32_t prev_major = std::max(orig_w_, orig_h_);
        int32_t next_major = std::max(w, h);
        if (next_major >= (prev_major / 2)) {
            orig_w_ = w;
            orig_h_ = h;
            sync_atomics_locked();
        }
        return;
    }
    if (w >= orig_w_ && h >= orig_h_) {
        orig_w_ = w;
        orig_h_ = h;
        sync_atomics_locked();
    }
}

void ResolutionController::set_active_dimensions(int32_t w, int32_t h) {
    std::lock_guard<std::mutex> lock(mutex_);
    scaled_w_ = w;
    scaled_h_ = h;
    sync_atomics_locked();
}

bool ResolutionController::is_target_dimension(int32_t w, int32_t h) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return (scaled_w_ > 0 && w == scaled_w_ && scaled_h_ > 0 && h == scaled_h_);
}

bool ResolutionController::is_target_dimension_approx(int32_t w, int32_t h, int32_t tolerance) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (scaled_w_ <= 0 || scaled_h_ <= 0)
        return false;
    return std::abs(w - scaled_w_) <= tolerance && std::abs(h - scaled_h_) <= tolerance;
}

void ResolutionController::filter_surface_query(int32_t attribute, int32_t *value) {
    if (!value)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!config_.enabled)
        return;
    if (attribute == EGL_WIDTH) {
        int32_t target_w = get_scaled_width_locked(*value);
        if (target_w > 0)
            *value = target_w;
    } else if (attribute == EGL_HEIGHT) {
        int32_t target_h = get_scaled_height_locked(*value);
        if (target_h > 0)
            *value = target_h;
    }
}

void ResolutionController::apply_buffer_geometry(ANativeWindow *window, int32_t w, int32_t h, int32_t format) {
    if (!window)
        return;
    if (orig_nw_setBuffersGeometry) {
        int res = orig_nw_setBuffersGeometry(window, w, h, format);
        LOGI("ANativeWindow_setBuffersGeometry (nw) on %p: %dx%d (format=%d, res=%d)",
             window, w, h, format, res);
    } else if (orig_android_setBuffersGeometry) {
        int res = orig_android_setBuffersGeometry(window, w, h, format);
        LOGI("ANativeWindow_setBuffersGeometry (android) on %p: %dx%d (format=%d, res=%d)",
             window, w, h, format, res);
    }
    if (s_surface_setScalingMode) {
        int scale_res = s_surface_setScalingMode(window, 1);
        LOGI("Surface::setScalingMode(SCALE_TO_WINDOW) on %p: res=%d", window, scale_res);
    }
}

void ResolutionController::on_native_window_acquired(ANativeWindow *window) {
    if (!window)
        return;

    int32_t query_w = orig_nw_getWidth ? orig_nw_getWidth(window) : (orig_android_getWidth ? orig_android_getWidth(window) : 0);
    int32_t query_h = orig_nw_getHeight ? orig_nw_getHeight(window) : (orig_android_getHeight ? orig_android_getHeight(window) : 0);
    int32_t query_fmt = orig_nw_getFormat ? orig_nw_getFormat(window) : (orig_android_getFormat ? orig_android_getFormat(window) : 0);

    bool should_apply = false;
    int32_t target_w = 0;
    int32_t target_h = 0;
    int32_t apply_fmt = 0;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_window_ != window) {
            // hold an explicit reference so window stays valid across live reloads
            acquire_window_ref(window);
            release_window_ref(active_window_);
            active_window_ = window;
        }

        if (query_w > 0 && query_h > 0 && orig_w_ == 0) {
            orig_w_ = query_w;
            orig_h_ = query_h;
            format_ = query_fmt;
            LOGI("native window acquired: %p, base dimensions %dx%d, format=%d",
                 window, orig_w_, orig_h_, format_);
        }

        if (config_.enabled && (orig_w_ > 0 || query_w > 0)) {
            int32_t base_w = (orig_w_ > 0) ? orig_w_ : query_w;
            int32_t base_h = (orig_h_ > 0) ? orig_h_ : query_h;
            target_w = get_scaled_width_locked(base_w);
            target_h = get_scaled_height_locked(base_h);
            scaled_w_ = target_w;
            scaled_h_ = target_h;
            apply_fmt = format_;
            if (config_.mode == ResolutionMode::AUTO || config_.mode == ResolutionMode::BUFFER) {
                should_apply = true;
            }
        }
        sync_atomics_locked();
    }

    if (should_apply) {
        apply_buffer_geometry(window, target_w, target_h, apply_fmt);
    }
}

void ResolutionController::schedule_reload() {
    reload_needed_.store(true, std::memory_order_release);
}

void ResolutionController::reload_config_from_file() {
    std::string pkg;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pkg = package_name_;
    }

    uint32_t user_id = static_cast<uint32_t>(getuid()) / 100000U;
    std::string path = "/data/user/" + std::to_string(user_id) + "/" + pkg + "/cache/throttler_overlay.json";
    std::ifstream f(path);
    if (!f.is_open()) {
        path = "/data/data/" + pkg + "/cache/throttler_overlay.json";
        f.open(path);
    }
    if (!f.is_open())
        return;

    std::stringstream buffer;
    buffer << f.rdbuf();
    std::string content = buffer.str();

    cJSON *root = cJSON_Parse(content.c_str());
    if (!root)
        return;

    ANativeWindow *win_to_update = nullptr;
    int32_t target_w = 0;
    int32_t target_h = 0;
    int32_t apply_fmt = 0;

    cJSON *res_obj = cJSON_GetObjectItem(root, "resolution");
    if (res_obj) {
        std::lock_guard<std::mutex> lock(mutex_);
        cJSON *en = cJSON_GetObjectItem(res_obj, "enabled");
        if (en) {
            config_.enabled = cJSON_IsTrue(en);
            enabled_.store(config_.enabled, std::memory_order_release);
        }

        cJSON *sc = cJSON_GetObjectItem(res_obj, "scale");
        if (sc && cJSON_IsNumber(sc))
            config_.scale = static_cast<float>(sc->valuedouble);

        cJSON *fw = cJSON_GetObjectItem(res_obj, "fixed_width");
        if (fw && cJSON_IsNumber(fw))
            config_.fixed_width = fw->valueint;

        cJSON *fh = cJSON_GetObjectItem(res_obj, "fixed_height");
        if (fh && cJSON_IsNumber(fh))
            config_.fixed_height = fh->valueint;

        cJSON *mode_obj = cJSON_GetObjectItem(res_obj, "mode");
        if (mode_obj && mode_obj->valuestring)
            config_.mode = str_to_resolution_mode(mode_obj->valuestring);

        LOGI("live reloaded resolution config: enabled=%d, scale=%.2f, fixed=%dx%d, mode=%d",
             config_.enabled ? 1 : 0, config_.scale, config_.fixed_width, config_.fixed_height, static_cast<int>(config_.mode));

        if (hooks_installed_ && config_.mode != ResolutionMode::VIEWPORT) {
            res_dirty_.store(true, std::memory_order_release);
        }

        if (orig_w_ > 0 && orig_h_ > 0) {
            target_w = get_scaled_width_locked(orig_w_);
            target_h = get_scaled_height_locked(orig_h_);
            scaled_w_ = target_w;
            scaled_h_ = target_h;
            apply_fmt = format_;
            if (active_window_ && config_.mode != ResolutionMode::VIEWPORT) {
                acquire_window_ref(active_window_);
                win_to_update = active_window_;
            }
        }
        sync_atomics_locked();
    }
    cJSON_Delete(root);

    if (win_to_update) {
        apply_buffer_geometry(win_to_update, target_w, target_h, apply_fmt);
        release_window_ref(win_to_update);
    }
}

bool ResolutionController::load_dex_class_locked(JNIEnv *env) {
    if (dex_loaded_ && hook_class_)
        return true;

    exempt_hidden_apis(env);
    jclass cls = jni_utils::load_in_memory_dex_class(
        env, g_resolution_hook_dex, sizeof(g_resolution_hook_dex), "throttler.ResolutionHook");
    if (!cls)
        return false;

    hook_class_ = cls;
    apply_resolution_mid_ = env->GetStaticMethodID(hook_class_, "applyResolutionScale",
                                                   "(Landroid/app/Activity;ZFII)V");
    if (jni_utils::clear_if_exception(env, "ResolutionHook.applyResolutionScale mid")) {
        LOGE("failed to get applyResolutionScale method ID in throttler.ResolutionHook");
    }

    dex_loaded_ = (apply_resolution_mid_ != nullptr);
    LOGI("in-memory DEX resolution hook loaded: success=%d", dex_loaded_ ? 1 : 0);
    return dex_loaded_;
}

void ResolutionController::apply_resolution_to_activity_locked(JNIEnv *env, jobject activity) {
    if (!env || !activity || !hook_class_ || !apply_resolution_mid_)
        return;
    env->CallStaticVoidMethod(hook_class_, apply_resolution_mid_, activity,
                              static_cast<jboolean>(config_.enabled),
                              static_cast<jfloat>(config_.scale),
                              static_cast<jint>(config_.fixed_width),
                              static_cast<jint>(config_.fixed_height));
    jni_utils::clear_if_exception(env, "ResolutionHook.applyResolutionScale");
    LOGI("applied Java SurfaceHolder resolution scale: enabled=%d, scale=%.2f, fixed=%dx%d",
         config_.enabled ? 1 : 0, config_.scale, config_.fixed_width, config_.fixed_height);
}

void ResolutionController::on_frame() {
    if (consume_resolution_reload_flag() || reload_needed_.exchange(false, std::memory_order_acq_rel)) {
        reload_config_from_file();
    }
    if (res_dirty_.exchange(false, std::memory_order_acq_rel)) {
        JNIEnv *env = jni_utils::get_jni_env();
        if (!env)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (config_.mode == ResolutionMode::VIEWPORT)
            return;
        if (load_dex_class_locked(env)) {
            jobject act = jni_utils::get_foreground_activity(env);
            if (act) {
                apply_resolution_to_activity_locked(env, act);
                env->DeleteLocalRef(act);
            }
        }
    }
}

void ResolutionController::install_hooks() {
    if (hooks_installed_)
        return;
    hooks_installed_ = true;

    auto &reg = HookRegistry::instance();
    reg.init_shadowhook();
    LOGI("installing extended resolution control hooks");

    // resolve helper symbols from already-loaded platform libraries without force-loading unused ones
    void *nw_handle = dlopen("libnativewindow.so", RTLD_NOW | RTLD_NOLOAD);
    if (!nw_handle)
        nw_handle = dlopen("/system/lib64/libnativewindow.so", RTLD_NOW | RTLD_NOLOAD);
    if (nw_handle) {
        s_nw_acquire = reinterpret_cast<WindowRefFn>(dlsym(nw_handle, "ANativeWindow_acquire"));
        s_nw_release = reinterpret_cast<WindowRefFn>(dlsym(nw_handle, "ANativeWindow_release"));
        orig_nw_getWidth = reinterpret_cast<GetDimensionFn>(dlsym(nw_handle, "ANativeWindow_getWidth"));
        orig_nw_getHeight = reinterpret_cast<GetDimensionFn>(dlsym(nw_handle, "ANativeWindow_getHeight"));
        orig_nw_getFormat = reinterpret_cast<GetDimensionFn>(dlsym(nw_handle, "ANativeWindow_getFormat"));
        orig_nw_setBuffersGeometry = reinterpret_cast<SetBuffersGeometryFn>(dlsym(nw_handle, "ANativeWindow_setBuffersGeometry"));
        orig_nw_fromSurface = reinterpret_cast<ANativeWindowFromSurfaceFn>(dlsym(nw_handle, "ANativeWindow_fromSurface"));
        dlclose(nw_handle);
    }

    void *android_handle = dlopen("libandroid.so", RTLD_NOW | RTLD_NOLOAD);
    if (!android_handle)
        android_handle = dlopen("/system/lib64/libandroid.so", RTLD_NOW | RTLD_NOLOAD);
    if (android_handle) {
        if (!s_nw_acquire)
            s_nw_acquire = reinterpret_cast<WindowRefFn>(dlsym(android_handle, "ANativeWindow_acquire"));
        if (!s_nw_release)
            s_nw_release = reinterpret_cast<WindowRefFn>(dlsym(android_handle, "ANativeWindow_release"));
        orig_android_getWidth = reinterpret_cast<GetDimensionFn>(dlsym(android_handle, "ANativeWindow_getWidth"));
        orig_android_getHeight = reinterpret_cast<GetDimensionFn>(dlsym(android_handle, "ANativeWindow_getHeight"));
        orig_android_getFormat = reinterpret_cast<GetDimensionFn>(dlsym(android_handle, "ANativeWindow_getFormat"));
        orig_android_setBuffersGeometry = reinterpret_cast<SetBuffersGeometryFn>(dlsym(android_handle, "ANativeWindow_setBuffersGeometry"));
        orig_android_fromSurface = reinterpret_cast<ANativeWindowFromSurfaceFn>(dlsym(android_handle, "ANativeWindow_fromSurface"));
        dlclose(android_handle);
    }

    void *gles_handle = dlopen("libGLESv2.so", RTLD_NOW | RTLD_NOLOAD);
    if (gles_handle) {
        auto fn = reinterpret_cast<GlGetIntegervFn>(dlsym(gles_handle, "glGetIntegerv"));
        if (fn) {
            orig_glGetIntegerv.store(fn, std::memory_order_release);
        }
        dlclose(gles_handle);
    }

    void *gui_handle = dlopen("libgui.so", RTLD_NOW | RTLD_NOLOAD);
    if (!gui_handle)
        gui_handle = dlopen("/system/lib64/libgui.so", RTLD_NOW | RTLD_NOLOAD);
    if (gui_handle) {
        s_surface_setScalingMode = reinterpret_cast<SurfaceSetScalingModeFn>(
            dlsym(gui_handle, "_ZN7android7Surface14setScalingModeEi"));
        dlclose(gui_handle);
        LOGI("resolved Surface::setScalingMode: %p", s_surface_setScalingMode);
    }

    int api_level = android_get_device_api_level();
    if (api_level >= 31) {
        LOGI("installing BLAST libgui hooks for Android API %d", api_level);
        reg.hook_symbol("libgui.so",
                        "_ZN7android21SurfaceComposerClient11Transaction19setDestinationFrameERKNS_2spINS_14SurfaceControlEEERKNS_4RectE",
                        reinterpret_cast<void *>(hooked_setDestinationFrame),
                        reinterpret_cast<void **>(&orig_setDestinationFrame));

        reg.hook_symbol("libgui.so",
                        "_ZN7android16BLASTBufferQueueC1ERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEb",
                        reinterpret_cast<void *>(hooked_bbq_ctor_c1),
                        reinterpret_cast<void **>(&orig_bbq_ctor_c1));

        reg.hook_symbol("libgui.so",
                        "_ZN7android16BLASTBufferQueueC2ERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEb",
                        reinterpret_cast<void *>(hooked_bbq_ctor_c2),
                        reinterpret_cast<void **>(&orig_bbq_ctor_c2));

        reg.hook_symbol("libgui.so",
                        "_ZN7android16BLASTBufferQueue6updateERKNS_2spINS_14SurfaceControlEEEjji",
                        reinterpret_cast<void *>(hooked_bbq_update),
                        reinterpret_cast<void **>(&orig_bbq_update));
    } else {
        LOGI("skipping BLAST libgui hooks on Android API %d (< 31)", api_level);
    }

    // hook nativewindow in libnativewindow.so
    reg.hook_symbol("libnativewindow.so", "ANativeWindow_setBuffersGeometry",
                    reinterpret_cast<void *>(hooked_nw_ANativeWindow_setBuffersGeometry),
                    reinterpret_cast<void **>(&orig_nw_setBuffersGeometry));

    reg.hook_symbol("libnativewindow.so", "ANativeWindow_getWidth",
                    reinterpret_cast<void *>(hooked_nw_ANativeWindow_getWidth),
                    reinterpret_cast<void **>(&orig_nw_getWidth));

    reg.hook_symbol("libnativewindow.so", "ANativeWindow_getHeight",
                    reinterpret_cast<void *>(hooked_nw_ANativeWindow_getHeight),
                    reinterpret_cast<void **>(&orig_nw_getHeight));

    reg.hook_symbol("libnativewindow.so", "ANativeWindow_fromSurface",
                    reinterpret_cast<void *>(hooked_nw_ANativeWindow_fromSurface),
                    reinterpret_cast<void **>(&orig_nw_fromSurface));

    // hook nativewindow in libandroid.so
    reg.hook_symbol("libandroid.so", "ANativeWindow_setBuffersGeometry",
                    reinterpret_cast<void *>(hooked_android_ANativeWindow_setBuffersGeometry),
                    reinterpret_cast<void **>(&orig_android_setBuffersGeometry));

    reg.hook_symbol("libandroid.so", "ANativeWindow_getWidth",
                    reinterpret_cast<void *>(hooked_android_ANativeWindow_getWidth),
                    reinterpret_cast<void **>(&orig_android_getWidth));

    reg.hook_symbol("libandroid.so", "ANativeWindow_getHeight",
                    reinterpret_cast<void *>(hooked_android_ANativeWindow_getHeight),
                    reinterpret_cast<void **>(&orig_android_getHeight));

    reg.hook_symbol("libandroid.so", "ANativeWindow_fromSurface",
                    reinterpret_cast<void *>(hooked_android_ANativeWindow_fromSurface),
                    reinterpret_cast<void **>(&orig_android_fromSurface));

    // hook GLES viewport, scissor, and framebuffer binding
    reg.hook_symbol("libGLESv2.so", "glBindFramebuffer",
                    reinterpret_cast<void *>(hooked_glBindFramebuffer),
                    reinterpret_cast<void **>(&orig_glBindFramebuffer));

    reg.hook_symbol("libGLESv2.so", "glViewport",
                    reinterpret_cast<void *>(hooked_glViewport),
                    reinterpret_cast<void **>(&orig_glViewport));

    reg.hook_symbol("libGLESv2.so", "glScissor",
                    reinterpret_cast<void *>(hooked_glScissor),
                    reinterpret_cast<void **>(&orig_glScissor));

    // hook EGL surface creation and query
    reg.hook_symbol("libEGL.so", "eglCreateWindowSurface",
                    reinterpret_cast<void *>(hooked_eglCreateWindowSurface),
                    reinterpret_cast<void **>(&orig_eglCreateWindowSurface));

    reg.hook_symbol("libEGL.so", "eglQuerySurface",
                    reinterpret_cast<void *>(hooked_eglQuerySurface),
                    reinterpret_cast<void **>(&orig_eglQuerySurface));

    reg.hook_symbol("libEGL.so", "eglMakeCurrent",
                    reinterpret_cast<void *>(hooked_eglMakeCurrent),
                    reinterpret_cast<void **>(&orig_eglMakeCurrent));

    reg.hook_symbol("libEGL_adreno.so", "eglCreateWindowSurface",
                    reinterpret_cast<void *>(hooked_adreno_eglCreateWindowSurface),
                    reinterpret_cast<void **>(&orig_adreno_eglCreateWindowSurface));
    reg.hook_symbol("libEGL_adreno.so", "eglQuerySurface",
                    reinterpret_cast<void *>(hooked_adreno_eglQuerySurface),
                    reinterpret_cast<void **>(&orig_adreno_eglQuerySurface));

    reg.hook_symbol("libGLES_mali.so", "eglCreateWindowSurface",
                    reinterpret_cast<void *>(hooked_mali_eglCreateWindowSurface),
                    reinterpret_cast<void **>(&orig_mali_eglCreateWindowSurface));
    reg.hook_symbol("libGLES_mali.so", "eglQuerySurface",
                    reinterpret_cast<void *>(hooked_mali_eglQuerySurface),
                    reinterpret_cast<void **>(&orig_mali_eglQuerySurface));

    // hook vulkan surface creation
    reg.hook_symbol("libvulkan.so", "vkCreateAndroidSurfaceKHR",
                    reinterpret_cast<void *>(hooked_vkCreateAndroidSurfaceKHR),
                    reinterpret_cast<void **>(&orig_vkCreateAndroidSurfaceKHR));
}

void ResolutionController::post_specialize() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!config_.enabled) {
        return;
    }
    install_hooks();
    if (config_.mode != ResolutionMode::VIEWPORT) {
        res_dirty_.store(true, std::memory_order_release);
    }
}

void ResolutionController::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    release_window_ref(active_window_);
    active_window_ = nullptr;
    if (hook_class_) {
        JNIEnv *env = jni_utils::get_jni_env();
        if (env) {
            env->DeleteGlobalRef(hook_class_);
        }
        hook_class_ = nullptr;
    }
    dex_loaded_ = false;
}

} // namespace throttler
