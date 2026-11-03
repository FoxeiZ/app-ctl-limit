#include "resolution_controller.hpp"
#include "resolution_hook_dex.hpp"
#include "../config.hpp"
#include "thirdparty/cJSON/cJSON.h"
#include <shadowhook.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <algorithm>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <fstream>
#include <sstream>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#define TAG "ZygiskThrottlerResolution"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

using SetBuffersGeometryFn = int32_t (*)(ANativeWindow *, int32_t, int32_t, int32_t);
using GetDimensionFn = int32_t (*)(ANativeWindow *);
using EglCreateWindowSurfaceFn = EGLSurface (*)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
using EglQuerySurfaceFn = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint *);
using ANativeWindowFromSurfaceFn = ANativeWindow *(*)(JNIEnv *, jobject);
using VkCreateAndroidSurfaceKHRFn = VkResult (*)(VkInstance, const VkAndroidSurfaceCreateInfoKHR *, const VkAllocationCallbacks *, VkSurfaceKHR *);
using SurfaceSetScalingModeFn = int (*)(void *, int);
using GlViewportFn = void (*)(GLint, GLint, GLsizei, GLsizei);
using GlScissorFn = void (*)(GLint, GLint, GLsizei, GLsizei);
using GlGetIntegervFn = void (*)(GLenum, GLint *);

static SurfaceSetScalingModeFn s_surface_setScalingMode = nullptr;

static SetBuffersGeometryFn orig_nw_setBuffersGeometry = nullptr;
static SetBuffersGeometryFn orig_android_setBuffersGeometry = nullptr;

static GetDimensionFn orig_nw_getWidth = nullptr;
static GetDimensionFn orig_android_getWidth = nullptr;

static GetDimensionFn orig_nw_getHeight = nullptr;
static GetDimensionFn orig_android_getHeight = nullptr;

static GetDimensionFn orig_nw_getFormat = nullptr;
static GetDimensionFn orig_android_getFormat = nullptr;

static ANativeWindowFromSurfaceFn orig_nw_fromSurface = nullptr;
static ANativeWindowFromSurfaceFn orig_android_fromSurface = nullptr;

static EglCreateWindowSurfaceFn orig_eglCreateWindowSurface = nullptr;
static EglCreateWindowSurfaceFn orig_vendor_eglCreateWindowSurface = nullptr;
static EglQuerySurfaceFn orig_eglQuerySurface = nullptr;
static EglQuerySurfaceFn orig_vendor_eglQuerySurface = nullptr;

static VkCreateAndroidSurfaceKHRFn orig_vkCreateAndroidSurfaceKHR = nullptr;

static GlViewportFn orig_glViewport = nullptr;
static GlScissorFn orig_glScissor = nullptr;
static GlGetIntegervFn orig_glGetIntegerv = nullptr;

static int32_t handle_setBuffersGeometry(ANativeWindow *window, int32_t width, int32_t height, int32_t format, SetBuffersGeometryFn orig_fn) {
    const auto &cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && (cfg.mode == ResolutionMode::AUTO || cfg.mode == ResolutionMode::BUFFER)) {
        if (width <= 0 || height <= 0) {
            if (orig_fn) {
                return orig_fn(window, width, height, format);
            }
            return 0;
        }

        // if dimensions already match target, pass through without re-scaling
        if (ResolutionController::instance().is_target_dimension(width, height)) {
            if (s_surface_setScalingMode) {
                s_surface_setScalingMode(window, 1);
            }
            if (orig_fn) {
                return orig_fn(window, width, height, format);
            }
            return 0;
        }

        // update original dimensions if incoming width is larger
        int32_t current_orig_w = ResolutionController::instance().get_orig_width();
        int32_t current_orig_h = ResolutionController::instance().get_orig_height();
        if (width > current_orig_w) {
            ResolutionController::instance().record_max_dimensions(width, height);
            current_orig_w = width;
            current_orig_h = height;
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

        if (orig_fn) {
            return orig_fn(window, target_w, target_h, format);
        }
    }

    if (orig_fn) {
        return orig_fn(window, width, height, format);
    }
    return 0;
}

static int32_t hooked_nw_ANativeWindow_setBuffersGeometry(ANativeWindow *window, int32_t width, int32_t height, int32_t format) {
    return handle_setBuffersGeometry(window, width, height, format, orig_nw_setBuffersGeometry);
}

static int32_t hooked_android_ANativeWindow_setBuffersGeometry(ANativeWindow *window, int32_t width, int32_t height, int32_t format) {
    return handle_setBuffersGeometry(window, width, height, format, orig_android_setBuffersGeometry);
}

static int32_t handle_getWidth(ANativeWindow *window, GetDimensionFn orig_fn) {
    int32_t real_w = orig_fn ? orig_fn(window) : 0;
    const auto &cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && (cfg.mode == ResolutionMode::AUTO || cfg.mode == ResolutionMode::VIEWPORT) && real_w > 0) {
        return ResolutionController::instance().get_scaled_width(real_w);
    }
    return real_w;
}

static int32_t hooked_nw_ANativeWindow_getWidth(ANativeWindow *window) {
    return handle_getWidth(window, orig_nw_getWidth);
}

static int32_t hooked_android_ANativeWindow_getWidth(ANativeWindow *window) {
    return handle_getWidth(window, orig_android_getWidth);
}

static int32_t handle_getHeight(ANativeWindow *window, GetDimensionFn orig_fn) {
    int32_t real_h = orig_fn ? orig_fn(window) : 0;
    const auto &cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && (cfg.mode == ResolutionMode::AUTO || cfg.mode == ResolutionMode::VIEWPORT) && real_h > 0) {
        return ResolutionController::instance().get_scaled_height(real_h);
    }
    return real_h;
}

static int32_t hooked_nw_ANativeWindow_getHeight(ANativeWindow *window) {
    return handle_getHeight(window, orig_nw_getHeight);
}

static int32_t hooked_android_ANativeWindow_getHeight(ANativeWindow *window) {
    return handle_getHeight(window, orig_android_getHeight);
}

static ANativeWindow *handle_fromSurface(JNIEnv *env, jobject surface, ANativeWindowFromSurfaceFn orig_fn) {
    ANativeWindow *win = orig_fn ? orig_fn(env, surface) : nullptr;
    if (win) {
        ResolutionController::instance().on_native_window_acquired(win);
    }
    return win;
}

static ANativeWindow *hooked_nw_ANativeWindow_fromSurface(JNIEnv *env, jobject surface) {
    return handle_fromSurface(env, surface, orig_nw_fromSurface);
}

static ANativeWindow *hooked_android_ANativeWindow_fromSurface(JNIEnv *env, jobject surface) {
    return handle_fromSurface(env, surface, orig_android_fromSurface);
}

static EGLSurface hooked_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list) {
    if (win) {
        ResolutionController::instance().on_native_window_acquired(static_cast<ANativeWindow *>(win));
    }
    if (orig_eglCreateWindowSurface) {
        return orig_eglCreateWindowSurface(dpy, config, win, attrib_list);
    }
    return EGL_NO_SURFACE;
}

static EGLSurface hooked_vendor_eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list) {
    if (win) {
        ResolutionController::instance().on_native_window_acquired(static_cast<ANativeWindow *>(win));
    }
    if (orig_vendor_eglCreateWindowSurface) {
        return orig_vendor_eglCreateWindowSurface(dpy, config, win, attrib_list);
    }
    if (orig_eglCreateWindowSurface) {
        return orig_eglCreateWindowSurface(dpy, config, win, attrib_list);
    }
    return EGL_NO_SURFACE;
}

static EGLBoolean hooked_eglQuerySurface(EGLDisplay dpy, EGLSurface surf, EGLint attribute, EGLint *value) {
    EGLBoolean ret = orig_eglQuerySurface ? orig_eglQuerySurface(dpy, surf, attribute, value) : EGL_FALSE;
    if (ret && value) {
        ResolutionController::instance().filter_surface_query(attribute, value);
    }
    return ret;
}

static EGLBoolean hooked_vendor_eglQuerySurface(EGLDisplay dpy, EGLSurface surf, EGLint attribute, EGLint *value) {
    EGLBoolean ret = orig_vendor_eglQuerySurface ? orig_vendor_eglQuerySurface(dpy, surf, attribute, value) : EGL_FALSE;
    if (ret && value) {
        ResolutionController::instance().filter_surface_query(attribute, value);
    }
    return ret;
}
static VkResult hooked_vkCreateAndroidSurfaceKHR(VkInstance instance, const VkAndroidSurfaceCreateInfoKHR *pCreateInfo,
                                                 const VkAllocationCallbacks *pAllocator, VkSurfaceKHR *pSurface) {
    if (pCreateInfo && pCreateInfo->window) {
        ResolutionController::instance().on_native_window_acquired(pCreateInfo->window);
    }
    if (orig_vkCreateAndroidSurfaceKHR) {
        return orig_vkCreateAndroidSurfaceKHR(instance, pCreateInfo, pAllocator, pSurface);
    }
    return VK_SUCCESS;
}

static void hooked_glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    const auto &cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && cfg.mode == ResolutionMode::VIEWPORT) {
        GLint current_fbo = 0;
        if (orig_glGetIntegerv) {
            orig_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &current_fbo);
        }
        if (current_fbo == 0) {
            int32_t active_w = ResolutionController::instance().get_active_width();
            int32_t active_h = ResolutionController::instance().get_active_height();
            int32_t orig_w = ResolutionController::instance().get_orig_width();
            int32_t orig_h = ResolutionController::instance().get_orig_height();

            if (active_w > 0 && active_h > 0 && (width > active_w || height > active_h)) {
                float sx = static_cast<float>(active_w) / static_cast<float>(orig_w > 0 ? orig_w : width);
                float sy = static_cast<float>(active_h) / static_cast<float>(orig_h > 0 ? orig_h : height);
                GLint nx = static_cast<GLint>(x * sx);
                GLint ny = static_cast<GLint>(y * sy);
                GLsizei nw = static_cast<GLsizei>(width * sx);
                GLsizei nh = static_cast<GLsizei>(height * sy);

                static uint64_t s_vp_count = 0;
                if (++s_vp_count <= 5 || s_vp_count % 120 == 0) {
                    LOGI("glViewport clamped FBO 0: (%d,%d %dx%d) -> (%d,%d %dx%d)",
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

static void hooked_glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    const auto &cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && cfg.mode == ResolutionMode::VIEWPORT) {
        GLint current_fbo = 0;
        if (orig_glGetIntegerv) {
            orig_glGetIntegerv(GL_FRAMEBUFFER_BINDING, &current_fbo);
        }
        if (current_fbo == 0) {
            int32_t active_w = ResolutionController::instance().get_active_width();
            int32_t active_h = ResolutionController::instance().get_active_height();
            int32_t orig_w = ResolutionController::instance().get_orig_width();
            int32_t orig_h = ResolutionController::instance().get_orig_height();

            if (active_w > 0 && active_h > 0 && (width > active_w || height > active_h)) {
                float sx = static_cast<float>(active_w) / static_cast<float>(orig_w > 0 ? orig_w : width);
                float sy = static_cast<float>(active_h) / static_cast<float>(orig_h > 0 ? orig_h : height);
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
static SetDestinationFrameFn orig_setDestinationFrame = nullptr;

static void *hooked_setDestinationFrame(void *this_ptr, const void *sc, const AndroidRect &dst) {
    int32_t w = dst.right - dst.left;
    int32_t h = dst.bottom - dst.top;
    if (w > 0 && h > 0) {
        const auto &cfg = ResolutionController::instance().get_config();
        int32_t scaled_w = ResolutionController::instance().get_active_width();
        int32_t scaled_h = ResolutionController::instance().get_active_height();
        if (!cfg.enabled || (scaled_w > 0 && (w > scaled_w || h > scaled_h))) {
            ResolutionController::instance().record_max_dimensions(w, h);
        }
    }
    const auto &cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && (cfg.mode == ResolutionMode::AUTO || cfg.mode == ResolutionMode::BUFFER)) {
        int32_t orig_w = ResolutionController::instance().get_orig_width();
        int32_t orig_h = ResolutionController::instance().get_orig_height();
        if (orig_w > 0 && orig_h > 0 && w > 0 && h > 0 && (w < orig_w || h < orig_h)) {
            static uint64_t s_log_count = 0;
            if (++s_log_count <= 5 || s_log_count % 60 == 0) {
                LOGI("BLAST setDestinationFrame: intercepted [%d,%d - %d,%d] (%dx%d) -> expanded to [%d,%d - %d,%d] (%dx%d)",
                     dst.left, dst.top, dst.right, dst.bottom, w, h,
                     dst.left, dst.top, dst.left + orig_w, dst.top + orig_h, orig_w, orig_h);
            }
            AndroidRect expanded_dst { dst.left, dst.top, dst.left + orig_w, dst.top + orig_h };
            if (orig_setDestinationFrame) {
                return orig_setDestinationFrame(this_ptr, sc, expanded_dst);
            }
        }
    }
    if (orig_setDestinationFrame) {
        return orig_setDestinationFrame(this_ptr, sc, dst);
    }
    return this_ptr;
}

using BbqCtorFn = void (*)(void *, const void *, bool);
static BbqCtorFn orig_bbq_ctor_c1 = nullptr;
static BbqCtorFn orig_bbq_ctor_c2 = nullptr;

static void hooked_bbq_ctor_c1(void *this_ptr, const void *name, bool updateDestinationFrame) {
    const auto &cfg = ResolutionController::instance().get_config();
    bool should_update = cfg.enabled ? true : updateDestinationFrame;
    LOGI("BLASTBufferQueue C1 ctor: this=%p, updateDestinationFrame=%d -> %d",
         this_ptr, updateDestinationFrame ? 1 : 0, should_update ? 1 : 0);
    if (orig_bbq_ctor_c1) {
        orig_bbq_ctor_c1(this_ptr, name, should_update);
    }
}

static void hooked_bbq_ctor_c2(void *this_ptr, const void *name, bool updateDestinationFrame) {
    const auto &cfg = ResolutionController::instance().get_config();
    bool should_update = cfg.enabled ? true : updateDestinationFrame;
    LOGI("BLASTBufferQueue C2 ctor: this=%p, updateDestinationFrame=%d -> %d",
         this_ptr, updateDestinationFrame ? 1 : 0, should_update ? 1 : 0);
    if (orig_bbq_ctor_c2) {
        orig_bbq_ctor_c2(this_ptr, name, should_update);
    }
}

using BbqUpdateFn = void (*)(void *, const void *, uint32_t, uint32_t, int32_t);
static BbqUpdateFn orig_bbq_update = nullptr;

static void hooked_bbq_update(void *this_ptr, const void *sc, uint32_t width, uint32_t height, int32_t format) {
    if (width > 0 && height > 0) {
        ResolutionController::instance().record_max_dimensions(width, height);
    }
    LOGI("BLASTBufferQueue update: %ux%u (format=%d)", width, height, format);
    if (orig_bbq_update) {
        orig_bbq_update(this_ptr, sc, width, height, format);
    }
}

ResolutionController &ResolutionController::instance() {
    static ResolutionController ctrl;
    return ctrl;
}

bool ResolutionController::init(const AppConfig &config) {
    config_ = config.resolution;
    package_name_ = config.package_name;
    return true;
}

int32_t ResolutionController::get_scaled_width(int32_t base_width) const {
    if (!config_.enabled)
        return base_width;
    if (config_.fixed_width > 0)
        return config_.fixed_width;
    int32_t base = (orig_w_ > 0) ? orig_w_ : base_width;
    if (base > 0 && config_.scale > 0.05f && config_.scale <= 1.0f) {
        return std::max(2, static_cast<int32_t>(base * config_.scale)) & ~1;
    }
    return base;
}

int32_t ResolutionController::get_scaled_height(int32_t base_height) const {
    if (!config_.enabled)
        return base_height;
    if (config_.fixed_height > 0)
        return config_.fixed_height;
    int32_t base = (orig_h_ > 0) ? orig_h_ : base_height;
    if (base > 0 && config_.scale > 0.05f && config_.scale <= 1.0f) {
        return std::max(2, static_cast<int32_t>(base * config_.scale)) & ~1;
    }
    return base;
}

void ResolutionController::set_active_dimensions(int32_t w, int32_t h) {
    scaled_w_ = w;
    scaled_h_ = h;
}

void ResolutionController::filter_surface_query(int32_t attribute, int32_t *value) {
    if (!config_.enabled || !value)
        return;
    if (attribute == EGL_WIDTH) {
        int32_t target_w = get_scaled_width(*value);
        if (target_w > 0)
            *value = target_w;
    } else if (attribute == EGL_HEIGHT) {
        int32_t target_h = get_scaled_height(*value);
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
    active_window_.store(window, std::memory_order_release);

    int32_t query_w = orig_nw_getWidth ? orig_nw_getWidth(window) : (orig_android_getWidth ? orig_android_getWidth(window) : 0);
    int32_t query_h = orig_nw_getHeight ? orig_nw_getHeight(window) : (orig_android_getHeight ? orig_android_getHeight(window) : 0);
    int32_t query_fmt = orig_nw_getFormat ? orig_nw_getFormat(window) : (orig_android_getFormat ? orig_android_getFormat(window) : 0);

    if (query_w > 0 && query_h > 0 && orig_w_ == 0) {
        orig_w_ = query_w;
        orig_h_ = query_h;
        format_ = query_fmt;
        LOGI("native window acquired: %p, base dimensions %dx%d, format=%d",
             window, orig_w_, orig_h_, format_);
    }

    if (config_.enabled && (config_.mode == ResolutionMode::AUTO || config_.mode == ResolutionMode::BUFFER) && (orig_w_ > 0 || query_w > 0)) {
        int32_t base_w = (orig_w_ > 0) ? orig_w_ : query_w;
        int32_t base_h = (orig_h_ > 0) ? orig_h_ : query_h;
        int32_t target_w = get_scaled_width(base_w);
        int32_t target_h = get_scaled_height(base_h);
        scaled_w_ = target_w;
        scaled_h_ = target_h;
        apply_buffer_geometry(window, target_w, target_h, format_);
    }
}

void ResolutionController::schedule_reload() {
    reload_needed_.store(true, std::memory_order_release);
}

void ResolutionController::reload_config_from_file() {
    std::string path = "/data/data/" + package_name_ + "/cache/throttler_overlay.json";
    std::ifstream f(path);
    if (!f.is_open()) {
        path = "/data/user/0/" + package_name_ + "/cache/throttler_overlay.json";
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

    cJSON *res_obj = cJSON_GetObjectItem(root, "resolution");
    if (res_obj) {
        cJSON *en = cJSON_GetObjectItem(res_obj, "enabled");
        if (en)
            config_.enabled = cJSON_IsTrue(en);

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

        res_dirty_.store(true, std::memory_order_release);

        ANativeWindow *win = active_window_.load(std::memory_order_acquire);
        if (win && orig_w_ > 0 && orig_h_ > 0) {
            int32_t target_w = get_scaled_width(orig_w_);
            int32_t target_h = get_scaled_height(orig_h_);
            scaled_w_ = target_w;
            scaled_h_ = target_h;
            apply_buffer_geometry(win, target_w, target_h, format_);
        }
    }
    cJSON_Delete(root);
}

JNIEnv *ResolutionController::get_jni_env() {
    if (!jvm_)
        return nullptr;
    JNIEnv *env = nullptr;
    jint res = jvm_->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    if (res == JNI_EDETACHED) {
        if (jvm_->AttachCurrentThread(&env, nullptr) != JNI_OK) {
            return nullptr;
        }
    }
    return env;
}

bool ResolutionController::load_dex_class(JNIEnv *env) {
    if (dex_loaded_ && hook_class_)
        return true;

    jclass bb_cls = env->FindClass("java/nio/ByteBuffer");
    if (!bb_cls)
        return false;
    jmethodID alloc_mid = env->GetStaticMethodID(bb_cls, "allocateDirect", "(I)Ljava/nio/ByteBuffer;");
    jobject bb = env->CallStaticObjectMethod(bb_cls, alloc_mid, static_cast<jint>(sizeof(g_resolution_hook_dex)));
    if (!bb)
        return false;

    void *addr = env->GetDirectBufferAddress(bb);
    if (!addr) {
        env->DeleteLocalRef(bb);
        return false;
    }
    memcpy(addr, g_resolution_hook_dex, sizeof(g_resolution_hook_dex));

    // get app classloader as parent
    jobject parent_loader = nullptr;
    jclass at_cls = env->FindClass("android/app/ActivityThread");
    if (at_cls) {
        jmethodID cur_app_mid = env->GetStaticMethodID(at_cls, "currentApplication", "()Landroid/app/Application;");
        if (cur_app_mid) {
            jobject app = env->CallStaticObjectMethod(at_cls, cur_app_mid);
            if (app) {
                jclass app_cls = env->GetObjectClass(app);
                jmethodID get_cl_mid = env->GetMethodID(app_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
                if (get_cl_mid) {
                    parent_loader = env->CallObjectMethod(app, get_cl_mid);
                }
                env->DeleteLocalRef(app);
            }
        }
    }

    jclass dex_loader_cls = env->FindClass("dalvik/system/InMemoryDexClassLoader");
    if (!dex_loader_cls) {
        env->DeleteLocalRef(bb);
        return false;
    }

    jmethodID ctor = env->GetMethodID(dex_loader_cls, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V");
    jobject dex_loader = env->NewObject(dex_loader_cls, ctor, bb, parent_loader);
    env->DeleteLocalRef(bb);
    if (parent_loader)
        env->DeleteLocalRef(parent_loader);
    if (!dex_loader)
        return false;

    jmethodID load_class_mid = env->GetMethodID(dex_loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    jstring cls_name = env->NewStringUTF("throttler.ResolutionHook");
    jobject cls = env->CallObjectMethod(dex_loader, load_class_mid, cls_name);
    env->DeleteLocalRef(cls_name);
    env->DeleteLocalRef(dex_loader);

    if (!cls || env->ExceptionCheck()) {
        env->ExceptionClear();
        LOGE("failed to load throttler.ResolutionHook from in-memory DEX");
        return false;
    }

    hook_class_ = static_cast<jclass>(env->NewGlobalRef(cls));
    env->DeleteLocalRef(cls);

    apply_resolution_mid_ = env->GetStaticMethodID(hook_class_, "applyResolutionScale",
                                                   "(Landroid/app/Activity;ZFII)V");
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        LOGE("failed to get applyResolutionScale method ID in throttler.ResolutionHook");
    }

    dex_loaded_ = (apply_resolution_mid_ != nullptr);
    LOGI("in-memory DEX resolution hook loaded: success=%d", dex_loaded_ ? 1 : 0);
    return dex_loaded_;
}

jobject ResolutionController::get_foreground_activity(JNIEnv *env) {
    jclass at_cls = env->FindClass("android/app/ActivityThread");
    if (!at_cls)
        return nullptr;

    jmethodID cat_mid = env->GetStaticMethodID(at_cls, "currentActivityThread", "()Landroid/app/ActivityThread;");
    if (!cat_mid)
        return nullptr;

    jobject at_obj = env->CallStaticObjectMethod(at_cls, cat_mid);
    if (!at_obj)
        return nullptr;

    jfieldID m_act_fid = env->GetFieldID(at_cls, "mActivities", "Landroid/util/ArrayMap;");
    if (!m_act_fid) {
        env->DeleteLocalRef(at_obj);
        return nullptr;
    }

    jobject m_act_map = env->GetObjectField(at_obj, m_act_fid);
    env->DeleteLocalRef(at_obj);
    if (!m_act_map)
        return nullptr;

    jclass map_cls = env->FindClass("android/util/ArrayMap");
    jmethodID val_mid = env->GetMethodID(map_cls, "values", "()Ljava/util/Collection;");
    if (!val_mid) {
        env->DeleteLocalRef(m_act_map);
        return nullptr;
    }

    jobject col = env->CallObjectMethod(m_act_map, val_mid);
    env->DeleteLocalRef(m_act_map);
    if (!col)
        return nullptr;

    jclass col_cls = env->FindClass("java/util/Collection");
    jmethodID to_array_mid = env->GetMethodID(col_cls, "toArray", "()[Ljava/lang/Object;");
    if (!to_array_mid) {
        env->DeleteLocalRef(col);
        return nullptr;
    }

    jobjectArray records = static_cast<jobjectArray>(env->CallObjectMethod(col, to_array_mid));
    env->DeleteLocalRef(col);
    if (!records)
        return nullptr;

    jsize len = env->GetArrayLength(records);
    jobject fallback_act = nullptr;

    for (jsize i = 0; i < len; ++i) {
        jobject rec = env->GetObjectArrayElement(records, i);
        if (!rec)
            continue;

        jclass rec_cls = env->GetObjectClass(rec);
        jfieldID paused_fid = env->GetFieldID(rec_cls, "paused", "Z");
        jboolean paused = paused_fid ? env->GetBooleanField(rec, paused_fid) : JNI_TRUE;

        jfieldID act_fid = env->GetFieldID(rec_cls, "activity", "Landroid/app/Activity;");
        jobject act = act_fid ? env->GetObjectField(rec, act_fid) : nullptr;
        env->DeleteLocalRef(rec);

        if (act) {
            if (!paused) {
                env->DeleteLocalRef(records);
                if (fallback_act)
                    env->DeleteLocalRef(fallback_act);
                return act;
            }
            if (!fallback_act) {
                fallback_act = act;
            } else {
                env->DeleteLocalRef(act);
            }
        }
    }
    env->DeleteLocalRef(records);
    return fallback_act;
}

void ResolutionController::apply_resolution_to_activity(JNIEnv *env, jobject activity) {
    if (!env || !activity || !hook_class_ || !apply_resolution_mid_)
        return;
    env->CallStaticVoidMethod(hook_class_, apply_resolution_mid_, activity,
                              static_cast<jboolean>(config_.enabled),
                              static_cast<jfloat>(config_.scale),
                              static_cast<jint>(config_.fixed_width),
                              static_cast<jint>(config_.fixed_height));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    LOGI("applied Java SurfaceHolder resolution scale: enabled=%d, scale=%.2f, fixed=%dx%d",
         config_.enabled ? 1 : 0, config_.scale, config_.fixed_width, config_.fixed_height);
}

void ResolutionController::on_frame() {
    if (reload_needed_.exchange(false, std::memory_order_acq_rel)) {
        reload_config_from_file();
    }
    if (res_dirty_.exchange(false, std::memory_order_acq_rel)) {
        JNIEnv *env = get_jni_env();
        if (env && load_dex_class(env)) {
            jobject act = get_foreground_activity(env);
            if (act) {
                apply_resolution_to_activity(env, act);
                env->DeleteLocalRef(act);
            }
        }
    }
}

static void hook_sym(void *handle, const char *libname, const char *sym, void *proxy, void **orig) {
    void *addr = handle ? dlsym(handle, sym) : nullptr;
    void *stub = nullptr;
    if (addr) {
        stub = shadowhook_hook_sym_addr(addr, proxy, orig);
    } else {
        stub = shadowhook_hook_sym_name(libname, sym, proxy, orig);
    }
    if (stub) {
        LOGD("hooked %s in %s successfully", sym, libname);
    } else {
        int err = shadowhook_get_errno();
        LOGW("hook %s in %s: err %d (%s)", sym, libname, err, shadowhook_to_errmsg(err));
    }
}

void ResolutionController::install_hooks() {
    if (hooks_installed_)
        return;
    hooks_installed_ = true;

    shadowhook_init(SHADOWHOOK_MODE_UNIQUE, true);
    LOGI("installing extended resolution control hooks");

    void *nw_handle = dlopen("libnativewindow.so", RTLD_NOW);
    if (!nw_handle)
        nw_handle = dlopen("/system/lib64/libnativewindow.so", RTLD_NOW);

    if (nw_handle) {
        orig_nw_getWidth = reinterpret_cast<GetDimensionFn>(dlsym(nw_handle, "ANativeWindow_getWidth"));
        orig_nw_getHeight = reinterpret_cast<GetDimensionFn>(dlsym(nw_handle, "ANativeWindow_getHeight"));
        orig_nw_getFormat = reinterpret_cast<GetDimensionFn>(dlsym(nw_handle, "ANativeWindow_getFormat"));
        orig_nw_setBuffersGeometry = reinterpret_cast<SetBuffersGeometryFn>(dlsym(nw_handle, "ANativeWindow_setBuffersGeometry"));
        orig_nw_fromSurface = reinterpret_cast<ANativeWindowFromSurfaceFn>(dlsym(nw_handle, "ANativeWindow_fromSurface"));
    }

    void *android_handle = dlopen("libandroid.so", RTLD_NOW);
    if (!android_handle)
        android_handle = dlopen("/system/lib64/libandroid.so", RTLD_NOW);

    if (android_handle) {
        orig_android_getWidth = reinterpret_cast<GetDimensionFn>(dlsym(android_handle, "ANativeWindow_getWidth"));
        orig_android_getHeight = reinterpret_cast<GetDimensionFn>(dlsym(android_handle, "ANativeWindow_getHeight"));
        orig_android_getFormat = reinterpret_cast<GetDimensionFn>(dlsym(android_handle, "ANativeWindow_getFormat"));
        orig_android_setBuffersGeometry = reinterpret_cast<SetBuffersGeometryFn>(dlsym(android_handle, "ANativeWindow_setBuffersGeometry"));
        orig_android_fromSurface = reinterpret_cast<ANativeWindowFromSurfaceFn>(dlsym(android_handle, "ANativeWindow_fromSurface"));
    }

    void *egl_handle = dlopen("libEGL.so", RTLD_NOW);
    if (!egl_handle)
        egl_handle = dlopen("/system/lib64/libEGL.so", RTLD_NOW);

    void *adreno_handle = dlopen("/vendor/lib64/egl/libEGL_adreno.so", RTLD_NOW);
    if (!adreno_handle)
        adreno_handle = dlopen("libEGL_adreno.so", RTLD_NOW);

    void *gles_handle = dlopen("libGLESv2.so", RTLD_NOW);
    if (!gles_handle)
        gles_handle = dlopen("/system/lib64/libGLESv2.so", RTLD_NOW);
    if (gles_handle) {
        orig_glGetIntegerv = reinterpret_cast<GlGetIntegervFn>(dlsym(gles_handle, "glGetIntegerv"));
    }

    void *gui_handle = dlopen("libgui.so", RTLD_NOW);
    if (!gui_handle)
        gui_handle = dlopen("/system/lib64/libgui.so", RTLD_NOW);
    if (gui_handle) {
        s_surface_setScalingMode = reinterpret_cast<SurfaceSetScalingModeFn>(
            dlsym(gui_handle, "_ZN7android7Surface14setScalingModeEi"));
        LOGI("resolved Surface::setScalingMode: %p", s_surface_setScalingMode);

        hook_sym(gui_handle, "libgui.so",
                 "_ZN7android21SurfaceComposerClient11Transaction19setDestinationFrameERKNS_2spINS_14SurfaceControlEEERKNS_4RectE",
                 reinterpret_cast<void *>(hooked_setDestinationFrame),
                 reinterpret_cast<void **>(&orig_setDestinationFrame));

        hook_sym(gui_handle, "libgui.so",
                 "_ZN7android16BLASTBufferQueueC1ERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEb",
                 reinterpret_cast<void *>(hooked_bbq_ctor_c1),
                 reinterpret_cast<void **>(&orig_bbq_ctor_c1));

        hook_sym(gui_handle, "libgui.so",
                 "_ZN7android16BLASTBufferQueueC2ERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEb",
                 reinterpret_cast<void *>(hooked_bbq_ctor_c2),
                 reinterpret_cast<void **>(&orig_bbq_ctor_c2));

        hook_sym(gui_handle, "libgui.so",
                 "_ZN7android16BLASTBufferQueue6updateERKNS_2spINS_14SurfaceControlEEEjji",
                 reinterpret_cast<void *>(hooked_bbq_update),
                 reinterpret_cast<void **>(&orig_bbq_update));
    }

    void *vk_handle = dlopen("libvulkan.so", RTLD_NOW);

    // hook nativewindow in libnativewindow.so
    hook_sym(nw_handle, "libnativewindow.so", "ANativeWindow_setBuffersGeometry",
             reinterpret_cast<void *>(hooked_nw_ANativeWindow_setBuffersGeometry),
             reinterpret_cast<void **>(&orig_nw_setBuffersGeometry));

    hook_sym(nw_handle, "libnativewindow.so", "ANativeWindow_getWidth",
             reinterpret_cast<void *>(hooked_nw_ANativeWindow_getWidth),
             reinterpret_cast<void **>(&orig_nw_getWidth));

    hook_sym(nw_handle, "libnativewindow.so", "ANativeWindow_getHeight",
             reinterpret_cast<void *>(hooked_nw_ANativeWindow_getHeight),
             reinterpret_cast<void **>(&orig_nw_getHeight));

    hook_sym(nw_handle, "libnativewindow.so", "ANativeWindow_fromSurface",
             reinterpret_cast<void *>(hooked_nw_ANativeWindow_fromSurface),
             reinterpret_cast<void **>(&orig_nw_fromSurface));

    // hook nativewindow in libandroid.so
    hook_sym(android_handle, "libandroid.so", "ANativeWindow_setBuffersGeometry",
             reinterpret_cast<void *>(hooked_android_ANativeWindow_setBuffersGeometry),
             reinterpret_cast<void **>(&orig_android_setBuffersGeometry));

    hook_sym(android_handle, "libandroid.so", "ANativeWindow_getWidth",
             reinterpret_cast<void *>(hooked_android_ANativeWindow_getWidth),
             reinterpret_cast<void **>(&orig_android_getWidth));

    hook_sym(android_handle, "libandroid.so", "ANativeWindow_getHeight",
             reinterpret_cast<void *>(hooked_android_ANativeWindow_getHeight),
             reinterpret_cast<void **>(&orig_android_getHeight));

    hook_sym(android_handle, "libandroid.so", "ANativeWindow_fromSurface",
             reinterpret_cast<void *>(hooked_android_ANativeWindow_fromSurface),
             reinterpret_cast<void **>(&orig_android_fromSurface));

    // hook GLES viewport and scissor
    hook_sym(gles_handle, "libGLESv2.so", "glViewport",
             reinterpret_cast<void *>(hooked_glViewport),
             reinterpret_cast<void **>(&orig_glViewport));

    hook_sym(gles_handle, "libGLESv2.so", "glScissor",
             reinterpret_cast<void *>(hooked_glScissor),
             reinterpret_cast<void **>(&orig_glScissor));

    // hook EGL surface creation and query
    hook_sym(egl_handle, "libEGL.so", "eglCreateWindowSurface",
             reinterpret_cast<void *>(hooked_eglCreateWindowSurface),
             reinterpret_cast<void **>(&orig_eglCreateWindowSurface));

    hook_sym(egl_handle, "libEGL.so", "eglQuerySurface",
             reinterpret_cast<void *>(hooked_eglQuerySurface),
             reinterpret_cast<void **>(&orig_eglQuerySurface));

    if (adreno_handle) {
        hook_sym(adreno_handle, "libEGL_adreno.so", "eglCreateWindowSurface",
                 reinterpret_cast<void *>(hooked_vendor_eglCreateWindowSurface),
                 reinterpret_cast<void **>(&orig_vendor_eglCreateWindowSurface));
        hook_sym(adreno_handle, "libEGL_adreno.so", "eglQuerySurface",
                 reinterpret_cast<void *>(hooked_vendor_eglQuerySurface),
                 reinterpret_cast<void **>(&orig_vendor_eglQuerySurface));
    }
    hook_sym(nullptr, "libGLES_mali.so", "eglCreateWindowSurface",
             reinterpret_cast<void *>(hooked_vendor_eglCreateWindowSurface),
             reinterpret_cast<void **>(&orig_vendor_eglCreateWindowSurface));
    hook_sym(nullptr, "libGLES_mali.so", "eglQuerySurface",
             reinterpret_cast<void *>(hooked_vendor_eglQuerySurface),
             reinterpret_cast<void **>(&orig_vendor_eglQuerySurface));

    // hook vulkan surface creation
    hook_sym(vk_handle, "libvulkan.so", "vkCreateAndroidSurfaceKHR",
             reinterpret_cast<void *>(hooked_vkCreateAndroidSurfaceKHR),
             reinterpret_cast<void **>(&orig_vkCreateAndroidSurfaceKHR));
}

void ResolutionController::post_specialize() {
    install_hooks();
    res_dirty_.store(true, std::memory_order_release);
}

void ResolutionController::shutdown() {
    active_window_.store(nullptr);
    if (jvm_ && hook_class_) {
        JNIEnv *env = get_jni_env();
        if (env) {
            env->DeleteGlobalRef(hook_class_);
        }
        hook_class_ = nullptr;
    }
    dex_loaded_ = false;
}

} // namespace throttler
