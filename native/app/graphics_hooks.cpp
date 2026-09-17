#include "graphics_hooks.hpp"
#include "fps_limiter_controller.hpp"
#include <shadowhook.h>

#include <EGL/egl.h>
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <cstring>
#include <android/log.h>

#define TAG "ZygiskThrottlerHooks"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

static EGLBoolean (*orig_eglSwapBuffers)(EGLDisplay dpy, EGLSurface surf) = nullptr;
static VkResult (*orig_vkQueuePresentKHR)(VkQueue queue, const VkPresentInfoKHR *pPresentInfo) = nullptr;
static PFN_vkVoidFunction (*orig_vkGetDeviceProcAddr)(VkDevice device, const char *pName) = nullptr;
static PFN_vkVoidFunction (*orig_vkGetInstanceProcAddr)(VkInstance instance, const char *pName) = nullptr;

static EGLBoolean hooked_eglSwapBuffers(EGLDisplay dpy, EGLSurface surf) {
    FpsLimiterController::instance().pace_frame();
    if (orig_eglSwapBuffers) {
        return orig_eglSwapBuffers(dpy, surf);
    }
    return EGL_TRUE;
}

static VkResult hooked_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *pPresentInfo) {
    FpsLimiterController::instance().pace_frame();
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

bool install_graphics_hooks() {
    LOGI("installing graphics present hooks via ShadowHook");
    shadowhook_init(SHADOWHOOK_MODE_SHARED, false);

    void *egl_handle = dlopen("libEGL.so", RTLD_NOW);
    void *vk_handle = dlopen("libvulkan.so", RTLD_NOW);

    // hook EGL swap buffers
    void *egl_stub = shadowhook_hook_sym_name(
        "libEGL.so",
        "eglSwapBuffers",
        reinterpret_cast<void *>(hooked_eglSwapBuffers),
        reinterpret_cast<void **>(&orig_eglSwapBuffers)
    );
    if (egl_stub) {
        LOGI("libEGL.so:eglSwapBuffers hooked via sym_name");
    } else if (egl_handle) {
        void *sym = dlsym(egl_handle, "eglSwapBuffers");
        if (sym) {
            void *stub = shadowhook_hook_sym_addr(
                sym,
                reinterpret_cast<void *>(hooked_eglSwapBuffers),
                reinterpret_cast<void **>(&orig_eglSwapBuffers)
            );
            if (stub) {
                LOGI("libEGL.so:eglSwapBuffers hooked via sym_addr");
            }
        }
    }

    // hook Vulkan present
    void *vk_stub = shadowhook_hook_sym_name(
        "libvulkan.so",
        "vkQueuePresentKHR",
        reinterpret_cast<void *>(hooked_vkQueuePresentKHR),
        reinterpret_cast<void **>(&orig_vkQueuePresentKHR)
    );
    if (vk_stub) {
        LOGI("libvulkan.so:vkQueuePresentKHR hooked via sym_name");
    } else if (vk_handle) {
        void *sym = dlsym(vk_handle, "vkQueuePresentKHR");
        if (sym) {
            void *stub = shadowhook_hook_sym_addr(
                sym,
                reinterpret_cast<void *>(hooked_vkQueuePresentKHR),
                reinterpret_cast<void **>(&orig_vkQueuePresentKHR)
            );
            if (stub) {
                LOGI("libvulkan.so:vkQueuePresentKHR hooked via sym_addr");
            }
        }
    }

    // hook Vulkan proc addr resolution
    shadowhook_hook_sym_name(
        "libvulkan.so",
        "vkGetDeviceProcAddr",
        reinterpret_cast<void *>(hooked_vkGetDeviceProcAddr),
        reinterpret_cast<void **>(&orig_vkGetDeviceProcAddr)
    );

    shadowhook_hook_sym_name(
        "libvulkan.so",
        "vkGetInstanceProcAddr",
        reinterpret_cast<void *>(hooked_vkGetInstanceProcAddr),
        reinterpret_cast<void **>(&orig_vkGetInstanceProcAddr)
    );

    return true;
}

} // namespace throttler
