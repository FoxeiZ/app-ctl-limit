#ifndef ZYGISK_THROTTLER_HOOK_REGISTRY_HPP
#define ZYGISK_THROTTLER_HOOK_REGISTRY_HPP

#include <EGL/egl.h>
#include <vulkan/vulkan.h>

#include <atomic>
#include <cstring>
#include <pthread.h>
#include <string>

namespace throttler {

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

using VkProcInterceptor = PFN_vkVoidFunction (*)(PFN_vkVoidFunction real_fn);
using EglProcInterceptor = __eglMustCastToProperFunctionPointerType (*)(__eglMustCastToProperFunctionPointerType real_fn);

class HookRegistry {
public:
    static HookRegistry &instance();

    // package of the process being specialised, used to locate the staged
    // ShadowHook helper on temporary-root builds
    void set_package(const std::string &package_name);

    void init_shadowhook();

    // hooks a symbol using RTLD_NOLOAD first (avoiding eager dlopen) and falls back to deferred sym_name hook
    bool hook_symbol(const char *lib_name, const char *sym_name, void *proxy, void **orig_out, bool warn_on_fail = true);

    // returns true if addr matches a hooked symbol target (immediate or deferred) to prevent recursive calls
    bool is_hooked_symbol_address(const char *lib_name, const char *sym_name, void *addr);

    // registers an interceptor on the shared vkGetInstanceProcAddr hook
    void register_vk_instance_proc_interceptor(const char *proc_name, VkProcInterceptor interceptor);

    // registers an interceptor on the shared eglGetProcAddress hook
    void register_egl_proc_interceptor(const char *proc_name, EglProcInterceptor interceptor);

private:
    HookRegistry() = default;
    void ensure_vk_instance_proc_hooked();
    void ensure_egl_proc_hooked();
};

template <typename Fn>
__eglMustCastToProperFunctionPointerType record_egl_interceptor(
    const char *lib_name, const char *sym_name,
    __eglMustCastToProperFunctionPointerType real_fn, Fn hook_fn, std::atomic<Fn> &slot) {
    auto real_addr = reinterpret_cast<void *>(real_fn);
    if (real_addr && real_addr != reinterpret_cast<void *>(hook_fn) &&
        !HookRegistry::instance().is_hooked_symbol_address(lib_name, sym_name, real_addr)) {
        Fn expected = nullptr;
        slot.compare_exchange_strong(expected, reinterpret_cast<Fn>(real_fn), std::memory_order_acq_rel);
    }
    return reinterpret_cast<__eglMustCastToProperFunctionPointerType>(hook_fn);
}

} // namespace throttler

#endif
