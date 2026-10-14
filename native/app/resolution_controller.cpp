#include "resolution_controller.hpp"
#include "fps_overlay_controller.hpp"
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

static SurfaceSetScalingModeFn s_surface_setScalingMode = nullptr;

static SetBuffersGeometryFn orig_ANativeWindow_setBuffersGeometry = nullptr;
static GetDimensionFn orig_ANativeWindow_getWidth = nullptr;
static GetDimensionFn orig_ANativeWindow_getHeight = nullptr;
static GetDimensionFn orig_ANativeWindow_getFormat = nullptr;

static EglCreateWindowSurfaceFn orig_eglCreateWindowSurface = nullptr;
static EglCreateWindowSurfaceFn orig_vendor_eglCreateWindowSurface = nullptr;
static EglQuerySurfaceFn orig_eglQuerySurface = nullptr;
static EglQuerySurfaceFn orig_vendor_eglQuerySurface = nullptr;

static ANativeWindowFromSurfaceFn orig_ANativeWindow_fromSurface = nullptr;
static VkCreateAndroidSurfaceKHRFn orig_vkCreateAndroidSurfaceKHR = nullptr;

static int32_t hooked_ANativeWindow_setBuffersGeometry(ANativeWindow *window, int32_t width, int32_t height, int32_t format) {
    const auto &cfg = ResolutionController::instance().get_config();
    if (cfg.enabled) {
        int32_t target_w = width;
        int32_t target_h = height;

        if (cfg.fixed_width > 0 && cfg.fixed_height > 0) {
            target_w = cfg.fixed_width;
            target_h = cfg.fixed_height;
        } else if (cfg.scale > 0.05f && cfg.scale <= 1.0f) {
            target_w = std::max(2, static_cast<int32_t>(width * cfg.scale)) & ~1;
            target_h = std::max(2, static_cast<int32_t>(height * cfg.scale)) & ~1;
        }

        LOGI("ANativeWindow_setBuffersGeometry: requested %dx%d, scaled to %dx%d (scale=%.2f)",
             width, height, target_w, target_h, cfg.scale);
        ResolutionController::instance().set_active_dimensions(target_w, target_h);

        if (s_surface_setScalingMode) {
            s_surface_setScalingMode(window, 1);
        }

        if (orig_ANativeWindow_setBuffersGeometry) {
            return orig_ANativeWindow_setBuffersGeometry(window, target_w, target_h, format);
        }
    }

    if (orig_ANativeWindow_setBuffersGeometry) {
        return orig_ANativeWindow_setBuffersGeometry(window, width, height, format);
    }
    return 0;
}

static int32_t hooked_ANativeWindow_getWidth(ANativeWindow *window) {
    int32_t real_w = orig_ANativeWindow_getWidth ? orig_ANativeWindow_getWidth(window) : 0;
    const auto &cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && real_w > 0) {
        return ResolutionController::instance().get_scaled_width(real_w);
    }
    return real_w;
}

static int32_t hooked_ANativeWindow_getHeight(ANativeWindow *window) {
    int32_t real_h = orig_ANativeWindow_getHeight ? orig_ANativeWindow_getHeight(window) : 0;
    const auto &cfg = ResolutionController::instance().get_config();
    if (cfg.enabled && real_h > 0) {
        return ResolutionController::instance().get_scaled_height(real_h);
    }
    return real_h;
}

static ANativeWindow *hooked_ANativeWindow_fromSurface(JNIEnv *env, jobject surface) {
    ANativeWindow *win = orig_ANativeWindow_fromSurface ? orig_ANativeWindow_fromSurface(env, surface) : nullptr;
    if (win) {
        ResolutionController::instance().on_native_window_acquired(win);
    }
    return win;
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
        ResolutionController::instance().record_max_dimensions(w, h);
    }
    const auto &cfg = ResolutionController::instance().get_config();
    if (cfg.enabled) {
        int32_t orig_w = ResolutionController::instance().get_orig_width();
        int32_t orig_h = ResolutionController::instance().get_orig_height();
        if (orig_w > 0 && orig_h > 0 && w > 0 && h > 0 && (w < orig_w || h < orig_h)) {
            static uint64_t s_log_count = 0;
            if (++s_log_count <= 5 || s_log_count % 60 == 0) {
                LOGI("BLAST setDestinationFrame: intercepted %dx%d -> expanded to %dx%d (count=%llu)",
                     w, h, orig_w, orig_h, static_cast<unsigned long long>(s_log_count));
            }
            AndroidRect expanded_dst { 0, 0, orig_w, orig_h };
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
    if (orig_ANativeWindow_setBuffersGeometry) {
        int res = orig_ANativeWindow_setBuffersGeometry(window, w, h, format);
        LOGI("ANativeWindow_setBuffersGeometry on %p: %dx%d (format=%d, res=%d)",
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

    int32_t query_w = orig_ANativeWindow_getWidth ? orig_ANativeWindow_getWidth(window) : 0;
    int32_t query_h = orig_ANativeWindow_getHeight ? orig_ANativeWindow_getHeight(window) : 0;
    int32_t query_fmt = orig_ANativeWindow_getFormat ? orig_ANativeWindow_getFormat(window) : 0;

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

        LOGI("live reloaded resolution config: enabled=%d, scale=%.2f, fixed=%dx%d",
             config_.enabled ? 1 : 0, config_.scale, config_.fixed_width, config_.fixed_height);

        FpsOverlayController::instance().sync_resolution(config_.enabled, config_.scale, config_.fixed_width, config_.fixed_height);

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

void ResolutionController::on_frame() {
    if (reload_needed_.exchange(false, std::memory_order_acq_rel)) {
        reload_config_from_file();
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
        orig_ANativeWindow_getWidth = reinterpret_cast<GetDimensionFn>(dlsym(nw_handle, "ANativeWindow_getWidth"));
        orig_ANativeWindow_getHeight = reinterpret_cast<GetDimensionFn>(dlsym(nw_handle, "ANativeWindow_getHeight"));
        orig_ANativeWindow_getFormat = reinterpret_cast<GetDimensionFn>(dlsym(nw_handle, "ANativeWindow_getFormat"));
        orig_ANativeWindow_setBuffersGeometry = reinterpret_cast<SetBuffersGeometryFn>(dlsym(nw_handle, "ANativeWindow_setBuffersGeometry"));
    }

    void *android_handle = dlopen("libandroid.so", RTLD_NOW);
    if (!android_handle)
        android_handle = dlopen("/system/lib64/libandroid.so", RTLD_NOW);

    void *egl_handle = dlopen("libEGL.so", RTLD_NOW);
    if (!egl_handle)
        egl_handle = dlopen("/system/lib64/libEGL.so", RTLD_NOW);

    void *adreno_handle = dlopen("/vendor/lib64/egl/libEGL_adreno.so", RTLD_NOW);
    if (!adreno_handle)
        adreno_handle = dlopen("libEGL_adreno.so", RTLD_NOW);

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

    // hook nativewindow buffer geometry
    hook_sym(nw_handle, "libnativewindow.so", "ANativeWindow_setBuffersGeometry",
             reinterpret_cast<void *>(hooked_ANativeWindow_setBuffersGeometry),
             reinterpret_cast<void **>(&orig_ANativeWindow_setBuffersGeometry));

    hook_sym(nw_handle, "libnativewindow.so", "ANativeWindow_getWidth",
             reinterpret_cast<void *>(hooked_ANativeWindow_getWidth),
             reinterpret_cast<void **>(&orig_ANativeWindow_getWidth));

    hook_sym(nw_handle, "libnativewindow.so", "ANativeWindow_getHeight",
             reinterpret_cast<void *>(hooked_ANativeWindow_getHeight),
             reinterpret_cast<void **>(&orig_ANativeWindow_getHeight));

    // hook android surface wrapper
    hook_sym(android_handle, "libandroid.so", "ANativeWindow_fromSurface",
             reinterpret_cast<void *>(hooked_ANativeWindow_fromSurface),
             reinterpret_cast<void **>(&orig_ANativeWindow_fromSurface));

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
    FpsOverlayController::instance().sync_resolution(config_.enabled, config_.scale, config_.fixed_width, config_.fixed_height);
}

void ResolutionController::shutdown() {
    active_window_.store(nullptr);
}

} // namespace throttler
