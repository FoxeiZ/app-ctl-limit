#include "gpu_spoof_controller.hpp"
#include "hook_registry.hpp"
#include "jni_utils.hpp"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <android/log.h>
#include <atomic>
#include <cctype>
#include <cstring>
#include <string>
#include <sys/system_properties.h>
#include <vulkan/vulkan.h>

#define TAG "ZygiskThrottlerGpuSpoof"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

namespace {

using GlGetStringFn = const GLubyte *(*)(GLenum);
using VkGetPhysDevPropsFn = void (VKAPI_PTR *)(VkPhysicalDevice, VkPhysicalDeviceProperties *);
using VkGetPhysDevProps2Fn = void (VKAPI_PTR *)(VkPhysicalDevice, VkPhysicalDeviceProperties2 *);
using VkGetPhysDevProps2KhrFn = void (VKAPI_PTR *)(VkPhysicalDevice, VkPhysicalDeviceProperties2KHR *);

GlGetStringFn orig_gles2_glGetString = nullptr;
GlGetStringFn orig_gles3_glGetString = nullptr;
GlGetStringFn orig_gles1_glGetString = nullptr;
std::atomic<GlGetStringFn> s_orig_glGetString_gpa { nullptr };

std::atomic<VkGetPhysDevPropsFn> s_orig_vkGetPhysicalDeviceProperties { nullptr };
std::atomic<VkGetPhysDevProps2Fn> s_orig_vkGetPhysicalDeviceProperties2 { nullptr };
std::atomic<VkGetPhysDevProps2KhrFn> s_orig_vkGetPhysicalDeviceProperties2KHR { nullptr };

VkGetPhysDevPropsFn orig_vkGetPhysicalDeviceProperties_sym = nullptr;
VkGetPhysDevProps2Fn orig_vkGetPhysicalDeviceProperties2_sym = nullptr;
VkGetPhysDevProps2KhrFn orig_vkGetPhysicalDeviceProperties2KHR_sym = nullptr;

using SysPropCallbackFn = void (*)(void *cookie, const char *name, const char *value, uint32_t serial);
int (*orig___system_property_get)(const char *name, char *value) = nullptr;
void (*orig___system_property_read_callback)(const prop_info *pi, SysPropCallbackFn callback, void *cookie) = nullptr;

uint32_t resolve_vendor_id(const char *vendor_str) {
    if (!vendor_str || vendor_str[0] == '\0')
        return 0;
    std::string v = vendor_str;
    std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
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

const GLubyte *handle_glGetString(GLenum name, GlGetStringFn orig_fn) {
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
    return orig_fn ? orig_fn(name) : nullptr;
}

const GLubyte *hooked_gles2_glGetString(GLenum name) {
    return handle_glGetString(name, orig_gles2_glGetString);
}

const GLubyte *hooked_gles3_glGetString(GLenum name) {
    return handle_glGetString(name, orig_gles3_glGetString);
}

const GLubyte *hooked_gles1_glGetString(GLenum name) {
    return handle_glGetString(name, orig_gles1_glGetString);
}

const GLubyte *hooked_gpa_glGetString(GLenum name) {
    auto fn = s_orig_glGetString_gpa.load(std::memory_order_acquire);
    if (!fn)
        fn = __atomic_load_n(&orig_gles2_glGetString, __ATOMIC_ACQUIRE);
    return handle_glGetString(name, fn);
}

__eglMustCastToProperFunctionPointerType intercept_glGetString(__eglMustCastToProperFunctionPointerType real_fn) {
    auto real_addr = reinterpret_cast<void *>(real_fn);
    if (real_addr && real_addr != reinterpret_cast<void *>(hooked_gpa_glGetString) &&
        !HookRegistry::instance().is_hooked_symbol_address("libGLESv2.so", "glGetString", real_addr) &&
        !HookRegistry::instance().is_hooked_symbol_address("libGLESv3.so", "glGetString", real_addr)) {
        GlGetStringFn expected = nullptr;
        s_orig_glGetString_gpa.compare_exchange_strong(
            expected, reinterpret_cast<GlGetStringFn>(real_fn), std::memory_order_acq_rel);
    }
    return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(hooked_gpa_glGetString);
}

void apply_spoof_to_vk_properties(VkPhysicalDeviceProperties *pProperties) {
    if (!pProperties)
        return;
    const auto &cfg = GpuSpoofController::instance().get_config();
    if (!cfg.enabled)
        return;

    if (cfg.renderer[0] != '\0') {
        strlcpy(pProperties->deviceName, cfg.renderer, sizeof(pProperties->deviceName));
    }
    uint32_t vid = resolve_vendor_id(cfg.vendor);
    if (vid != 0) {
        pProperties->vendorID = vid;
    }
}

VKAPI_ATTR void VKAPI_CALL hooked_vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties *pProperties) {
    auto fn = s_orig_vkGetPhysicalDeviceProperties.load(std::memory_order_acquire);
    if (!fn)
        fn = __atomic_load_n(&orig_vkGetPhysicalDeviceProperties_sym, __ATOMIC_ACQUIRE);
    if (fn) {
        fn(physicalDevice, pProperties);
    }
    apply_spoof_to_vk_properties(pProperties);
}

VKAPI_ATTR void VKAPI_CALL hooked_vkGetPhysicalDeviceProperties2(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProperties) {
    auto fn = s_orig_vkGetPhysicalDeviceProperties2.load(std::memory_order_acquire);
    if (!fn)
        fn = __atomic_load_n(&orig_vkGetPhysicalDeviceProperties2_sym, __ATOMIC_ACQUIRE);
    if (fn) {
        fn(physicalDevice, pProperties);
    }
    if (pProperties) {
        apply_spoof_to_vk_properties(&pProperties->properties);
    }
}

VKAPI_ATTR void VKAPI_CALL hooked_vkGetPhysicalDeviceProperties2KHR(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2KHR *pProperties) {
    auto fn = s_orig_vkGetPhysicalDeviceProperties2KHR.load(std::memory_order_acquire);
    if (!fn)
        fn = __atomic_load_n(&orig_vkGetPhysicalDeviceProperties2KHR_sym, __ATOMIC_ACQUIRE);
    if (fn) {
        fn(physicalDevice, pProperties);
    }
    if (pProperties) {
        apply_spoof_to_vk_properties(&pProperties->properties);
    }
}

template <typename Fn>
PFN_vkVoidFunction record_vk_interceptor(PFN_vkVoidFunction real_fn, Fn hook_fn,
                                         const char *sym_name, std::atomic<Fn> &slot) {
    if (!real_fn)
        return nullptr;
    auto real_addr = reinterpret_cast<void *>(real_fn);
    if (real_addr != reinterpret_cast<void *>(hook_fn) &&
        !HookRegistry::instance().is_hooked_symbol_address("libvulkan.so", sym_name, real_addr)) {
        Fn expected = nullptr;
        slot.compare_exchange_strong(expected, reinterpret_cast<Fn>(real_fn), std::memory_order_acq_rel);
    }
    return reinterpret_cast<PFN_vkVoidFunction>(hook_fn);
}

PFN_vkVoidFunction intercept_vkGetPhysicalDeviceProperties(PFN_vkVoidFunction real_fn) {
    return record_vk_interceptor(real_fn, hooked_vkGetPhysicalDeviceProperties,
                                 "vkGetPhysicalDeviceProperties", s_orig_vkGetPhysicalDeviceProperties);
}

PFN_vkVoidFunction intercept_vkGetPhysicalDeviceProperties2(PFN_vkVoidFunction real_fn) {
    return record_vk_interceptor(real_fn, hooked_vkGetPhysicalDeviceProperties2,
                                 "vkGetPhysicalDeviceProperties2", s_orig_vkGetPhysicalDeviceProperties2);
}

PFN_vkVoidFunction intercept_vkGetPhysicalDeviceProperties2KHR(PFN_vkVoidFunction real_fn) {
    return record_vk_interceptor(real_fn, hooked_vkGetPhysicalDeviceProperties2KHR,
                                 "vkGetPhysicalDeviceProperties2KHR", s_orig_vkGetPhysicalDeviceProperties2KHR);
}

struct SysPropCallbackWrap {
    SysPropCallbackFn user_cb;
    void *user_cookie;
};

void spoofed_prop_callback(void *cookie, const char *name, const char *value, uint32_t serial) {
    auto *wrap = static_cast<SysPropCallbackWrap *>(cookie);
    if (!wrap || !wrap->user_cb)
        return;

    const char *out_val = value;
    const auto &cfg = GpuSpoofController::instance().get_config();
    if (cfg.enabled && name) {
        if (strcmp(name, "ro.product.model") == 0 && cfg.device_model[0] != '\0') {
            out_val = cfg.device_model;
        } else if (strcmp(name, "ro.product.manufacturer") == 0 && cfg.device_manufacturer[0] != '\0') {
            out_val = cfg.device_manufacturer;
        }
    }
    wrap->user_cb(wrap->user_cookie, name, out_val, serial);
}

void hooked___system_property_read_callback(const prop_info *pi, SysPropCallbackFn callback, void *cookie) {
    if (!orig___system_property_read_callback)
        return;
    if (!callback) {
        orig___system_property_read_callback(pi, callback, cookie);
        return;
    }
    SysPropCallbackWrap wrap { callback, cookie };
    orig___system_property_read_callback(pi, spoofed_prop_callback, &wrap);
}

int hooked___system_property_get(const char *name, char *value) {
    const auto &cfg = GpuSpoofController::instance().get_config();
    if (cfg.enabled && name && value) {
        if (strcmp(name, "ro.product.model") == 0 && cfg.device_model[0] != '\0') {
            strlcpy(value, cfg.device_model, PROP_VALUE_MAX);
            return static_cast<int>(strlen(value));
        }
        if (strcmp(name, "ro.product.manufacturer") == 0 && cfg.device_manufacturer[0] != '\0') {
            strlcpy(value, cfg.device_manufacturer, PROP_VALUE_MAX);
            return static_cast<int>(strlen(value));
        }
    }
    if (orig___system_property_get) {
        return orig___system_property_get(name, value);
    }
    return 0;
}

} // namespace

GpuSpoofController &GpuSpoofController::instance() {
    static GpuSpoofController ctrl;
    return ctrl;
}

const char *GpuSpoofController::get_real_gl_string(uint32_t name) {
    GlGetStringFn fn = __atomic_load_n(&orig_gles2_glGetString, __ATOMIC_ACQUIRE);
    if (!fn)
        fn = __atomic_load_n(&orig_gles3_glGetString, __ATOMIC_ACQUIRE);
    if (!fn)
        fn = s_orig_glGetString_gpa.load(std::memory_order_acquire);
    if (!fn)
        return nullptr;
    return reinterpret_cast<const char *>(fn(static_cast<GLenum>(name)));
}

bool GpuSpoofController::init(const AppConfig &config) {
    config_ = config.gpu_spoof;
    return true;
}

void GpuSpoofController::install_hooks() {
    if (hooks_installed_)
        return;
    hooks_installed_ = true;

    auto &reg = HookRegistry::instance();
    LOGI("installing GPU and device spoofing hooks");

    reg.hook_symbol("libGLESv2.so", "glGetString",
                    reinterpret_cast<void *>(hooked_gles2_glGetString),
                    reinterpret_cast<void **>(&orig_gles2_glGetString));

    reg.hook_symbol("libGLESv3.so", "glGetString",
                    reinterpret_cast<void *>(hooked_gles3_glGetString),
                    reinterpret_cast<void **>(&orig_gles3_glGetString));

    reg.hook_symbol("libGLESv1_CM.so", "glGetString",
                    reinterpret_cast<void *>(hooked_gles1_glGetString),
                    reinterpret_cast<void **>(&orig_gles1_glGetString));

    reg.register_egl_proc_interceptor("glGetString", intercept_glGetString);

    if (reg.hook_symbol("libvulkan.so", "vkGetPhysicalDeviceProperties",
                        reinterpret_cast<void *>(hooked_vkGetPhysicalDeviceProperties),
                        reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties_sym))) {
        if (orig_vkGetPhysicalDeviceProperties_sym) {
            s_orig_vkGetPhysicalDeviceProperties.store(orig_vkGetPhysicalDeviceProperties_sym, std::memory_order_release);
        }
    }

    if (reg.hook_symbol("libvulkan.so", "vkGetPhysicalDeviceProperties2",
                        reinterpret_cast<void *>(hooked_vkGetPhysicalDeviceProperties2),
                        reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties2_sym))) {
        if (orig_vkGetPhysicalDeviceProperties2_sym) {
            s_orig_vkGetPhysicalDeviceProperties2.store(orig_vkGetPhysicalDeviceProperties2_sym, std::memory_order_release);
        }
    }

    if (reg.hook_symbol("libvulkan.so", "vkGetPhysicalDeviceProperties2KHR",
                        reinterpret_cast<void *>(hooked_vkGetPhysicalDeviceProperties2KHR),
                        reinterpret_cast<void **>(&orig_vkGetPhysicalDeviceProperties2KHR_sym))) {
        if (orig_vkGetPhysicalDeviceProperties2KHR_sym) {
            s_orig_vkGetPhysicalDeviceProperties2KHR.store(orig_vkGetPhysicalDeviceProperties2KHR_sym, std::memory_order_release);
        }
    }

    // dispatch through shared vkGetInstanceProcAddr hook to avoid UNIQUE mode collision
    reg.register_vk_instance_proc_interceptor("vkGetPhysicalDeviceProperties", intercept_vkGetPhysicalDeviceProperties);
    reg.register_vk_instance_proc_interceptor("vkGetPhysicalDeviceProperties2", intercept_vkGetPhysicalDeviceProperties2);
    reg.register_vk_instance_proc_interceptor("vkGetPhysicalDeviceProperties2KHR", intercept_vkGetPhysicalDeviceProperties2KHR);

    reg.hook_symbol("libc.so", "__system_property_get",
                    reinterpret_cast<void *>(hooked___system_property_get),
                    reinterpret_cast<void **>(&orig___system_property_get));

    reg.hook_symbol("libc.so", "__system_property_read_callback",
                    reinterpret_cast<void *>(hooked___system_property_read_callback),
                    reinterpret_cast<void **>(&orig___system_property_read_callback));
}

void set_static_build_field(JNIEnv *env, jclass build_cls, const char *field_name, const char *value) {
    if (!value || value[0] == '\0')
        return;
    jfieldID fid = env->GetStaticFieldID(build_cls, field_name, "Ljava/lang/String;");
    if (jni_utils::clear_if_exception(env, field_name) || !fid)
        return;
    jstring jval = env->NewStringUTF(value);
    if (jni_utils::clear_if_exception(env, "NewStringUTF Build value") || !jval)
        return;
    env->SetStaticObjectField(build_cls, fid, jval);
    jni_utils::clear_if_exception(env, field_name);
}

void spoof_java_build_fields(const GpuSpoofConfig &cfg) {
    if (cfg.device_model[0] == '\0' && cfg.device_manufacturer[0] == '\0')
        return;

    JNIEnv *env = jni_utils::get_jni_env();
    if (!env)
        return;

    JniLocalFrame frame(env, 16);
    if (!frame.ok())
        return;

    jclass build_cls = env->FindClass("android/os/Build");
    if (jni_utils::clear_if_exception(env, "FindClass android/os/Build") || !build_cls)
        return;

    set_static_build_field(env, build_cls, "MODEL", cfg.device_model);
    set_static_build_field(env, build_cls, "MANUFACTURER", cfg.device_manufacturer);
    LOGI("spoofed android.os.Build fields via JNI (model=%s, manufacturer=%s)",
         cfg.device_model[0] ? cfg.device_model : "<unchanged>",
         cfg.device_manufacturer[0] ? cfg.device_manufacturer : "<unchanged>");
}

void GpuSpoofController::post_specialize() {
    if (config_.enabled) {
        install_hooks();
        spoof_java_build_fields(config_);
    }
}

void GpuSpoofController::shutdown() {
    // hooks remain loaded in memory to prevent crash
}

} // namespace throttler
