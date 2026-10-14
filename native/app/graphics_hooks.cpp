#include "graphics_hooks.hpp"
#include "fps_limiter_controller.hpp"
#include <shadowhook.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/log.h>
#include <atomic>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define TAG "ZygiskThrottlerHooks"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

using EGLSwapBuffersFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
using EGLSwapBuffersWithDamageFn = EGLBoolean (*)(EGLDisplay, EGLSurface, const EGLint *, EGLint);
using EGLGetProcAddressFn = __eglMustCastToProperFunctionPointerType (*)(const char *);
using EGLPresentationTimeANDROIDFn = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLnsecsANDROID);

static EGLSwapBuffersFn orig_eglSwapBuffers = nullptr;
static EGLSwapBuffersFn orig_vendor_eglSwapBuffers = nullptr;
static EGLSwapBuffersWithDamageFn orig_eglSwapBuffersWithDamageKHR = nullptr;
static EGLSwapBuffersWithDamageFn orig_eglSwapBuffersWithDamageEXT = nullptr;
static EGLPresentationTimeANDROIDFn orig_eglPresentationTimeANDROID = nullptr;
static EGLGetProcAddressFn orig_eglGetProcAddress = nullptr;

static VkResult (*orig_vkQueuePresentKHR)(VkQueue queue, const VkPresentInfoKHR *pPresentInfo) = nullptr;
static PFN_vkVoidFunction (*orig_vkGetDeviceProcAddr)(VkDevice device, const char *pName) = nullptr;
static PFN_vkVoidFunction (*orig_vkGetInstanceProcAddr)(VkInstance instance, const char *pName) = nullptr;

using NativeWindow_queueBufferFn = int (*)(void *, void *, int);
using Surface_queueBufferFn = int (*)(void *, void *, int);
using BufferQueueProducer_queueBufferFn = int (*)(void *, int, const void *, void *);

static NativeWindow_queueBufferFn orig_ANativeWindow_queueBuffer = nullptr;
static NativeWindow_queueBufferFn orig_Surface_hook_queueBuffer = nullptr;
static Surface_queueBufferFn orig_Surface_queueBuffer = nullptr;
static BufferQueueProducer_queueBufferFn orig_BufferQueueProducer_queueBuffer = nullptr;

static std::atomic<bool> s_has_egl_or_vk { false };
static thread_local bool t_in_presentation = false;

static inline bool is_main_thread() {
    return getpid() == gettid();
}

struct PresentationScope {
    bool is_outer = false;

    PresentationScope() {
        if (!t_in_presentation) {
            t_in_presentation = true;
            is_outer = true;
        }
    }

    ~PresentationScope() {
        if (is_outer) {
            t_in_presentation = false;
        }
    }

    bool should_pace() const { return is_outer; }
};

static int hooked_ANativeWindow_queueBuffer(void *window, void *buffer, int fenceFd) {
    if (!s_has_egl_or_vk.load(std::memory_order_relaxed) && !is_main_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static uint64_t count = 0;
            if (++count <= 5 || count % 30 == 0) {
                LOGI("ANativeWindow_queueBuffer: count=%llu, tid=%d",
                     static_cast<unsigned long long>(count), gettid());
            }
            FpsLimiterController::instance().pace_frame();
        }
    }
    if (orig_ANativeWindow_queueBuffer) {
        return orig_ANativeWindow_queueBuffer(window, buffer, fenceFd);
    }
    return 0;
}

static int hooked_Surface_hook_queueBuffer(void *window, void *buffer, int fenceFd) {
    if (!s_has_egl_or_vk.load(std::memory_order_relaxed) && !is_main_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static uint64_t count = 0;
            if (++count <= 5 || count % 30 == 0) {
                LOGI("Surface_hook_queueBuffer: count=%llu, tid=%d",
                     static_cast<unsigned long long>(count), gettid());
            }
            FpsLimiterController::instance().pace_frame();
        }
    }
    if (orig_Surface_hook_queueBuffer) {
        return orig_Surface_hook_queueBuffer(window, buffer, fenceFd);
    }
    return 0;
}

static int hooked_Surface_queueBuffer(void *surface, void *buffer, int fenceFd) {
    if (!s_has_egl_or_vk.load(std::memory_order_relaxed) && !is_main_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static uint64_t count = 0;
            if (++count <= 5 || count % 30 == 0) {
                LOGI("Surface_queueBuffer: count=%llu, tid=%d",
                     static_cast<unsigned long long>(count), gettid());
            }
            FpsLimiterController::instance().pace_frame();
        }
    }
    if (orig_Surface_queueBuffer) {
        return orig_Surface_queueBuffer(surface, buffer, fenceFd);
    }
    return 0;
}

static int hooked_BufferQueueProducer_queueBuffer(void *this_ptr, int slot, const void *input, void *output) {
    if (!s_has_egl_or_vk.load(std::memory_order_relaxed) && !is_main_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static uint64_t count = 0;
            if (++count <= 5 || count % 30 == 0) {
                LOGI("BufferQueueProducer_queueBuffer: count=%llu, tid=%d",
                     static_cast<unsigned long long>(count), gettid());
            }
            FpsLimiterController::instance().pace_frame();
        }
    }
    if (orig_BufferQueueProducer_queueBuffer) {
        return orig_BufferQueueProducer_queueBuffer(this_ptr, slot, input, output);
    }
    return 0;
}

static EGLBoolean hooked_eglSwapBuffers(EGLDisplay dpy, EGLSurface surf) {
    s_has_egl_or_vk.store(true, std::memory_order_relaxed);
    PresentationScope scope;
    if (scope.should_pace()) {
        static uint64_t count = 0;
        if (++count <= 5 || count % 30 == 0) {
            LOGI("eglSwapBuffers: count=%llu, tid=%d",
                 static_cast<unsigned long long>(count), gettid());
        }
        FpsLimiterController::instance().pace_frame();
    }
    if (orig_eglSwapBuffers) {
        return orig_eglSwapBuffers(dpy, surf);
    }
    return EGL_TRUE;
}

static EGLBoolean hooked_vendor_eglSwapBuffers(EGLDisplay dpy, EGLSurface surf) {
    s_has_egl_or_vk.store(true, std::memory_order_relaxed);
    PresentationScope scope;
    if (scope.should_pace()) {
        static uint64_t count = 0;
        if (++count <= 5 || count % 30 == 0) {
            LOGI("vendor_eglSwapBuffers: count=%llu, tid=%d",
                 static_cast<unsigned long long>(count), gettid());
        }
        FpsLimiterController::instance().pace_frame();
    }
    if (orig_vendor_eglSwapBuffers) {
        return orig_vendor_eglSwapBuffers(dpy, surf);
    }
    return EGL_TRUE;
}

static EGLBoolean hooked_eglSwapBuffersWithDamageKHR(EGLDisplay dpy, EGLSurface surf, const EGLint *rects, EGLint n_rects) {
    s_has_egl_or_vk.store(true, std::memory_order_relaxed);
    PresentationScope scope;
    if (scope.should_pace()) {
        static uint64_t count = 0;
        if (++count <= 5 || count % 30 == 0) {
            LOGI("eglSwapBuffersWithDamageKHR: count=%llu, tid=%d",
                 static_cast<unsigned long long>(count), gettid());
        }
        FpsLimiterController::instance().pace_frame();
    }
    if (orig_eglSwapBuffersWithDamageKHR) {
        return orig_eglSwapBuffersWithDamageKHR(dpy, surf, rects, n_rects);
    }
    if (orig_eglSwapBuffers) {
        return orig_eglSwapBuffers(dpy, surf);
    }
    return EGL_TRUE;
}

static EGLBoolean hooked_eglSwapBuffersWithDamageEXT(EGLDisplay dpy, EGLSurface surf, const EGLint *rects, EGLint n_rects) {
    s_has_egl_or_vk.store(true, std::memory_order_relaxed);
    PresentationScope scope;
    if (scope.should_pace()) {
        static uint64_t count = 0;
        if (++count <= 5 || count % 30 == 0) {
            LOGI("eglSwapBuffersWithDamageEXT: count=%llu, tid=%d",
                 static_cast<unsigned long long>(count), gettid());
        }
        FpsLimiterController::instance().pace_frame();
    }
    if (orig_eglSwapBuffersWithDamageEXT) {
        return orig_eglSwapBuffersWithDamageEXT(dpy, surf, rects, n_rects);
    }
    if (orig_eglSwapBuffers) {
        return orig_eglSwapBuffers(dpy, surf);
    }
    return EGL_TRUE;
}

static EGLBoolean hooked_eglPresentationTimeANDROID(EGLDisplay dpy, EGLSurface surf, EGLnsecsANDROID time) {
    static uint64_t count = 0;
    if (++count <= 5 || count % 30 == 0) {
        LOGI("eglPresentationTimeANDROID: count=%llu, tid=%d, time=%lld",
             static_cast<unsigned long long>(count), gettid(), static_cast<long long>(time));
    }
    if (orig_eglPresentationTimeANDROID) {
        return orig_eglPresentationTimeANDROID(dpy, surf, time);
    }
    return EGL_TRUE;
}

static __eglMustCastToProperFunctionPointerType hooked_eglGetProcAddress(const char *procname) {
    if (procname) {
        if (strcmp(procname, "eglSwapBuffers") == 0) {
            if (!orig_eglSwapBuffers && orig_eglGetProcAddress) {
                auto real_fn = orig_eglGetProcAddress(procname);
                if (real_fn)
                    orig_eglSwapBuffers = reinterpret_cast<EGLSwapBuffersFn>(real_fn);
            }
            LOGI("eglGetProcAddress intercepted for eglSwapBuffers (tid=%d)", gettid());
            return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(hooked_eglSwapBuffers);
        }
        if (strcmp(procname, "eglSwapBuffersWithDamageKHR") == 0) {
            if (!orig_eglSwapBuffersWithDamageKHR && orig_eglGetProcAddress) {
                auto real_fn = orig_eglGetProcAddress(procname);
                if (real_fn)
                    orig_eglSwapBuffersWithDamageKHR = reinterpret_cast<EGLSwapBuffersWithDamageFn>(real_fn);
            }
            LOGI("eglGetProcAddress intercepted for eglSwapBuffersWithDamageKHR (tid=%d)", gettid());
            return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(hooked_eglSwapBuffersWithDamageKHR);
        }
        if (strcmp(procname, "eglSwapBuffersWithDamageEXT") == 0) {
            if (!orig_eglSwapBuffersWithDamageEXT && orig_eglGetProcAddress) {
                auto real_fn = orig_eglGetProcAddress(procname);
                if (real_fn)
                    orig_eglSwapBuffersWithDamageEXT = reinterpret_cast<EGLSwapBuffersWithDamageFn>(real_fn);
            }
            LOGI("eglGetProcAddress intercepted for eglSwapBuffersWithDamageEXT (tid=%d)", gettid());
            return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(hooked_eglSwapBuffersWithDamageEXT);
        }
    }

    if (orig_eglGetProcAddress) {
        return orig_eglGetProcAddress(procname);
    }
    return nullptr;
}

static VkResult hooked_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *pPresentInfo) {
    s_has_egl_or_vk.store(true, std::memory_order_relaxed);
    PresentationScope scope;
    if (scope.should_pace()) {
        static uint64_t count = 0;
        if (++count <= 5 || count % 30 == 0) {
            LOGI("vkQueuePresentKHR: count=%llu, tid=%d",
                 static_cast<unsigned long long>(count), gettid());
        }
        FpsLimiterController::instance().pace_frame();
    }
    if (orig_vkQueuePresentKHR) {
        return orig_vkQueuePresentKHR(queue, pPresentInfo);
    }
    return VK_SUCCESS;
}

static PFN_vkVoidFunction hooked_vkGetDeviceProcAddr(VkDevice device, const char *pName) {
    if (pName && strcmp(pName, "vkQueuePresentKHR") == 0) {
        if (orig_vkGetDeviceProcAddr) {
            PFN_vkVoidFunction real_func = orig_vkGetDeviceProcAddr(device, pName);
            if (real_func && !orig_vkQueuePresentKHR) {
                orig_vkQueuePresentKHR = reinterpret_cast<VkResult (*)(VkQueue, const VkPresentInfoKHR *)>(real_func);
            }
        }
        return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkQueuePresentKHR);
    }

    if (orig_vkGetDeviceProcAddr) {
        return orig_vkGetDeviceProcAddr(device, pName);
    }
    return nullptr;
}

static PFN_vkVoidFunction hooked_vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
    if (pName && strcmp(pName, "vkQueuePresentKHR") == 0) {
        if (orig_vkGetInstanceProcAddr) {
            PFN_vkVoidFunction real_func = orig_vkGetInstanceProcAddr(instance, pName);
            if (real_func && !orig_vkQueuePresentKHR) {
                orig_vkQueuePresentKHR = reinterpret_cast<VkResult (*)(VkQueue, const VkPresentInfoKHR *)>(real_func);
            }
        }
        return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkQueuePresentKHR);
    }

    if (orig_vkGetInstanceProcAddr) {
        return orig_vkGetInstanceProcAddr(instance, pName);
    }
    return nullptr;
}

static bool hook_target_symbol(void *dl_handle, const char *lib_name, const char *sym_name, void *hook_fn, void **orig_fn) {
    // try direct sym_addr hook first if library handle is loaded
    if (dl_handle) {
        void *sym_addr = dlsym(dl_handle, sym_name);
        if (sym_addr) {
            void *stub = shadowhook_hook_sym_addr(sym_addr, hook_fn, orig_fn);
            int err = shadowhook_get_errno();
            LOGI("hook_sym_addr %s:%s at %p -> stub=%p, err=%d (%s)",
                 lib_name, sym_name, sym_addr, stub, err, shadowhook_to_errmsg(err));
            if (err == SHADOWHOOK_ERRNO_OK) {
                return true;
            }
        }
    }

    // register sym_name hook for deferred or current resolution
    void *stub = shadowhook_hook_sym_name(lib_name, sym_name, hook_fn, orig_fn);
    int err = shadowhook_get_errno();
    LOGI("hook_sym_name %s:%s -> stub=%p, err=%d (%s)",
         lib_name, sym_name, stub, err, shadowhook_to_errmsg(err));
    return (stub != nullptr && err == SHADOWHOOK_ERRNO_OK);
}

static void hook_egl_symbols(void *egl_handle) {
    hook_target_symbol(egl_handle, "libEGL.so", "eglSwapBuffers",
                       reinterpret_cast<void *>(hooked_eglSwapBuffers),
                       reinterpret_cast<void **>(&orig_eglSwapBuffers));

    hook_target_symbol(egl_handle, "libEGL.so", "eglSwapBuffersWithDamageKHR",
                       reinterpret_cast<void *>(hooked_eglSwapBuffersWithDamageKHR),
                       reinterpret_cast<void **>(&orig_eglSwapBuffersWithDamageKHR));

    hook_target_symbol(egl_handle, "libEGL.so", "eglSwapBuffersWithDamageEXT",
                       reinterpret_cast<void *>(hooked_eglSwapBuffersWithDamageEXT),
                       reinterpret_cast<void **>(&orig_eglSwapBuffersWithDamageEXT));

    hook_target_symbol(egl_handle, "libEGL.so", "eglPresentationTimeANDROID",
                       reinterpret_cast<void *>(hooked_eglPresentationTimeANDROID),
                       reinterpret_cast<void **>(&orig_eglPresentationTimeANDROID));

    hook_target_symbol(egl_handle, "libEGL.so", "eglGetProcAddress",
                       reinterpret_cast<void *>(hooked_eglGetProcAddress),
                       reinterpret_cast<void **>(&orig_eglGetProcAddress));

    // attempt to hook vendor graphics driver directly if loaded
    void *adreno_handle = dlopen("/vendor/lib64/egl/libEGL_adreno.so", RTLD_NOW);
    if (!adreno_handle) {
        adreno_handle = dlopen("libEGL_adreno.so", RTLD_NOW);
    }
    hook_target_symbol(adreno_handle, "libEGL_adreno.so", "eglSwapBuffers",
                       reinterpret_cast<void *>(hooked_vendor_eglSwapBuffers),
                       reinterpret_cast<void **>(&orig_vendor_eglSwapBuffers));

    // register deferred hook on generic Mali driver
    hook_target_symbol(nullptr, "libGLES_mali.so", "eglSwapBuffers",
                       reinterpret_cast<void *>(hooked_vendor_eglSwapBuffers),
                       reinterpret_cast<void **>(&orig_vendor_eglSwapBuffers));
}

static void hook_vulkan_symbols(void *vk_handle) {
    hook_target_symbol(vk_handle, "libvulkan.so", "vkQueuePresentKHR",
                       reinterpret_cast<void *>(hooked_vkQueuePresentKHR),
                       reinterpret_cast<void **>(&orig_vkQueuePresentKHR));

    hook_target_symbol(vk_handle, "libvulkan.so", "vkGetDeviceProcAddr",
                       reinterpret_cast<void *>(hooked_vkGetDeviceProcAddr),
                       reinterpret_cast<void **>(&orig_vkGetDeviceProcAddr));

    hook_target_symbol(vk_handle, "libvulkan.so", "vkGetInstanceProcAddr",
                       reinterpret_cast<void *>(hooked_vkGetInstanceProcAddr),
                       reinterpret_cast<void **>(&orig_vkGetInstanceProcAddr));
}

static void hook_surface_symbols(void *gui_handle, void *nw_handle) {
    hook_target_symbol(gui_handle, "libgui.so",
                       "_ZN7android7Surface16hook_queueBufferEP13ANativeWindowP19ANativeWindowBufferi",
                       reinterpret_cast<void *>(hooked_Surface_hook_queueBuffer),
                       reinterpret_cast<void **>(&orig_Surface_hook_queueBuffer));

    hook_target_symbol(gui_handle, "libgui.so",
                       "_ZN7android7Surface11queueBufferEP19ANativeWindowBufferi",
                       reinterpret_cast<void *>(hooked_Surface_queueBuffer),
                       reinterpret_cast<void **>(&orig_Surface_queueBuffer));

    hook_target_symbol(gui_handle, "libgui.so",
                       "_ZN7android19BufferQueueProducer11queueBufferEiRKNS_22IGraphicBufferProducer16QueueBufferInputEPNS1_17QueueBufferOutputE",
                       reinterpret_cast<void *>(hooked_BufferQueueProducer_queueBuffer),
                       reinterpret_cast<void **>(&orig_BufferQueueProducer_queueBuffer));

    hook_target_symbol(nw_handle, "libnativewindow.so", "ANativeWindow_queueBuffer",
                       reinterpret_cast<void *>(hooked_ANativeWindow_queueBuffer),
                       reinterpret_cast<void **>(&orig_ANativeWindow_queueBuffer));
}

bool install_graphics_hooks() {
    LOGI("installing graphics present hooks via ShadowHook");
    int init_res = shadowhook_init(SHADOWHOOK_MODE_UNIQUE, true);
    LOGI("shadowhook_init returned %d (%s)", init_res, shadowhook_to_errmsg(init_res));

    void *egl_handle = dlopen("libEGL.so", RTLD_NOW);
    void *vk_handle = dlopen("libvulkan.so", RTLD_NOW);
    void *gui_handle = dlopen("libgui.so", RTLD_NOW);
    if (!gui_handle) {
        gui_handle = dlopen("/system/lib64/libgui.so", RTLD_NOW);
    }
    void *nw_handle = dlopen("libnativewindow.so", RTLD_NOW);
    if (!nw_handle) {
        nw_handle = dlopen("/system/lib64/libnativewindow.so", RTLD_NOW);
    }

    hook_egl_symbols(egl_handle);
    hook_vulkan_symbols(vk_handle);
    hook_surface_symbols(gui_handle, nw_handle);

    return true;
}

} // namespace throttler
