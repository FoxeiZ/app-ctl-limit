#include "graphics_hooks.hpp"
#include "fps_limiter_controller.hpp"
#include "hook_registry.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/log.h>
#include <atomic>
#include <cstring>
#include <pthread.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define TAG "ZygiskThrottlerHooks"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

namespace {

using EGLSwapBuffersFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
using EGLSwapBuffersWithDamageFn = EGLBoolean (*)(EGLDisplay, EGLSurface, const EGLint *, EGLint);
using VkQueuePresentKHRFn = VkResult (*)(VkQueue, const VkPresentInfoKHR *);

EGLSwapBuffersFn orig_eglSwapBuffers = nullptr;
EGLSwapBuffersFn orig_adreno_eglSwapBuffers = nullptr;
EGLSwapBuffersFn orig_mali_eglSwapBuffers = nullptr;
EGLSwapBuffersWithDamageFn orig_eglSwapBuffersWithDamageKHR = nullptr;
EGLSwapBuffersWithDamageFn orig_eglSwapBuffersWithDamageEXT = nullptr;
std::atomic<EGLSwapBuffersFn> s_orig_eglSwapBuffers_gpa { nullptr };
std::atomic<EGLSwapBuffersWithDamageFn> s_orig_eglSwapBuffersWithDamageKHR_gpa { nullptr };
std::atomic<EGLSwapBuffersWithDamageFn> s_orig_eglSwapBuffersWithDamageEXT_gpa { nullptr };

std::atomic<VkQueuePresentKHRFn> s_orig_vkQueuePresentKHR { nullptr };
VkQueuePresentKHRFn orig_vkQueuePresentKHR_sym = nullptr;
PFN_vkVoidFunction (*orig_vkGetDeviceProcAddr)(VkDevice device, const char *pName) = nullptr;

using NativeWindow_queueBufferFn = int (*)(void *, void *, int);
using Surface_queueBufferFn = int (*)(void *, void *, int);
using BufferQueueProducer_queueBufferFn = int (*)(void *, int, const void *, void *);

NativeWindow_queueBufferFn orig_ANativeWindow_queueBuffer = nullptr;
NativeWindow_queueBufferFn orig_Surface_hook_queueBuffer = nullptr;
Surface_queueBufferFn orig_Surface_queueBuffer = nullptr;
BufferQueueProducer_queueBufferFn orig_BufferQueueProducer_queueBuffer = nullptr;

std::atomic<bool> s_has_egl_or_vk { false };
std::atomic<bool> s_has_non_hwui_present { false };
thread_local bool t_in_presentation = false;

inline bool is_main_thread() {
    return getpid() == gettid();
}

inline bool is_hwui_render_thread() {
    thread_local int cached = -1;
    if (cached < 0) {
        char name[32] = { 0 };
        if (pthread_getname_np(pthread_self(), name, sizeof(name)) == 0) {
            cached = (strcmp(name, "RenderThread") == 0) ? 1 : 0;
        } else {
            cached = 0;
        }
    }
    return cached == 1;
}

inline bool should_pace_graphics_thread() {
    if (is_hwui_render_thread()) {
        // skip HWUI RenderThread once a dedicated game render thread is active so overlay redraws do not skew pacing
        return !s_has_non_hwui_present.load(std::memory_order_relaxed);
    }
    if (!is_main_thread()) {
        s_has_non_hwui_present.store(true, std::memory_order_relaxed);
    }
    return true;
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

int hooked_ANativeWindow_queueBuffer(void *window, void *buffer, int fenceFd) {
    if (!s_has_egl_or_vk.load(std::memory_order_relaxed) && !is_main_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static std::atomic<uint64_t> count { 0 };
            uint64_t c = count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c <= 5 || c % 30 == 0) {
                LOGD("ANativeWindow_queueBuffer: count=%llu, tid=%d",
                     static_cast<unsigned long long>(c), gettid());
            }
            FpsLimiterController::instance().pace_frame(true);
        }
    }
    return orig_ANativeWindow_queueBuffer ? orig_ANativeWindow_queueBuffer(window, buffer, fenceFd) : 0;
}

int hooked_Surface_hook_queueBuffer(void *window, void *buffer, int fenceFd) {
    if (!s_has_egl_or_vk.load(std::memory_order_relaxed) && !is_main_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static std::atomic<uint64_t> count { 0 };
            uint64_t c = count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c <= 5 || c % 30 == 0) {
                LOGD("Surface_hook_queueBuffer: count=%llu, tid=%d",
                     static_cast<unsigned long long>(c), gettid());
            }
            FpsLimiterController::instance().pace_frame(true);
        }
    }
    return orig_Surface_hook_queueBuffer ? orig_Surface_hook_queueBuffer(window, buffer, fenceFd) : 0;
}

int hooked_Surface_queueBuffer(void *surface, void *buffer, int fenceFd) {
    if (!s_has_egl_or_vk.load(std::memory_order_relaxed) && !is_main_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static std::atomic<uint64_t> count { 0 };
            uint64_t c = count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c <= 5 || c % 30 == 0) {
                LOGD("Surface_queueBuffer: count=%llu, tid=%d",
                     static_cast<unsigned long long>(c), gettid());
            }
            FpsLimiterController::instance().pace_frame(true);
        }
    }
    return orig_Surface_queueBuffer ? orig_Surface_queueBuffer(surface, buffer, fenceFd) : 0;
}

int hooked_BufferQueueProducer_queueBuffer(void *this_ptr, int slot, const void *input, void *output) {
    if (!s_has_egl_or_vk.load(std::memory_order_relaxed) && !is_main_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static std::atomic<uint64_t> count { 0 };
            uint64_t c = count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c <= 5 || c % 30 == 0) {
                LOGD("BufferQueueProducer_queueBuffer: count=%llu, tid=%d",
                     static_cast<unsigned long long>(c), gettid());
            }
            FpsLimiterController::instance().pace_frame(true);
        }
    }
    return orig_BufferQueueProducer_queueBuffer ? orig_BufferQueueProducer_queueBuffer(this_ptr, slot, input, output) : 0;
}

EGLBoolean handle_egl_swap(EGLDisplay dpy, EGLSurface surf, EGLSwapBuffersFn orig_fn, const char *label, std::atomic<uint64_t> &counter) {
    s_has_egl_or_vk.store(true, std::memory_order_relaxed);
    if (should_pace_graphics_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            uint64_t c = counter.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c <= 5 || c % 30 == 0) {
                LOGD("%s: count=%llu, tid=%d", label, static_cast<unsigned long long>(c), gettid());
            }
            FpsLimiterController::instance().pace_frame(false);
        }
    }
    return orig_fn ? orig_fn(dpy, surf) : EGL_TRUE;
}

EGLBoolean hooked_eglSwapBuffers(EGLDisplay dpy, EGLSurface surf) {
    static std::atomic<uint64_t> count { 0 };
    auto orig_fn = s_orig_eglSwapBuffers_gpa.load(std::memory_order_acquire);
    if (!orig_fn)
        orig_fn = __atomic_load_n(&orig_eglSwapBuffers, __ATOMIC_ACQUIRE);
    return handle_egl_swap(dpy, surf, orig_fn, "eglSwapBuffers", count);
}

EGLBoolean hooked_adreno_eglSwapBuffers(EGLDisplay dpy, EGLSurface surf) {
    static std::atomic<uint64_t> count { 0 };
    return handle_egl_swap(dpy, surf, orig_adreno_eglSwapBuffers, "adreno_eglSwapBuffers", count);
}

EGLBoolean hooked_mali_eglSwapBuffers(EGLDisplay dpy, EGLSurface surf) {
    static std::atomic<uint64_t> count { 0 };
    return handle_egl_swap(dpy, surf, orig_mali_eglSwapBuffers, "mali_eglSwapBuffers", count);
}

EGLBoolean hooked_eglSwapBuffersWithDamageKHR(EGLDisplay dpy, EGLSurface surf, const EGLint *rects, EGLint n_rects) {
    s_has_egl_or_vk.store(true, std::memory_order_relaxed);
    if (should_pace_graphics_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static std::atomic<uint64_t> count { 0 };
            uint64_t c = count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c <= 5 || c % 30 == 0) {
                LOGD("eglSwapBuffersWithDamageKHR: count=%llu, tid=%d",
                     static_cast<unsigned long long>(c), gettid());
            }
            FpsLimiterController::instance().pace_frame(false);
        }
    }
    auto fn = s_orig_eglSwapBuffersWithDamageKHR_gpa.load(std::memory_order_acquire);
    if (!fn)
        fn = __atomic_load_n(&orig_eglSwapBuffersWithDamageKHR, __ATOMIC_ACQUIRE);
    if (fn) {
        return fn(dpy, surf, rects, n_rects);
    }
    auto fallback = __atomic_load_n(&orig_eglSwapBuffers, __ATOMIC_ACQUIRE);
    if (fallback) {
        return fallback(dpy, surf);
    }
    return EGL_TRUE;
}

EGLBoolean hooked_eglSwapBuffersWithDamageEXT(EGLDisplay dpy, EGLSurface surf, const EGLint *rects, EGLint n_rects) {
    s_has_egl_or_vk.store(true, std::memory_order_relaxed);
    if (should_pace_graphics_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static std::atomic<uint64_t> count { 0 };
            uint64_t c = count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c <= 5 || c % 30 == 0) {
                LOGD("eglSwapBuffersWithDamageEXT: count=%llu, tid=%d",
                     static_cast<unsigned long long>(c), gettid());
            }
            FpsLimiterController::instance().pace_frame(false);
        }
    }
    auto fn = s_orig_eglSwapBuffersWithDamageEXT_gpa.load(std::memory_order_acquire);
    if (!fn)
        fn = __atomic_load_n(&orig_eglSwapBuffersWithDamageEXT, __ATOMIC_ACQUIRE);
    if (fn) {
        return fn(dpy, surf, rects, n_rects);
    }
    auto fallback = __atomic_load_n(&orig_eglSwapBuffers, __ATOMIC_ACQUIRE);
    if (fallback) {
        return fallback(dpy, surf);
    }
    return EGL_TRUE;
}

__eglMustCastToProperFunctionPointerType intercept_eglSwapBuffers(__eglMustCastToProperFunctionPointerType real_fn) {
    auto real_addr = reinterpret_cast<void *>(real_fn);
    if (real_addr && real_addr != reinterpret_cast<void *>(hooked_eglSwapBuffers) &&
        !HookRegistry::instance().is_hooked_symbol_address("libEGL.so", "eglSwapBuffers", real_addr)) {
        EGLSwapBuffersFn expected = nullptr;
        s_orig_eglSwapBuffers_gpa.compare_exchange_strong(
            expected, reinterpret_cast<EGLSwapBuffersFn>(real_fn), std::memory_order_acq_rel);
    }
    return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(hooked_eglSwapBuffers);
}

__eglMustCastToProperFunctionPointerType intercept_eglSwapBuffersWithDamageKHR(__eglMustCastToProperFunctionPointerType real_fn) {
    auto real_addr = reinterpret_cast<void *>(real_fn);
    if (real_addr && real_addr != reinterpret_cast<void *>(hooked_eglSwapBuffersWithDamageKHR) &&
        !HookRegistry::instance().is_hooked_symbol_address("libEGL.so", "eglSwapBuffersWithDamageKHR", real_addr)) {
        EGLSwapBuffersWithDamageFn expected = nullptr;
        s_orig_eglSwapBuffersWithDamageKHR_gpa.compare_exchange_strong(
            expected, reinterpret_cast<EGLSwapBuffersWithDamageFn>(real_fn), std::memory_order_acq_rel);
    }
    return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(hooked_eglSwapBuffersWithDamageKHR);
}

__eglMustCastToProperFunctionPointerType intercept_eglSwapBuffersWithDamageEXT(__eglMustCastToProperFunctionPointerType real_fn) {
    auto real_addr = reinterpret_cast<void *>(real_fn);
    if (real_addr && real_addr != reinterpret_cast<void *>(hooked_eglSwapBuffersWithDamageEXT) &&
        !HookRegistry::instance().is_hooked_symbol_address("libEGL.so", "eglSwapBuffersWithDamageEXT", real_addr)) {
        EGLSwapBuffersWithDamageFn expected = nullptr;
        s_orig_eglSwapBuffersWithDamageEXT_gpa.compare_exchange_strong(
            expected, reinterpret_cast<EGLSwapBuffersWithDamageFn>(real_fn), std::memory_order_acq_rel);
    }
    return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(hooked_eglSwapBuffersWithDamageEXT);
}

VkResult hooked_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *pPresentInfo) {
    s_has_egl_or_vk.store(true, std::memory_order_relaxed);
    if (should_pace_graphics_thread()) {
        PresentationScope scope;
        if (scope.should_pace()) {
            static std::atomic<uint64_t> count { 0 };
            uint64_t c = count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (c <= 5 || c % 30 == 0) {
                LOGD("vkQueuePresentKHR: count=%llu, tid=%d",
                     static_cast<unsigned long long>(c), gettid());
            }
            FpsLimiterController::instance().pace_frame(false);
        }
    }
    auto fn = s_orig_vkQueuePresentKHR.load(std::memory_order_acquire);
    if (!fn)
        fn = __atomic_load_n(&orig_vkQueuePresentKHR_sym, __ATOMIC_ACQUIRE);
    return fn ? fn(queue, pPresentInfo) : VK_SUCCESS;
}

PFN_vkVoidFunction intercept_vkQueuePresentKHR(PFN_vkVoidFunction real_fn) {
    if (!real_fn)
        return nullptr;
    auto proxy_addr = reinterpret_cast<void *>(hooked_vkQueuePresentKHR);
    auto real_addr = reinterpret_cast<void *>(real_fn);
    // never store the hooked exported symbol itself (causes infinite recursion on lazy libvulkan.so load)
    if (real_addr != proxy_addr &&
        !HookRegistry::instance().is_hooked_symbol_address("libvulkan.so", "vkQueuePresentKHR", real_addr)) {
        VkQueuePresentKHRFn expected = nullptr;
        s_orig_vkQueuePresentKHR.compare_exchange_strong(
            expected, reinterpret_cast<VkQueuePresentKHRFn>(real_fn), std::memory_order_acq_rel);
    }
    return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkQueuePresentKHR);
}

PFN_vkVoidFunction hooked_vkGetDeviceProcAddr(VkDevice device, const char *pName) {
    if (pName && strcmp(pName, "vkQueuePresentKHR") == 0) {
        if (orig_vkGetDeviceProcAddr) {
            PFN_vkVoidFunction real_func = orig_vkGetDeviceProcAddr(device, pName);
            if (!real_func)
                return nullptr;
            return intercept_vkQueuePresentKHR(real_func);
        }
        return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkQueuePresentKHR);
    }

    return orig_vkGetDeviceProcAddr ? orig_vkGetDeviceProcAddr(device, pName) : nullptr;
}

void hook_egl_symbols() {
    auto &reg = HookRegistry::instance();
    reg.hook_symbol("libEGL.so", "eglSwapBuffers",
                    reinterpret_cast<void *>(hooked_eglSwapBuffers),
                    reinterpret_cast<void **>(&orig_eglSwapBuffers));

    reg.hook_symbol("libEGL.so", "eglSwapBuffersWithDamageKHR",
                    reinterpret_cast<void *>(hooked_eglSwapBuffersWithDamageKHR),
                    reinterpret_cast<void **>(&orig_eglSwapBuffersWithDamageKHR));

    reg.hook_symbol("libEGL.so", "eglSwapBuffersWithDamageEXT",
                    reinterpret_cast<void *>(hooked_eglSwapBuffersWithDamageEXT),
                    reinterpret_cast<void **>(&orig_eglSwapBuffersWithDamageEXT));

    reg.register_egl_proc_interceptor("eglSwapBuffers", intercept_eglSwapBuffers);
    reg.register_egl_proc_interceptor("eglSwapBuffersWithDamageKHR", intercept_eglSwapBuffersWithDamageKHR);
    reg.register_egl_proc_interceptor("eglSwapBuffersWithDamageEXT", intercept_eglSwapBuffersWithDamageEXT);

    reg.hook_symbol("libEGL_adreno.so", "eglSwapBuffers",
                    reinterpret_cast<void *>(hooked_adreno_eglSwapBuffers),
                    reinterpret_cast<void **>(&orig_adreno_eglSwapBuffers));

    reg.hook_symbol("libGLES_mali.so", "eglSwapBuffers",
                    reinterpret_cast<void *>(hooked_mali_eglSwapBuffers),
                    reinterpret_cast<void **>(&orig_mali_eglSwapBuffers));
}

void hook_vulkan_symbols() {
    auto &reg = HookRegistry::instance();
    if (reg.hook_symbol("libvulkan.so", "vkQueuePresentKHR",
                        reinterpret_cast<void *>(hooked_vkQueuePresentKHR),
                        reinterpret_cast<void **>(&orig_vkQueuePresentKHR_sym))) {
        if (orig_vkQueuePresentKHR_sym) {
            s_orig_vkQueuePresentKHR.store(orig_vkQueuePresentKHR_sym, std::memory_order_release);
        }
    }

    reg.hook_symbol("libvulkan.so", "vkGetDeviceProcAddr",
                    reinterpret_cast<void *>(hooked_vkGetDeviceProcAddr),
                    reinterpret_cast<void **>(&orig_vkGetDeviceProcAddr));

    reg.register_vk_instance_proc_interceptor("vkQueuePresentKHR", intercept_vkQueuePresentKHR);
}

void hook_surface_symbols() {
    auto &reg = HookRegistry::instance();
    reg.hook_symbol("libgui.so",
                    "_ZN7android7Surface16hook_queueBufferEP13ANativeWindowP19ANativeWindowBufferi",
                    reinterpret_cast<void *>(hooked_Surface_hook_queueBuffer),
                    reinterpret_cast<void **>(&orig_Surface_hook_queueBuffer));

    reg.hook_symbol("libgui.so",
                    "_ZN7android7Surface11queueBufferEP19ANativeWindowBufferi",
                    reinterpret_cast<void *>(hooked_Surface_queueBuffer),
                    reinterpret_cast<void **>(&orig_Surface_queueBuffer));

    reg.hook_symbol("libgui.so",
                    "_ZN7android19BufferQueueProducer11queueBufferEiRKNS_22IGraphicBufferProducer16QueueBufferInputEPNS1_17QueueBufferOutputE",
                    reinterpret_cast<void *>(hooked_BufferQueueProducer_queueBuffer),
                    reinterpret_cast<void **>(&orig_BufferQueueProducer_queueBuffer));

    reg.hook_symbol("libnativewindow.so", "ANativeWindow_queueBuffer",
                    reinterpret_cast<void *>(hooked_ANativeWindow_queueBuffer),
                    reinterpret_cast<void **>(&orig_ANativeWindow_queueBuffer));
}

} // namespace

bool install_graphics_hooks() {
    LOGI("installing graphics present hooks via ShadowHook");
    HookRegistry::instance().init_shadowhook();

    hook_egl_symbols();
    hook_vulkan_symbols();
    hook_surface_symbols();

    return true;
}

} // namespace throttler
