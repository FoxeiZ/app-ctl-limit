#include "resolution_controller.hpp"
#include "../config.hpp"
#include "fps_limiter_controller.hpp"
#include "hidden_api.hpp"
#include "hook_registry.hpp"
#include "jni_utils.hpp"
#include "resolution_hook_dex.hpp"
#include "resolution_math.hpp"
#include "thirdparty/cJSON/cJSON.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <android/api-level.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <cmath>
#include <dlfcn.h>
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
using VkCreateAndroidSurfaceKHRFn = VkResult (VKAPI_PTR *)(VkInstance, const VkAndroidSurfaceCreateInfoKHR *, const VkAllocationCallbacks *, VkSurfaceKHR *);
using SurfaceSetScalingModeFn = int (*)(void *, int);
using GlViewportFn = void (*)(GLint, GLint, GLsizei, GLsizei);
using GlScissorFn = void (*)(GLint, GLint, GLsizei, GLsizei);
using GlBindFramebufferFn = void (*)(GLenum, GLuint);
using GlGetIntegervFn = void (*)(GLenum, GLint *);

#if defined(__LP64__)
constexpr const char *kSysLibDir = "/system/lib64/";
#else
constexpr const char *kSysLibDir = "/system/lib/";
#endif

std::atomic<SurfaceSetScalingModeFn> s_surface_setScalingMode { nullptr };
std::atomic<WindowRefFn> s_nw_acquire { nullptr };
std::atomic<WindowRefFn> s_nw_release { nullptr };
std::atomic<GetDimensionFn> s_helper_getWidth { nullptr };
std::atomic<GetDimensionFn> s_helper_getHeight { nullptr };
std::atomic<GetDimensionFn> s_helper_getFormat { nullptr };
std::atomic<SetBuffersGeometryFn> s_helper_setBuffersGeometry { nullptr };
std::atomic<int> s_api_level { 0 };

void *open_loaded_syslib(const char *soname) {
    void *h = dlopen(soname, RTLD_NOW | RTLD_NOLOAD);
    if (!h) {
        std::string full = std::string(kSysLibDir) + soname;
        h = dlopen(full.c_str(), RTLD_NOW | RTLD_NOLOAD);
    }
    return h;
}

void ensure_runtime_helpers() {
    if (!s_nw_acquire.load(std::memory_order_acquire) || !s_helper_getWidth.load(std::memory_order_acquire)) {
        const char *libs[] = { "libnativewindow.so", "libandroid.so" };
        for (const char *lib : libs) {
            void *h = open_loaded_syslib(lib);
            if (!h)
                continue;
            if (!s_nw_acquire.load(std::memory_order_acquire)) {
                if (auto fn = reinterpret_cast<WindowRefFn>(dlsym(h, "ANativeWindow_acquire")))
                    s_nw_acquire.store(fn, std::memory_order_release);
            }
            if (!s_nw_release.load(std::memory_order_acquire)) {
                if (auto fn = reinterpret_cast<WindowRefFn>(dlsym(h, "ANativeWindow_release")))
                    s_nw_release.store(fn, std::memory_order_release);
            }
            if (!s_helper_getWidth.load(std::memory_order_acquire)) {
                if (auto fn = reinterpret_cast<GetDimensionFn>(dlsym(h, "ANativeWindow_getWidth")))
                    s_helper_getWidth.store(fn, std::memory_order_release);
            }
            if (!s_helper_getHeight.load(std::memory_order_acquire)) {
                if (auto fn = reinterpret_cast<GetDimensionFn>(dlsym(h, "ANativeWindow_getHeight")))
                    s_helper_getHeight.store(fn, std::memory_order_release);
            }
            if (!s_helper_getFormat.load(std::memory_order_acquire)) {
                if (auto fn = reinterpret_cast<GetDimensionFn>(dlsym(h, "ANativeWindow_getFormat")))
                    s_helper_getFormat.store(fn, std::memory_order_release);
            }
            if (!s_helper_setBuffersGeometry.load(std::memory_order_acquire)) {
                if (auto fn = reinterpret_cast<SetBuffersGeometryFn>(dlsym(h, "ANativeWindow_setBuffersGeometry")))
                    s_helper_setBuffersGeometry.store(fn, std::memory_order_release);
            }
            dlclose(h);
        }
    }

    if (!s_surface_setScalingMode.load(std::memory_order_acquire)) {
        if (void *gui_handle = open_loaded_syslib("libgui.so")) {
            if (auto fn = reinterpret_cast<SurfaceSetScalingModeFn>(dlsym(gui_handle, "_ZN7android7Surface14setScalingModeEi"))) {
                s_surface_setScalingMode.store(fn, std::memory_order_release);
                LOGI("resolved Surface::setScalingMode: %p", fn);
            }
            dlclose(gui_handle);
        }
    }
}

thread_local GLuint t_bound_draw_fbo = 0;
thread_local bool t_fbo_tracked = false;
thread_local bool t_clamped_fbo0_this_frame = false;
thread_local bool t_bypass_query_filter = false;
thread_local uint64_t t_context_epoch = 0;

SetBuffersGeometryFn orig_nw_setBuffersGeometry = nullptr;
SetBuffersGeometryFn orig_android_setBuffersGeometry = nullptr;

GetDimensionFn orig_nw_getWidth = nullptr;
GetDimensionFn orig_android_getWidth = nullptr;

GetDimensionFn orig_nw_getHeight = nullptr;
GetDimensionFn orig_android_getHeight = nullptr;

ANativeWindowFromSurfaceFn orig_android_fromSurface = nullptr;

EglCreateWindowSurfaceFn orig_eglCreateWindowSurface = nullptr;
EglCreateWindowSurfaceFn orig_adreno_eglCreateWindowSurface = nullptr;
EglCreateWindowSurfaceFn orig_mali_eglCreateWindowSurface = nullptr;
EglQuerySurfaceFn orig_eglQuerySurface = nullptr;
EglQuerySurfaceFn orig_adreno_eglQuerySurface = nullptr;
EglQuerySurfaceFn orig_mali_eglQuerySurface = nullptr;
EglMakeCurrentFn orig_eglMakeCurrent = nullptr;

std::atomic<EglCreateWindowSurfaceFn> s_orig_eglCreateWindowSurface_gpa { nullptr };
std::atomic<EglQuerySurfaceFn> s_orig_eglQuerySurface_gpa { nullptr };
std::atomic<EglMakeCurrentFn> s_orig_eglMakeCurrent_gpa { nullptr };

VkCreateAndroidSurfaceKHRFn orig_vkCreateAndroidSurfaceKHR = nullptr;

GlViewportFn orig_glViewport = nullptr;
GlScissorFn orig_glScissor = nullptr;
GlBindFramebufferFn orig_glBindFramebuffer = nullptr;
GlViewportFn orig_gl3Viewport = nullptr;
GlScissorFn orig_gl3Scissor = nullptr;
GlBindFramebufferFn orig_gl3BindFramebuffer = nullptr;
std::atomic<GlViewportFn> s_orig_glViewport_gpa { nullptr };
std::atomic<GlScissorFn> s_orig_glScissor_gpa { nullptr };
std::atomic<GlBindFramebufferFn> s_orig_glBindFramebuffer_gpa { nullptr };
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
    t_clamped_fbo0_this_frame = false;
    ++t_context_epoch;
    auto fn = s_orig_eglMakeCurrent_gpa.load(std::memory_order_acquire);
    if (!fn)
        fn = orig_eglMakeCurrent;
    return fn ? fn(dpy, draw, read, ctx) : EGL_TRUE;
}

void handle_glBindFramebuffer(GLenum target, GLuint framebuffer, GlBindFramebufferFn orig_fn) {
    if (target == GL_FRAMEBUFFER || target == 0x8CA9 /* GL_DRAW_FRAMEBUFFER */) {
        t_bound_draw_fbo = framebuffer;
        t_fbo_tracked = true;
    }
    if (orig_fn) {
        orig_fn(target, framebuffer);
    }
}

void hooked_glBindFramebuffer(GLenum target, GLuint framebuffer) {
    auto fn = s_orig_glBindFramebuffer_gpa.load(std::memory_order_acquire);
    handle_glBindFramebuffer(target, framebuffer, fn ? fn : orig_glBindFramebuffer);
}

void hooked_gl3BindFramebuffer(GLenum target, GLuint framebuffer) {
    handle_glBindFramebuffer(target, framebuffer, orig_gl3BindFramebuffer);
}

void acquire_window_ref(ANativeWindow *window) {
    ensure_runtime_helpers();
    if (window) {
        if (auto fn = s_nw_acquire.load(std::memory_order_acquire)) {
            fn(window);
        }
    }
}

void release_window_ref(ANativeWindow *window) {
    ensure_runtime_helpers();
    if (window) {
        if (auto fn = s_nw_release.load(std::memory_order_acquire)) {
            fn(window);
        }
    }
}

int32_t handle_setBuffersGeometry(ANativeWindow *window, int32_t width, int32_t height, int32_t format, SetBuffersGeometryFn orig_fn) {
    ResolutionConfig cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && (cfg.mode == ResolutionMode::AUTO || cfg.mode == ResolutionMode::BUFFER) &&
        !is_hwui_render_thread()) {
        if (width <= 0 || height <= 0) {
            return orig_fn ? orig_fn(window, width, height, format) : 0;
        }

        ensure_runtime_helpers();
        auto set_scale_fn = s_surface_setScalingMode.load(std::memory_order_acquire);

        // if dimensions already match target, pass through without re-scaling
        if (ResolutionController::instance().is_target_dimension(width, height)) {
            if (set_scale_fn) {
                set_scale_fn(window, 1);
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

        if (set_scale_fn) {
            set_scale_fn(window, 1);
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
    if (is_hwui_render_thread()) {
        return real_w;
    }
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
    if (is_hwui_render_thread()) {
        return real_h;
    }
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
    // skip main UI thread and HWUI RenderThread so ViewRootImpl window surfaces (VRI[...]) are never resized
    if (win && getpid() != gettid() && !is_hwui_render_thread()) {
        ResolutionController::instance().on_native_window_acquired(win);
    }
    return win;
}

ANativeWindow *hooked_android_ANativeWindow_fromSurface(JNIEnv *env, jobject surface) {
    return handle_fromSurface(env, surface, orig_android_fromSurface);
}

EGLSurface handle_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win,
                                         const EGLint *attrib_list, EglCreateWindowSurfaceFn vendor_fn) {
    if (win && !is_hwui_render_thread()) {
        ResolutionController::instance().on_native_window_acquired(static_cast<ANativeWindow *>(win));
    }
    if (vendor_fn) {
        return vendor_fn(dpy, config, win, attrib_list);
    }
    return orig_eglCreateWindowSurface ? orig_eglCreateWindowSurface(dpy, config, win, attrib_list) : EGL_NO_SURFACE;
}

EGLSurface hooked_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list) {
    auto fn = s_orig_eglCreateWindowSurface_gpa.load(std::memory_order_acquire);
    return handle_eglCreateWindowSurface(dpy, config, win, attrib_list, fn ? fn : orig_eglCreateWindowSurface);
}

EGLSurface hooked_adreno_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list) {
    return handle_eglCreateWindowSurface(dpy, config, win, attrib_list, orig_adreno_eglCreateWindowSurface);
}

EGLSurface hooked_mali_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list) {
    return handle_eglCreateWindowSurface(dpy, config, win, attrib_list, orig_mali_eglCreateWindowSurface);
}

EGLBoolean handle_eglQuerySurface(EGLDisplay dpy, EGLSurface surf, EGLint attribute, EGLint *value, EglQuerySurfaceFn orig_fn) {
    EGLBoolean ret = orig_fn ? orig_fn(dpy, surf, attribute, value) : EGL_FALSE;
    if (ret && value && !t_bypass_query_filter && !is_hwui_render_thread()) {
        ResolutionController::instance().filter_surface_query(attribute, value);
    }
    return ret;
}

EGLBoolean hooked_eglQuerySurface(EGLDisplay dpy, EGLSurface surf, EGLint attribute, EGLint *value) {
    auto fn = s_orig_eglQuerySurface_gpa.load(std::memory_order_acquire);
    return handle_eglQuerySurface(dpy, surf, attribute, value, fn ? fn : orig_eglQuerySurface);
}

EGLBoolean hooked_adreno_eglQuerySurface(EGLDisplay dpy, EGLSurface surf, EGLint attribute, EGLint *value) {
    return handle_eglQuerySurface(dpy, surf, attribute, value, orig_adreno_eglQuerySurface);
}

EGLBoolean hooked_mali_eglQuerySurface(EGLDisplay dpy, EGLSurface surf, EGLint attribute, EGLint *value) {
    return handle_eglQuerySurface(dpy, surf, attribute, value, orig_mali_eglQuerySurface);
}

VKAPI_ATTR VkResult VKAPI_CALL hooked_vkCreateAndroidSurfaceKHR(
    VkInstance instance, const VkAndroidSurfaceCreateInfoKHR *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkSurfaceKHR *pSurface) {
    if (pCreateInfo && pCreateInfo->window && !is_hwui_render_thread()) {
        ResolutionController::instance().on_native_window_acquired(pCreateInfo->window);
    }
    return orig_vkCreateAndroidSurfaceKHR ? orig_vkCreateAndroidSurfaceKHR(instance, pCreateInfo, pAllocator, pSurface) : VK_SUCCESS;
}

bool clamp_fbo0_rect(GLint &x, GLint &y, GLsizei &width, GLsizei &height, bool log_scale) {
    auto &ctrl = ResolutionController::instance();
    if (!ctrl.is_enabled() || ctrl.get_mode() != ResolutionMode::VIEWPORT ||
        is_hwui_render_thread() || get_current_draw_fbo() != 0)
        return false;

    int32_t active_w = ctrl.get_active_width();
    int32_t active_h = ctrl.get_active_height();
    int32_t orig_w = ctrl.get_orig_width();
    int32_t orig_h = ctrl.get_orig_height();

    if (active_w <= 0 || active_h <= 0)
        return false;

    // mark FBO 0 draw even when app sized glViewport directly from spoofed eglQuerySurface
    t_clamped_fbo0_this_frame = true;

    if (x + width <= active_w && y + height <= active_h)
        return false;

    float sx = static_cast<float>(active_w) / static_cast<float>(orig_w > 0 ? orig_w : (x + width));
    float sy = static_cast<float>(active_h) / static_cast<float>(orig_h > 0 ? orig_h : (y + height));
    GLint nx = static_cast<GLint>(x * sx);
    GLint ny = static_cast<GLint>(y * sy);
    GLsizei nw = static_cast<GLsizei>(width * sx);
    GLsizei nh = static_cast<GLsizei>(height * sy);

    if (log_scale) {
        static std::atomic<uint64_t> s_vp_count { 0 };
        uint64_t c = s_vp_count.fetch_add(1, std::memory_order_relaxed) + 1;
        if (c <= 5 || c % 120 == 0) {
            LOGD("glViewport clamped FBO 0: (%d,%d %dx%d) -> (%d,%d %dx%d)",
                 x, y, width, height, nx, ny, nw, nh);
        }
    }
    x = nx;
    y = ny;
    width = nw;
    height = nh;
    return true;
}

void handle_glViewport(GLint x, GLint y, GLsizei width, GLsizei height, GlViewportFn orig_fn) {
    clamp_fbo0_rect(x, y, width, height, true);
    if (orig_fn) {
        orig_fn(x, y, width, height);
    }
}

void handle_glScissor(GLint x, GLint y, GLsizei width, GLsizei height, GlScissorFn orig_fn) {
    clamp_fbo0_rect(x, y, width, height, false);
    if (orig_fn) {
        orig_fn(x, y, width, height);
    }
}

void hooked_glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    auto fn = s_orig_glViewport_gpa.load(std::memory_order_acquire);
    handle_glViewport(x, y, width, height, fn ? fn : orig_glViewport);
}

void hooked_gl3Viewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    handle_glViewport(x, y, width, height, orig_gl3Viewport);
}

void hooked_glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    auto fn = s_orig_glScissor_gpa.load(std::memory_order_acquire);
    handle_glScissor(x, y, width, height, fn ? fn : orig_glScissor);
}

void hooked_gl3Scissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    handle_glScissor(x, y, width, height, orig_gl3Scissor);
}

__eglMustCastToProperFunctionPointerType intercept_glBindFramebuffer(__eglMustCastToProperFunctionPointerType real_fn) {
    return record_egl_interceptor("libGLESv2.so", "glBindFramebuffer", real_fn, hooked_glBindFramebuffer,
                                  s_orig_glBindFramebuffer_gpa);
}

__eglMustCastToProperFunctionPointerType intercept_glViewport(__eglMustCastToProperFunctionPointerType real_fn) {
    return record_egl_interceptor("libGLESv2.so", "glViewport", real_fn, hooked_glViewport, s_orig_glViewport_gpa);
}

__eglMustCastToProperFunctionPointerType intercept_glScissor(__eglMustCastToProperFunctionPointerType real_fn) {
    return record_egl_interceptor("libGLESv2.so", "glScissor", real_fn, hooked_glScissor, s_orig_glScissor_gpa);
}

__eglMustCastToProperFunctionPointerType intercept_eglCreateWindowSurface(__eglMustCastToProperFunctionPointerType real_fn) {
    return record_egl_interceptor("libEGL.so", "eglCreateWindowSurface", real_fn, hooked_eglCreateWindowSurface,
                                  s_orig_eglCreateWindowSurface_gpa);
}

__eglMustCastToProperFunctionPointerType intercept_eglQuerySurface(__eglMustCastToProperFunctionPointerType real_fn) {
    return record_egl_interceptor("libEGL.so", "eglQuerySurface", real_fn, hooked_eglQuerySurface,
                                  s_orig_eglQuerySurface_gpa);
}

__eglMustCastToProperFunctionPointerType intercept_eglMakeCurrent(__eglMustCastToProperFunctionPointerType real_fn) {
    return record_egl_interceptor("libEGL.so", "eglMakeCurrent", real_fn, hooked_eglMakeCurrent,
                                  s_orig_eglMakeCurrent_gpa);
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
        int32_t dummy_w = 0;
        int32_t dummy_h = 0;
        if (!cfg.enabled || !ResolutionController::instance().resolve_expanded_dimensions(w, h, dummy_w, dummy_h)) {
            int32_t scaled_w = ResolutionController::instance().get_active_width();
            int32_t scaled_h = ResolutionController::instance().get_active_height();
            if (!cfg.enabled || (scaled_w > 0 && (w > scaled_w || h > scaled_h))) {
                ResolutionController::instance().record_max_dimensions(w, h);
            }
        }
    }

    return orig_setDestinationFrame ? orig_setDestinationFrame(this_ptr, sc, dst) : this_ptr;
}

using BbqCtorFn = void (*)(void *, const void *, bool);
BbqCtorFn orig_bbq_ctor_c1 = nullptr;
BbqCtorFn orig_bbq_ctor_c2 = nullptr;

void handle_bbq_ctor(const char *variant, void *this_ptr, const void *name, bool updateDestinationFrame, BbqCtorFn orig_fn) {
    LOGD("BLASTBufferQueue %s ctor: this=%p, updateDestinationFrame=%d",
         variant, this_ptr, updateDestinationFrame ? 1 : 0);
    if (orig_fn) {
        orig_fn(this_ptr, name, updateDestinationFrame);
    }
}

void hooked_bbq_ctor_c1(void *this_ptr, const void *name, bool updateDestinationFrame) {
    handle_bbq_ctor("C1", this_ptr, name, updateDestinationFrame, orig_bbq_ctor_c1);
}

void hooked_bbq_ctor_c2(void *this_ptr, const void *name, bool updateDestinationFrame) {
    handle_bbq_ctor("C2", this_ptr, name, updateDestinationFrame, orig_bbq_ctor_c2);
}

using BbqUpdateFn = void (*)(void *, const void *, uint32_t, uint32_t, int32_t);
BbqUpdateFn orig_bbq_update = nullptr;

void hooked_bbq_update(void *this_ptr, const void *sc, uint32_t width, uint32_t height, int32_t format) {
    if (width > 0 && height > 0) {
        int32_t uw = static_cast<int32_t>(width);
        int32_t uh = static_cast<int32_t>(height);
        int32_t dummy_w = 0;
        int32_t dummy_h = 0;
        if (!ResolutionController::instance().resolve_expanded_dimensions(uw, uh, dummy_w, dummy_h)) {
            ResolutionController::instance().record_max_dimensions(uw, uh);
        }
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
    atomic_scale_.store(config_.scale, std::memory_order_release);
    atomic_fixed_w_.store(config_.fixed_width, std::memory_order_release);
    atomic_fixed_h_.store(config_.fixed_height, std::memory_order_release);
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

int32_t ResolutionController::compute_scaled_dim_locked(int32_t queried, int32_t orig_dim, int32_t scaled_dim, int32_t fixed_dim) const {
    return resolution_math::compute_scaled_dim(config_.enabled, config_.scale, fixed_dim, queried, orig_dim, scaled_dim);
}

int32_t ResolutionController::get_scaled_width_locked(int32_t base_width) const {
    return compute_scaled_dim_locked(base_width, orig_w_, scaled_w_, config_.fixed_width);
}

int32_t ResolutionController::get_scaled_height_locked(int32_t base_height) const {
    return compute_scaled_dim_locked(base_height, orig_h_, scaled_h_, config_.fixed_height);
}

int32_t ResolutionController::get_scaled_width(int32_t base_width) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return get_scaled_width_locked(base_width);
}

int32_t ResolutionController::get_scaled_height(int32_t base_height) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return get_scaled_height_locked(base_height);
}

void ResolutionController::get_scaled_dimensions_fast(int32_t base_w, int32_t base_h,
                                                      int32_t &out_w, int32_t &out_h) const {
    bool is_enabled = enabled_.load(std::memory_order_acquire);
    float scale = atomic_scale_.load(std::memory_order_acquire);
    int32_t fixed_w = atomic_fixed_w_.load(std::memory_order_acquire);
    int32_t fixed_h = atomic_fixed_h_.load(std::memory_order_acquire);
    int32_t orig_w = atomic_orig_w_.load(std::memory_order_acquire);
    int32_t orig_h = atomic_orig_h_.load(std::memory_order_acquire);
    int32_t scaled_w = atomic_scaled_w_.load(std::memory_order_acquire);
    int32_t scaled_h = atomic_scaled_h_.load(std::memory_order_acquire);
    out_w = resolution_math::compute_scaled_dim(is_enabled, scale, fixed_w, base_w, orig_w, scaled_w);
    out_h = resolution_math::compute_scaled_dim(is_enabled, scale, fixed_h, base_h, orig_h, scaled_h);
}

void ResolutionController::record_surface_pair_locked(int32_t w, int32_t h) {
    if (w < 64 || h < 64)
        return;
    int32_t target_w = w;
    int32_t target_h = h;
    if (config_.fixed_width > 0 && config_.fixed_height > 0) {
        target_w = config_.fixed_width;
        target_h = config_.fixed_height;
    } else if (config_.scale > 0.05f && config_.scale <= 1.0f) {
        target_w = std::max(2, static_cast<int32_t>(w * config_.scale)) & ~1;
        target_h = std::max(2, static_cast<int32_t>(h * config_.scale)) & ~1;
    } else {
        return;
    }
    if (target_w >= w && target_h >= h)
        return;

    for (auto &pair : surface_pairs_) {
        if (pair.orig_w == w && pair.orig_h == h) {
            pair.scaled_w = target_w;
            pair.scaled_h = target_h;
            return;
        }
    }
    if (surface_pairs_.size() >= 8) {
        surface_pairs_.erase(surface_pairs_.begin());
    }
    surface_pairs_.push_back({ w, h, target_w, target_h });
}

void ResolutionController::record_max_dimensions(int32_t w, int32_t h) {
    if (w <= 0 || h <= 0)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    auto refresh_scaled_locked = [&]() {
        if (config_.enabled && orig_w_ > 0 && orig_h_ > 0) {
            scaled_w_ = get_scaled_width_locked(orig_w_);
            scaled_h_ = get_scaled_height_locked(orig_h_);
        }
    };
    if (orig_w_ == 0 || orig_h_ == 0) {
        orig_w_ = w;
        orig_h_ = h;
        record_surface_pair_locked(w, h);
        refresh_scaled_locked();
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
            surface_pairs_.clear();
            record_surface_pair_locked(w, h);
            refresh_scaled_locked();
            sync_atomics_locked();
        }
        return;
    }
    if (w >= orig_w_ && h >= orig_h_) {
        orig_w_ = w;
        orig_h_ = h;
        refresh_scaled_locked();
        sync_atomics_locked();
    }
    // record inset/cutout surfaces (e.g. 1227x720 on a 1280x720 display) so setDestinationFrame expands them too
    if (w >= (orig_w_ / 2) && h >= (orig_h_ / 2)) {
        record_surface_pair_locked(w, h);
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

bool ResolutionController::get_window_base_dims_locked(ANativeWindow *window, int32_t &out_w, int32_t &out_h) const {
    if (!window)
        return false;
    for (const auto &entry : window_base_dims_) {
        if (entry.window == window) {
            out_w = entry.orig_w;
            out_h = entry.orig_h;
            return entry.orig_w > 0 && entry.orig_h > 0;
        }
    }
    return false;
}

void ResolutionController::record_window_base_dims_locked(ANativeWindow *window, int32_t w, int32_t h) {
    if (!window || w <= 0 || h <= 0)
        return;
    for (const auto &entry : window_base_dims_) {
        if (entry.window == window)
            return;
    }
    if (window_base_dims_.size() >= 8) {
        window_base_dims_.erase(window_base_dims_.begin());
    }
    window_base_dims_.push_back({ window, w, h });
}

bool ResolutionController::resolve_expanded_dimensions_locked(int32_t w, int32_t h, int32_t &out_orig_w, int32_t &out_orig_h) const {
    if (scaled_w_ > 0 && scaled_h_ > 0 && orig_w_ > 0 && orig_h_ > 0 &&
        std::abs(w - scaled_w_) <= 2 && std::abs(h - scaled_h_) <= 2) {
        out_orig_w = orig_w_;
        out_orig_h = orig_h_;
        return true;
    }
    for (const auto &pair : surface_pairs_) {
        if (std::abs(w - pair.scaled_w) <= 2 && std::abs(h - pair.scaled_h) <= 2) {
            out_orig_w = pair.orig_w;
            out_orig_h = pair.orig_h;
            return true;
        }
    }
    return false;
}

bool ResolutionController::resolve_expanded_dimensions(int32_t w, int32_t h, int32_t &out_orig_w, int32_t &out_orig_h) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return resolve_expanded_dimensions_locked(w, h, out_orig_w, out_orig_h);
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
    ensure_runtime_helpers();
    bool log_info = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (window != last_logged_win_ || w != last_logged_w_ || h != last_logged_h_) {
            last_logged_win_ = window;
            last_logged_w_ = w;
            last_logged_h_ = h;
            log_info = true;
        }
    }
    const char *variant = nullptr;
    int res = 0;
    if (orig_nw_setBuffersGeometry) {
        res = orig_nw_setBuffersGeometry(window, w, h, format);
        variant = "nw";
    } else if (orig_android_setBuffersGeometry) {
        res = orig_android_setBuffersGeometry(window, w, h, format);
        variant = "android";
    } else if (auto fn = s_helper_setBuffersGeometry.load(std::memory_order_acquire)) {
        res = fn(window, w, h, format);
        variant = "fallback";
    }
    if (variant) {
        if (log_info) {
            LOGI("ANativeWindow_setBuffersGeometry (%s) on %p: %dx%d (format=%d, res=%d)",
                 variant, window, w, h, format, res);
        } else {
            LOGD("ANativeWindow_setBuffersGeometry (%s) on %p: %dx%d (format=%d, res=%d)",
                 variant, window, w, h, format, res);
        }
    }
    if (auto set_scale_fn = s_surface_setScalingMode.load(std::memory_order_acquire)) {
        int scale_res = set_scale_fn(window, 1);
        if (log_info) {
            LOGI("Surface::setScalingMode(SCALE_TO_WINDOW) on %p: res=%d", window, scale_res);
        } else {
            LOGD("Surface::setScalingMode(SCALE_TO_WINDOW) on %p: res=%d", window, scale_res);
        }
    }
}

void ResolutionController::on_native_window_acquired(ANativeWindow *window) {
    if (!window)
        return;

    ensure_runtime_helpers();
    GetDimensionFn get_w = orig_nw_getWidth ? orig_nw_getWidth
                         : (orig_android_getWidth ? orig_android_getWidth : s_helper_getWidth.load(std::memory_order_acquire));
    GetDimensionFn get_h = orig_nw_getHeight ? orig_nw_getHeight
                         : (orig_android_getHeight ? orig_android_getHeight : s_helper_getHeight.load(std::memory_order_acquire));
    GetDimensionFn get_fmt = s_helper_getFormat.load(std::memory_order_acquire);

    int32_t query_w = get_w ? get_w(window) : 0;
    int32_t query_h = get_h ? get_h(window) : 0;
    int32_t query_fmt = get_fmt ? get_fmt(window) : 0;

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

        int32_t win_orig_w = 0;
        int32_t win_orig_h = 0;
        if (!get_window_base_dims_locked(window, win_orig_w, win_orig_h) && query_w > 0 && query_h > 0) {
            int32_t expanded_w = 0;
            int32_t expanded_h = 0;
            if (resolve_expanded_dimensions_locked(query_w, query_h, expanded_w, expanded_h)) {
                win_orig_w = expanded_w;
                win_orig_h = expanded_h;
            } else {
                win_orig_w = query_w;
                win_orig_h = query_h;
            }
            record_window_base_dims_locked(window, win_orig_w, win_orig_h);
            record_surface_pair_locked(win_orig_w, win_orig_h);
            if (orig_w_ == 0) {
                orig_w_ = win_orig_w;
                orig_h_ = win_orig_h;
                format_ = query_fmt;
            } else if (format_ == 0 && query_fmt != 0) {
                format_ = query_fmt;
            }
            LOGI("native window acquired: %p, base dimensions %dx%d, format=%d",
                 window, win_orig_w, win_orig_h, query_fmt);
        } else if (format_ == 0 && query_fmt != 0) {
            format_ = query_fmt;
        }

        int32_t base_w = (win_orig_w > 0) ? win_orig_w : ((orig_w_ > 0) ? orig_w_ : query_w);
        int32_t base_h = (win_orig_h > 0) ? win_orig_h : ((orig_h_ > 0) ? orig_h_ : query_h);
        if (config_.enabled && base_w > 0 && base_h > 0) {
            target_w = get_scaled_width_locked(base_w);
            target_h = get_scaled_height_locked(base_h);
            scaled_w_ = target_w;
            scaled_h_ = target_h;
            apply_fmt = (query_fmt != 0) ? query_fmt : format_;
            if (config_.mode == ResolutionMode::AUTO || config_.mode == ResolutionMode::BUFFER) {
                const bool already_applied = (window == last_applied_win_ &&
                                              last_applied_w_ == target_w &&
                                              last_applied_h_ == target_h &&
                                              (query_w <= 0 || (query_w == target_w && query_h == target_h)));
                should_apply = !already_applied;
                if (should_apply) {
                    last_applied_win_ = window;
                    last_applied_w_ = target_w;
                    last_applied_h_ = target_h;
                }
            }
        }
        sync_atomics_locked();
    }

    if (should_apply) {
        apply_buffer_geometry(window, target_w, target_h, apply_fmt);
    }
}

void ResolutionController::reload_config_from_file() {
    std::string pkg;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pkg = package_name_;
    }

    cJSON *root = jni_utils::read_app_cache_json(pkg);
    if (!root)
        return;

    ANativeWindow *win_to_update = nullptr;
    int32_t win_target_w = 0;
    int32_t win_target_h = 0;
    int32_t apply_fmt = 0;

    cJSON *res_obj = cJSON_GetObjectItem(root, "resolution");
    if (res_obj) {
        std::lock_guard<std::mutex> lock(mutex_);
        ResolutionMode prev_mode = config_.mode;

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

        if (hooks_installed_.load(std::memory_order_acquire)) {
            res_dirty_.store(true, std::memory_order_release);
        }

        int32_t active_orig_w = 0;
        int32_t active_orig_h = 0;
        if (!get_window_base_dims_locked(active_window_, active_orig_w, active_orig_h)) {
            active_orig_w = orig_w_;
            active_orig_h = orig_h_;
        }

        if (active_orig_w > 0 && active_orig_h > 0) {
            // recompute cached scaled sizes for any tracked cutout/secondary surfaces
            for (const auto &pair : surface_pairs_) {
                record_surface_pair_locked(pair.orig_w, pair.orig_h);
            }
            int32_t target_w = get_scaled_width_locked(active_orig_w);
            int32_t target_h = get_scaled_height_locked(active_orig_h);
            scaled_w_ = target_w;
            scaled_h_ = target_h;
            apply_fmt = format_;
            if (active_window_) {
                if (config_.mode != ResolutionMode::VIEWPORT) {
                    win_target_w = target_w;
                    win_target_h = target_h;
                    acquire_window_ref(active_window_);
                    win_to_update = active_window_;
                } else if (prev_mode != ResolutionMode::VIEWPORT) {
                    // restore full swapchain size when switching live into viewport mode
                    win_target_w = active_orig_w;
                    win_target_h = active_orig_h;
                    acquire_window_ref(active_window_);
                    win_to_update = active_window_;
                }
                if (win_to_update) {
                    last_applied_win_ = active_window_;
                    last_applied_w_ = win_target_w;
                    last_applied_h_ = win_target_h;
                }
            }
        }
        sync_atomics_locked();
    }
    cJSON_Delete(root);

    if (win_to_update) {
        apply_buffer_geometry(win_to_update, win_target_w, win_target_h, apply_fmt);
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
                                                   "(Landroid/app/Activity;ZZFII)V");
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
    bool scale_surfaces = config_.enabled && config_.mode != ResolutionMode::VIEWPORT;
    bool scale_touch = config_.enabled;
    env->CallStaticVoidMethod(hook_class_, apply_resolution_mid_, activity,
                              static_cast<jboolean>(scale_surfaces),
                              static_cast<jboolean>(scale_touch),
                              static_cast<jfloat>(config_.scale),
                              static_cast<jint>(config_.fixed_width),
                              static_cast<jint>(config_.fixed_height));
    jni_utils::clear_if_exception(env, "ResolutionHook.applyResolutionScale");
    LOGI("applied Java ResolutionHook: surfaces=%d, touch=%d, scale=%.2f, fixed=%dx%d",
         scale_surfaces ? 1 : 0, scale_touch ? 1 : 0, config_.scale, config_.fixed_width, config_.fixed_height);
}

void ResolutionController::on_frame() {
    // skip HWUI RenderThread so overlay swaps do not drive SurfaceHolder scaling early
    if (is_hwui_render_thread()) {
        return;
    }
    if (consume_resolution_reload_flag()) {
        reload_config_from_file();
    }
    if (res_dirty_.exchange(false, std::memory_order_acq_rel)) {
        JNIEnv *env = jni_utils::get_jni_env();
        if (!env)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (load_dex_class_locked(env)) {
            jobject act = jni_utils::get_foreground_activity(env);
            if (act) {
                apply_resolution_to_activity_locked(env, act);
                env->DeleteLocalRef(act);
            }
        }
    }
}

namespace {

using GlIsEnabledFn = GLboolean (*)(GLenum);
using GlEnableDisableFn = void (*)(GLenum);
using GlGenIdsFn = void (*)(GLsizei, GLuint *);
using GlBindRenderbufferFn = void (*)(GLenum, GLuint);
using GlRenderbufferStorageFn = void (*)(GLenum, GLenum, GLsizei, GLsizei);
using GlFramebufferRenderbufferFn = void (*)(GLenum, GLenum, GLenum, GLuint);
using GlIsFramebufferFn = GLboolean (*)(GLuint);
using GlBlitFramebufferFn = void (*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
using EglGetCurrentContextFn = EGLContext (*)();

struct GlesBlitProcs {
    EglGetCurrentContextFn eglGetCurrentContext = nullptr;
    GlGetIntegervFn glGetIntegerv = nullptr;
    GlIsEnabledFn glIsEnabled = nullptr;
    GlEnableDisableFn glEnable = nullptr;
    GlEnableDisableFn glDisable = nullptr;
    GlGenIdsFn glGenFramebuffers = nullptr;
    GlBindFramebufferFn glBindFramebuffer = nullptr;
    GlIsFramebufferFn glIsFramebuffer = nullptr;
    GlGenIdsFn glGenRenderbuffers = nullptr;
    GlBindRenderbufferFn glBindRenderbuffer = nullptr;
    GlRenderbufferStorageFn glRenderbufferStorage = nullptr;
    GlFramebufferRenderbufferFn glFramebufferRenderbuffer = nullptr;
    GlBlitFramebufferFn glBlitFramebuffer = nullptr;
    bool valid = false;
};

GlesBlitProcs &get_gles_blit_procs() {
    static GlesBlitProcs procs;
    static std::atomic<bool> resolved { false };
    static std::mutex resolve_mutex;
    if (resolved.load(std::memory_order_acquire))
        return procs;

    std::lock_guard<std::mutex> lock(resolve_mutex);
    if (resolved.load(std::memory_order_relaxed))
        return procs;

    using EglGetProcAddrFn = __eglMustCastToProperFunctionPointerType (*)(const char *);
    void *egl = dlopen("libEGL.so", RTLD_NOW | RTLD_NOLOAD);
    void *gles2 = dlopen("libGLESv2.so", RTLD_NOW | RTLD_NOLOAD);
    void *gles3 = dlopen("libGLESv3.so", RTLD_NOW | RTLD_NOLOAD);

    EglGetProcAddrFn gpa = egl ? reinterpret_cast<EglGetProcAddrFn>(dlsym(egl, "eglGetProcAddress")) : nullptr;
    auto resolve_gl = [&](const char *name) -> void * {
        void *fn = gles3 ? dlsym(gles3, name) : nullptr;
        if (!fn && gles2)
            fn = dlsym(gles2, name);
        if (!fn && gpa)
            fn = reinterpret_cast<void *>(gpa(name));
        return fn;
    };

    if (egl && (gles2 || gles3 || gpa)) {
        procs.eglGetCurrentContext = reinterpret_cast<EglGetCurrentContextFn>(dlsym(egl, "eglGetCurrentContext"));
        procs.glGetIntegerv = reinterpret_cast<GlGetIntegervFn>(resolve_gl("glGetIntegerv"));
        procs.glIsEnabled = reinterpret_cast<GlIsEnabledFn>(resolve_gl("glIsEnabled"));
        procs.glEnable = reinterpret_cast<GlEnableDisableFn>(resolve_gl("glEnable"));
        procs.glDisable = reinterpret_cast<GlEnableDisableFn>(resolve_gl("glDisable"));
        procs.glGenFramebuffers = reinterpret_cast<GlGenIdsFn>(resolve_gl("glGenFramebuffers"));
        procs.glBindFramebuffer = reinterpret_cast<GlBindFramebufferFn>(resolve_gl("glBindFramebuffer"));
        procs.glIsFramebuffer = reinterpret_cast<GlIsFramebufferFn>(resolve_gl("glIsFramebuffer"));
        procs.glGenRenderbuffers = reinterpret_cast<GlGenIdsFn>(resolve_gl("glGenRenderbuffers"));
        procs.glBindRenderbuffer = reinterpret_cast<GlBindRenderbufferFn>(resolve_gl("glBindRenderbuffer"));
        procs.glRenderbufferStorage = reinterpret_cast<GlRenderbufferStorageFn>(resolve_gl("glRenderbufferStorage"));
        procs.glFramebufferRenderbuffer = reinterpret_cast<GlFramebufferRenderbufferFn>(resolve_gl("glFramebufferRenderbuffer"));
        procs.glBlitFramebuffer = reinterpret_cast<GlBlitFramebufferFn>(resolve_gl("glBlitFramebuffer"));

        procs.valid = procs.eglGetCurrentContext && procs.glGetIntegerv && procs.glIsEnabled &&
                      procs.glEnable && procs.glDisable && procs.glGenFramebuffers &&
                      (orig_glBindFramebuffer || procs.glBindFramebuffer) &&
                      procs.glGenRenderbuffers && procs.glBindRenderbuffer &&
                      procs.glRenderbufferStorage && procs.glFramebufferRenderbuffer &&
                      procs.glBlitFramebuffer;
        if (!procs.valid) {
            LOGW("GLES3 blit procs incomplete: egl=%p gles2=%p gles3=%p gpa=%p ctx=%p getint=%p blit=%p fbo=%p rbo=%p",
                 egl, gles2, gles3, reinterpret_cast<void *>(gpa),
                 reinterpret_cast<void *>(procs.eglGetCurrentContext),
                 reinterpret_cast<void *>(procs.glGetIntegerv),
                 reinterpret_cast<void *>(procs.glBlitFramebuffer),
                 reinterpret_cast<void *>(procs.glGenFramebuffers),
                 reinterpret_cast<void *>(procs.glGenRenderbuffers));
        }
    } else {
        LOGW("GLES3 blit libs unavailable: egl=%p gles2=%p gles3=%p gpa=%p",
             egl, gles2, gles3, reinterpret_cast<void *>(gpa));
    }
    if (egl)
        dlclose(egl);
    if (gles2)
        dlclose(gles2);
    if (gles3)
        dlclose(gles3);
    resolved.store(true, std::memory_order_release);
    return procs;
}

bool query_raw_egl_surface_size(EGLDisplay dpy, EGLSurface surf, int32_t &out_w, int32_t &out_h) {
    // use public libEGL.so orig pointer so dpy/surf wrappers translate to driver handles,
    // while bypassing nested query filtering when libEGL delegates to vendor ICD hooks
    struct RawQueryScope {
        bool prev = t_bypass_query_filter;
        RawQueryScope() { t_bypass_query_filter = true; }
        ~RawQueryScope() { t_bypass_query_filter = prev; }
    } scope;

    EglQuerySurfaceFn fn = s_orig_eglQuerySurface_gpa.load(std::memory_order_acquire);
    if (!fn)
        fn = orig_eglQuerySurface;
    if (!fn)
        return false;
    EGLint w = 0;
    EGLint h = 0;
    if (!fn(dpy, surf, EGL_WIDTH, &w) || !fn(dpy, surf, EGL_HEIGHT, &h) || w <= 0 || h <= 0)
        return false;
    out_w = static_cast<int32_t>(w);
    out_h = static_cast<int32_t>(h);
    return true;
}

} // namespace

void ResolutionController::on_pre_egl_swap(void *egl_display, void *egl_surface) {
    t_clamped_fbo0_this_frame = false;

    if (!enabled_.load(std::memory_order_acquire) ||
        atomic_mode_.load(std::memory_order_acquire) != ResolutionMode::VIEWPORT ||
        is_hwui_render_thread()) {
        return;
    }

    int32_t surf_w = 0;
    int32_t surf_h = 0;
    if (!query_raw_egl_surface_size(static_cast<EGLDisplay>(egl_display),
                                      static_cast<EGLSurface>(egl_surface), surf_w, surf_h)) {
        return;
    }

    int32_t src_w = 0;
    int32_t src_h = 0;
    get_scaled_dimensions_fast(surf_w, surf_h, src_w, src_h);
    if (!resolution_math::should_upscale_viewport(src_w, src_h, surf_w, surf_h)) {
        return;
    }

    const GlesBlitProcs &procs = get_gles_blit_procs();
    if (!procs.valid)
        return;

    EGLContext cur_ctx = procs.eglGetCurrentContext();
    if (cur_ctx == EGL_NO_CONTEXT) {
        return;
    }

    GlBindFramebufferFn bind_fb = orig_gl3BindFramebuffer ? orig_gl3BindFramebuffer
                                : (orig_glBindFramebuffer ? orig_glBindFramebuffer : procs.glBindFramebuffer);

    thread_local EGLContext t_blit_ctx = EGL_NO_CONTEXT;
    thread_local uint64_t t_blit_ctx_epoch = 0;
    thread_local GLuint t_blit_fbo = 0;
    thread_local GLuint t_blit_rbo = 0;
    thread_local int32_t t_blit_w = 0;
    thread_local int32_t t_blit_h = 0;

    GLint prev_read_fbo = 0;
    GLint prev_draw_fbo = 0;
    procs.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read_fbo);
    procs.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_draw_fbo);

    bool scissor_was_enabled = (procs.glIsEnabled(GL_SCISSOR_TEST) != GL_FALSE);
    if (scissor_was_enabled) {
        procs.glDisable(GL_SCISSOR_TEST);
    }

    // skip per-frame glIsFramebuffer check when context and eglMakeCurrent epoch are unchanged
    bool fbo_alive = false;
    if (t_blit_fbo != 0 && t_blit_ctx == cur_ctx) {
        if (t_blit_ctx_epoch == t_context_epoch) {
            fbo_alive = true;
        } else if (!procs.glIsFramebuffer || procs.glIsFramebuffer(t_blit_fbo) != GL_FALSE) {
            t_blit_ctx_epoch = t_context_epoch;
            fbo_alive = true;
        }
    }
    if (!fbo_alive) {
        t_blit_fbo = 0;
        t_blit_rbo = 0;
        t_blit_w = 0;
        t_blit_h = 0;
        procs.glGenFramebuffers(1, &t_blit_fbo);
        procs.glGenRenderbuffers(1, &t_blit_rbo);
        t_blit_ctx = cur_ctx;
        t_blit_ctx_epoch = t_context_epoch;
    }

    if (t_blit_w != src_w || t_blit_h != src_h) {
        GLint prev_rbo = 0;
        procs.glGetIntegerv(GL_RENDERBUFFER_BINDING, &prev_rbo);
        procs.glBindRenderbuffer(GL_RENDERBUFFER, t_blit_rbo);
        procs.glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, src_w, src_h);
        bind_fb(GL_DRAW_FRAMEBUFFER, t_blit_fbo);
        procs.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, t_blit_rbo);
        procs.glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(prev_rbo));
        t_blit_w = src_w;
        t_blit_h = src_h;
    }

    // copy clamped bottom-left FBO 0 region into scratch FBO, then upscale fullscreen onto FBO 0
    static std::atomic<uint64_t> s_blit_count { 0 };
    uint64_t bc = s_blit_count.fetch_add(1, std::memory_order_relaxed) + 1;
    if (bc <= 3) {
        LOGI("VIEWPORT pre-swap FBO 0 upscale: %dx%d -> %dx%d", src_w, src_h, surf_w, surf_h);
    }
    bind_fb(GL_READ_FRAMEBUFFER, 0);
    bind_fb(GL_DRAW_FRAMEBUFFER, t_blit_fbo);
    procs.glBlitFramebuffer(0, 0, src_w, src_h, 0, 0, src_w, src_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);

    bind_fb(GL_READ_FRAMEBUFFER, t_blit_fbo);
    bind_fb(GL_DRAW_FRAMEBUFFER, 0);
    procs.glBlitFramebuffer(0, 0, src_w, src_h, 0, 0, surf_w, surf_h, GL_COLOR_BUFFER_BIT, GL_LINEAR);

    bind_fb(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prev_read_fbo));
    bind_fb(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prev_draw_fbo));
    if (scissor_was_enabled) {
        procs.glEnable(GL_SCISSOR_TEST);
    }
}

void ResolutionController::install_hooks() {
    if (hooks_installed_.exchange(true, std::memory_order_acq_rel))
        return;

    auto &reg = HookRegistry::instance();
    reg.init_shadowhook();
    LOGI("installing extended resolution control hooks");

    ensure_runtime_helpers();

    void *gles_handle = dlopen("libGLESv2.so", RTLD_NOW | RTLD_NOLOAD);
    if (gles_handle) {
        auto fn = reinterpret_cast<GlGetIntegervFn>(dlsym(gles_handle, "glGetIntegerv"));
        if (fn) {
            orig_glGetIntegerv.store(fn, std::memory_order_release);
        }
        dlclose(gles_handle);
    }

    int api_level = android_get_device_api_level();
    s_api_level.store(api_level, std::memory_order_release);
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

    // hook nativewindow in libnativewindow.so (ANativeWindow_fromSurface lives in libandroid.so)
    reg.hook_symbol("libnativewindow.so", "ANativeWindow_setBuffersGeometry",
                    reinterpret_cast<void *>(hooked_nw_ANativeWindow_setBuffersGeometry),
                    reinterpret_cast<void **>(&orig_nw_setBuffersGeometry));

    reg.hook_symbol("libnativewindow.so", "ANativeWindow_getWidth",
                    reinterpret_cast<void *>(hooked_nw_ANativeWindow_getWidth),
                    reinterpret_cast<void **>(&orig_nw_getWidth));

    reg.hook_symbol("libnativewindow.so", "ANativeWindow_getHeight",
                    reinterpret_cast<void *>(hooked_nw_ANativeWindow_getHeight),
                    reinterpret_cast<void **>(&orig_nw_getHeight));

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

    // hook GLES viewport, scissor, and framebuffer binding across ES 2 and ES 3
    reg.hook_symbol("libGLESv2.so", "glBindFramebuffer",
                    reinterpret_cast<void *>(hooked_glBindFramebuffer),
                    reinterpret_cast<void **>(&orig_glBindFramebuffer));

    reg.hook_symbol("libGLESv2.so", "glViewport",
                    reinterpret_cast<void *>(hooked_glViewport),
                    reinterpret_cast<void **>(&orig_glViewport));

    reg.hook_symbol("libGLESv2.so", "glScissor",
                    reinterpret_cast<void *>(hooked_glScissor),
                    reinterpret_cast<void **>(&orig_glScissor));

    reg.hook_symbol("libGLESv3.so", "glBindFramebuffer",
                    reinterpret_cast<void *>(hooked_gl3BindFramebuffer),
                    reinterpret_cast<void **>(&orig_gl3BindFramebuffer));

    reg.hook_symbol("libGLESv3.so", "glViewport",
                    reinterpret_cast<void *>(hooked_gl3Viewport),
                    reinterpret_cast<void **>(&orig_gl3Viewport));

    reg.hook_symbol("libGLESv3.so", "glScissor",
                    reinterpret_cast<void *>(hooked_gl3Scissor),
                    reinterpret_cast<void **>(&orig_gl3Scissor));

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

    reg.register_egl_proc_interceptor("glBindFramebuffer", intercept_glBindFramebuffer);
    reg.register_egl_proc_interceptor("glViewport", intercept_glViewport);
    reg.register_egl_proc_interceptor("glScissor", intercept_glScissor);
    reg.register_egl_proc_interceptor("eglCreateWindowSurface", intercept_eglCreateWindowSurface);
    reg.register_egl_proc_interceptor("eglQuerySurface", intercept_eglQuerySurface);
    reg.register_egl_proc_interceptor("eglMakeCurrent", intercept_eglMakeCurrent);
}

void ResolutionController::post_specialize() {
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled = config_.enabled;
    }
    if (!enabled) {
        return;
    }
    install_hooks();
    res_dirty_.store(true, std::memory_order_release);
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
