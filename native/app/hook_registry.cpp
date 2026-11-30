#include "hook_registry.hpp"
#include <shadowhook.h>

#include <android/log.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

#define TAG "ZygiskThrottlerHooks"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

// implemented in dlopen_wrap.c, linked with -Wl,--wrap=dlopen
extern "C" void throttler_set_nothing_path(const char *path);

namespace throttler {

namespace {

std::once_flag s_shadowhook_once;
std::once_flag s_vk_ipa_once;
std::once_flag s_egl_gpa_once;

// Outlives shadowhook_init(); the wrapper keeps a pointer to it.
std::string s_nothing_path;

// Package name handed over by AppManager before hooks are installed.
std::string s_package_name;

// Where the root companion stages libshadowhook_nothing.so when the module
// was late-loaded and its system/lib64 was never mounted. Empty on a normal
// install, which leaves the dlopen wrapper inactive.
std::string shadowhook_helper_path() {
    if (s_package_name.empty())
        return {};

    std::string pkg = s_package_name;
    const size_t colon = pkg.find(':');
    if (colon != std::string::npos)
        pkg.resize(colon);
    if (pkg.empty())
        return {};

    char user_dir[32];
    snprintf(user_dir, sizeof(user_dir), "/data/user/%u",
             static_cast<unsigned>(getuid() / 100000U));

    std::string path =
        std::string(user_dir) + "/" + pkg + "/code_cache/libshadowhook_nothing.so";
    if (access(path.c_str(), R_OK) == 0)
        return path;
    LOGD("helper not staged: %s (errno %d)", path.c_str(), errno);

    path = "/data/data/" + pkg + "/code_cache/libshadowhook_nothing.so";
    if (access(path.c_str(), R_OK) == 0)
        return path;
    LOGD("helper not staged: %s (errno %d)", path.c_str(), errno);

    return {};
}

std::mutex s_hook_mutex;
std::unordered_set<void *> s_hooked_addrs;
std::unordered_set<std::string> s_hooked_names;

std::mutex s_vk_map_mutex;
std::unordered_map<std::string, VkProcInterceptor> s_vk_interceptors;
PFN_vkVoidFunction (*orig_vkGetInstanceProcAddr)(VkInstance, const char *) = nullptr;

std::mutex s_egl_map_mutex;
std::unordered_map<std::string, EglProcInterceptor> s_egl_interceptors;
__eglMustCastToProperFunctionPointerType (*orig_eglGetProcAddress)(const char *) = nullptr;

PFN_vkVoidFunction hooked_vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
    PFN_vkVoidFunction real_fn = orig_vkGetInstanceProcAddr ? orig_vkGetInstanceProcAddr(instance, pName) : nullptr;
    if (!pName || !real_fn) {
        return real_fn;
    }

    VkProcInterceptor interceptor = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_vk_map_mutex);
        auto it = s_vk_interceptors.find(pName);
        if (it != s_vk_interceptors.end()) {
            interceptor = it->second;
        }
    }

    if (interceptor) {
        return interceptor(real_fn);
    }
    return real_fn;
}

__eglMustCastToProperFunctionPointerType hooked_eglGetProcAddress(const char *procname) {
    __eglMustCastToProperFunctionPointerType real_fn =
        orig_eglGetProcAddress ? orig_eglGetProcAddress(procname) : nullptr;
    if (!procname || !real_fn) {
        return real_fn;
    }

    EglProcInterceptor interceptor = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_egl_map_mutex);
        auto it = s_egl_interceptors.find(procname);
        if (it != s_egl_interceptors.end()) {
            interceptor = it->second;
        }
    }

    if (interceptor) {
        return interceptor(real_fn);
    }
    return real_fn;
}

} // namespace

HookRegistry &HookRegistry::instance() {
    static HookRegistry registry;
    return registry;
}

void HookRegistry::set_package(const std::string &package_name) {
    s_package_name = package_name;
}

void HookRegistry::init_shadowhook() {
    std::call_once(s_shadowhook_once, []() {
#if defined(ZYGISK_THROTTLER_DEBUG)
        constexpr bool debuggable = (ZYGISK_THROTTLER_DEBUG != 0);
#elif defined(NDEBUG)
        constexpr bool debuggable = false;
#else
        constexpr bool debuggable = true;
#endif
        s_nothing_path = shadowhook_helper_path();
        if (!s_nothing_path.empty()) {
            throttler_set_nothing_path(s_nothing_path.c_str());
            LOGI("using staged shadowhook helper: %s", s_nothing_path.c_str());
        }
        int res = shadowhook_init(SHADOWHOOK_MODE_UNIQUE, debuggable);
        LOGI("shadowhook_init(UNIQUE, debug=%d) -> %d (%s)",
             debuggable ? 1 : 0, res, shadowhook_to_errmsg(res));
    });
}

bool HookRegistry::hook_symbol(const char *lib_name, const char *sym_name, void *proxy, void **orig_out) {
    if (!lib_name || !sym_name || !proxy || !orig_out)
        return false;

    init_shadowhook();

    std::lock_guard<std::mutex> lock(s_hook_mutex);

    // probe already-loaded library without forcing an unused driver into memory
    void *handle = dlopen(lib_name, RTLD_NOW | RTLD_NOLOAD);
    if (handle) {
        void *sym_addr = dlsym(handle, sym_name);
        dlclose(handle);
        if (sym_addr) {
            if (s_hooked_addrs.count(sym_addr) > 0) {
                LOGD("skipping duplicate hook for %s:%s at %p", lib_name, sym_name, sym_addr);
                return false;
            }
            void *stub = shadowhook_hook_sym_addr(sym_addr, proxy, orig_out);
            int err = shadowhook_get_errno();
            if (stub && err == SHADOWHOOK_ERRNO_OK) {
                s_hooked_addrs.insert(sym_addr);
                LOGD("hooked addr %s:%s at %p", lib_name, sym_name, sym_addr);
                return true;
            }
            LOGW("hook_sym_addr %s:%s failed: err %d (%s)",
                 lib_name, sym_name, err, shadowhook_to_errmsg(err));
        }
    }

    std::string key = std::string(lib_name) + ":" + sym_name;
    if (s_hooked_names.count(key) > 0) {
        LOGD("skipping duplicate deferred hook for %s", key.c_str());
        return false;
    }

    void *stub = shadowhook_hook_sym_name(lib_name, sym_name, proxy, orig_out);
    int err = shadowhook_get_errno();
    if (stub && (err == SHADOWHOOK_ERRNO_OK || err == SHADOWHOOK_ERRNO_PENDING)) {
        s_hooked_names.insert(key);
        LOGD("hooked sym %s -> status %d (%s)", key.c_str(), err, shadowhook_to_errmsg(err));
        return true;
    }
    LOGW("hook_sym_name %s failed: err %d (%s)", key.c_str(), err, shadowhook_to_errmsg(err));
    return false;
}

bool HookRegistry::is_hooked_symbol_address(const char *lib_name, const char *sym_name, void *addr) {
    if (!addr)
        return false;

    std::lock_guard<std::mutex> lock(s_hook_mutex);
    if (s_hooked_addrs.count(addr) > 0)
        return true;

    if (!lib_name || !sym_name)
        return false;

    std::string key = std::string(lib_name) + ":" + sym_name;
    if (s_hooked_names.count(key) == 0)
        return false;

    void *handle = dlopen(lib_name, RTLD_NOW | RTLD_NOLOAD);
    if (!handle)
        return false;
    void *sym_addr = dlsym(handle, sym_name);
    dlclose(handle);
    if (sym_addr) {
        s_hooked_addrs.insert(sym_addr);
    }
    return sym_addr == addr;
}

void HookRegistry::ensure_vk_instance_proc_hooked() {
    std::call_once(s_vk_ipa_once, [this]() {
        hook_symbol("libvulkan.so", "vkGetInstanceProcAddr",
                    reinterpret_cast<void *>(hooked_vkGetInstanceProcAddr),
                    reinterpret_cast<void **>(&orig_vkGetInstanceProcAddr));
    });
}

void HookRegistry::register_vk_instance_proc_interceptor(const char *proc_name, VkProcInterceptor interceptor) {
    if (!proc_name || !interceptor)
        return;
    {
        std::lock_guard<std::mutex> lock(s_vk_map_mutex);
        s_vk_interceptors[proc_name] = interceptor;
    }
    ensure_vk_instance_proc_hooked();
}

void HookRegistry::ensure_egl_proc_hooked() {
    std::call_once(s_egl_gpa_once, [this]() {
        hook_symbol("libEGL.so", "eglGetProcAddress",
                    reinterpret_cast<void *>(hooked_eglGetProcAddress),
                    reinterpret_cast<void **>(&orig_eglGetProcAddress));
    });
}

void HookRegistry::register_egl_proc_interceptor(const char *proc_name, EglProcInterceptor interceptor) {
    if (!proc_name || !interceptor)
        return;
    {
        std::lock_guard<std::mutex> lock(s_egl_map_mutex);
        s_egl_interceptors[proc_name] = interceptor;
    }
    ensure_egl_proc_hooked();
}

} // namespace throttler
