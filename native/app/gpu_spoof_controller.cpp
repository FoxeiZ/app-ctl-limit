#include "gpu_spoof_controller.hpp"
#include <shadowhook.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <android/log.h>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <sys/system_properties.h>
#include <vulkan/vulkan.h>

#define TAG "ZygiskThrottlerGpuSpoof"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

static const GLubyte *(*orig_glGetString)(GLenum name) = nullptr;
static const GLubyte *(*orig_glGetStringi)(GLenum name, GLuint index) = nullptr;

static void (*orig_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties *) = nullptr;
static void (*orig_vkGetPhysicalDeviceProperties2)(VkPhysicalDevice, VkPhysicalDeviceProperties2 *) = nullptr;
static void (*orig_vkGetPhysicalDeviceProperties2KHR)(VkPhysicalDevice, VkPhysicalDeviceProperties2KHR *) = nullptr;
static PFN_vkVoidFunction (*orig_vkGetInstanceProcAddr)(VkInstance, const char *) = nullptr;

static int (*orig___system_property_get)(const char *name, char *value) = nullptr;

static uint32_t resolve_vendor_id(const char *vendor_str) {
    if (!vendor_str || vendor_str[0] == '\0')
        return 0;
    std::string v = vendor_str;
    std::transform(v.begin(), v.end(), v.begin(), ::tolower);
    if (v.find("qualcomm") != std::string::npos)
        return 0x5143;
    if (v.find("arm") != std::string::npos)
        return 0x13B5;
    if (v.find("nvidia") != std::string::npos)
        return 0x10DE;
    if (v.find("apple") != std::string::npos)
        return 0x106B;
    if (v.find("imagination") != std::string::npos || v.find("img") != std::string::npos)
        return 0x1010;
    if (v.find("intel") != std::string::npos)
        return 0x8086;
    return 0;
}

static const GLubyte *hooked_glGetString(GLenum name) {
    const auto &cfg = GpuSpoofController::instance().get_config();
    if (cfg.enabled) {
        if (name == GL_RENDERER && cfg.renderer[0] != '\0') {
            return reinterpret_cast<const GLubyte *>(cfg.renderer);
        }
        if (name == GL_VENDOR && cfg.vendor[0] != '\0') {
            return reinterpret_cast<const GLubyte *>(cfg.vendor);
        }
        if (name == GL_VERSION && cfg.version[0] != '\0') {
            return reinterpret_cast<const GLubyte *>(cfg.version);
        }
        if (name == GL_EXTENSIONS && cfg.extensions[0] != '\0') {
            return reinterpret_cast<const GLubyte *>(cfg.extensions);
        }
    }
    if (orig_glGetString) {
        return orig_glGetString(name);
    }
    return nullptr;
}

static const GLubyte *hooked_glGetStringi(GLenum name, GLuint index) {
    if (orig_glGetStringi) {
        return orig_glGetStringi(name, index);
    }
    return nullptr;
}

static void apply_spoof_to_vk_properties(VkPhysicalDeviceProperties *pProperties) {
    if (!pProperties)
        return;
    const auto &cfg = GpuSpoofController::instance().get_config();
    if (!cfg.enabled)
        return;

    if (cfg.renderer[0] != '\0') {
        strncpy(pProperties->deviceName, cfg.renderer, sizeof(pProperties->deviceName) - 1);
        pProperties->deviceName[sizeof(pProperties->deviceName) - 1] = '\0';
    }
    uint32_t vid = resolve_vendor_id(cfg.vendor);
    if (vid != 0) {
        pProperties->vendorID = vid;
    }
}

static void hooked_vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties *pProperties) {
    if (orig_vkGetPhysicalDeviceProperties) {
        orig_vkGetPhysicalDeviceProperties(physicalDevice, pProperties);
    }
    apply_spoof_to_vk_properties(pProperties);
}

static void hooked_vkGetPhysicalDeviceProperties2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProperties) {
    if (orig_vkGetPhysicalDeviceProperties2) {
        orig_vkGetPhysicalDeviceProperties2(physicalDevice, pProperties);
    }
    if (pProperties) {
        apply_spoof_to_vk_properties(&pProperties->properties);
    }
}

static void hooked_vkGetPhysicalDeviceProperties2KHR(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2KHR *pProperties) {
    if (orig_vkGetPhysicalDeviceProperties2KHR) {
        orig_vkGetPhysicalDeviceProperties2KHR(physicalDevice, pProperties);
    }
    if (pProperties) {
        apply_spoof_to_vk_properties(&pProperties->properties);
    }
}

static PFN_vkVoidFunction hooked_vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
    if (pName) {
        if (strcmp(pName, "vkGetPhysicalDeviceProperties") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkGetPhysicalDeviceProperties);
        }
        if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkGetPhysicalDeviceProperties2);
        }
        if (strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(hooked_vkGetPhysicalDeviceProperties2KHR);
        }
    }
    if (orig_vkGetInstanceProcAddr) {
        return orig_vkGetInstanceProcAddr(instance, pName);
    }
    return nullptr;
}

static int hooked___system_property_get(const char *name, char *value) {
    const auto &cfg = GpuSpoofController::instance().get_config();
    if (cfg.enabled && name && value) {
        if (strcmp(name, "ro.product.model") == 0 && cfg.device_model[0] != '\0') {
            strncpy(value, cfg.device_model, PROP_VALUE_MAX - 1);
            value[PROP_VALUE_MAX - 1] = '\0';
            return static_cast<int>(strlen(value));
        }
        if (strcmp(name, "ro.product.manufacturer") == 0 && cfg.device_manufacturer[0] != '\0') {
            strncpy(value, cfg.device_manufacturer, PROP_VALUE_MAX - 1);
            value[PROP_VALUE_MAX - 1] = '\0';
            return static_cast<int>(strlen(value));
        }
    }
    if (orig___system_property_get) {
        return orig___system_property_get(name, value);
    }
    return 0;
}

GpuSpoofController &GpuSpoofController::instance() {
    static GpuSpoofController ctrl;
    return ctrl;
}

bool GpuSpoofController::init(const AppConfig &config) {
    config_ = config.gpu_spoof;
    return true;
}

static void hook_target_symbol(void *handle, const char *libname, const char *symbol, void *proxy, void **orig) {
    void *sym = handle ? dlsym(handle, symbol) : nullptr;
    void *stub = nullptr;
    if (sym) {
        stub = shadowhook_hook_sym_addr(sym, proxy, orig);
    } else {
        stub = shadowhook_hook_sym_name(libname, symbol, proxy, orig);
    }
    if (stub) {
        LOGD("hooked %s in %s successfully", symbol, libname);
    } else {
        int err = shadowhook_get_errno();
        LOGW("failed to hook %s in %s: err %d (%s)", symbol, libname, err, shadowhook_to_errmsg(err));
    }
}

void GpuSpoofController::install_hooks() {
    if (hooks_installed_)
        return;
    hooks_installed_ = true;

    shadowhook_init(SHADOWHOOK_MODE_UNIQUE, true);
    LOGI("installing GPU and device spoofing hooks");

    void *gles2_handle = dlopen("libGLESv2.so", RTLD_NOW);
    void *gles3_handle = dlopen("libGLESv3.so", RTLD_NOW);
    void *gles1_handle = dlopen("libGLESv1_CM.so", RTLD_NOW);
    void *vk_handle = dlopen("libvulkan.so", RTLD_NOW);
    void *libc_handle = dlopen("libc.so", RTLD_NOW);

    hook_target_symbol(gles2_handle, "libGLESv2.so", "glGetString",
                       reinterpret_cast<void *>(hooked_glGetString),
                       reinterpret_cast<void **>(&orig_glGetString));

    hook_target_symbol(gles2_handle, "libGLESv2.so", "glGetStringi",
                       reinterpret_cast<void *>(hooked_glGetStringi),
                       reinterpret_cast<void **>(&orig_glGetStringi));

    if (gles3_handle) {
        hook_target_symbol(gles3_handle, "libGLESv3.so", "glGetString",
                           reinterpret_cast<void *>(hooked_glGetString),
                           reinterpret_cast<void **>(&orig_glGetString));
        hook_target_symbol(gles3_handle, "libGLESv3.so", "glGetStringi",
                           reinterpret_cast<void *>(hooked_glGetStringi),
                           reinterpret_cast<void **>(&orig_glGetStringi));
    }

    if (gles1_handle) {
        hook_target_symbol(gles1_handle, "libGLESv1_CM.so", "glGetString",
                           reinterpret_cast<void *>(hooked_glGetString),
                           reinterpret_cast<void **>(&orig_glGetString));
    }

    hook_target_symbol(vk_handle, "libvulkan.so", "vkGetPhysicalDeviceProperties",
                       reinterpret_cast<void *>(hooked_vkGetPhysicalDeviceProperties),
                       reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties));

    hook_target_symbol(vk_handle, "libvulkan.so", "vkGetPhysicalDeviceProperties2",
                       reinterpret_cast<void *>(hooked_vkGetPhysicalDeviceProperties2),
                       reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties2));

    hook_target_symbol(vk_handle, "libvulkan.so", "vkGetPhysicalDeviceProperties2KHR",
                       reinterpret_cast<void *>(hooked_vkGetPhysicalDeviceProperties2KHR),
                       reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties2KHR));

    hook_target_symbol(vk_handle, "libvulkan.so", "vkGetInstanceProcAddr",
                       reinterpret_cast<void *>(hooked_vkGetInstanceProcAddr),
                       reinterpret_cast<void **>(&orig_vkGetInstanceProcAddr));

    hook_target_symbol(libc_handle, "libc.so", "__system_property_get",
                       reinterpret_cast<void *>(hooked___system_property_get),
                       reinterpret_cast<void **>(&orig___system_property_get));
}

void GpuSpoofController::post_specialize() {
    if (config_.enabled) {
        install_hooks();
    }
}

void GpuSpoofController::shutdown() {
    // hooks remain loaded in memory to prevent crash
}

} // namespace throttler
