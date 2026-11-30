#ifndef ZYGISK_THROTTLER_HOOK_REGISTRY_HPP
#define ZYGISK_THROTTLER_HOOK_REGISTRY_HPP

#include <EGL/egl.h>
#include <vulkan/vulkan.h>

#include <string>

namespace throttler {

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
    bool hook_symbol(const char *lib_name, const char *sym_name, void *proxy, void **orig_out);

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

} // namespace throttler

#endif
