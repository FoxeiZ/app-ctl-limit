/*
 * Temporary-root support for the vendored ShadowHook build.
 *
 * ShadowHook locates the linker's soinfo layout by dlopen()ing
 * "libshadowhook_nothing.so" and scanning the freshly constructed library.
 * The library is normally installed into /system/lib64 by the module mount at
 * post-fs-data. When KernelSU is late-loaded that mount never happens, so the
 * lookup fails and every graphics hook is refused with "Init linker mod
 * failed".
 *
 * The root companion stages a copy in the app's code_cache. Instead of
 * preloading it (which would run its constructors before ShadowHook installs
 * its hooks and break the scan), redirect exactly that one dlopen() to the
 * staged absolute path. ShadowHook then loads it fresh as usual.
 *
 * Linked with -Wl,--wrap=dlopen; every other dlopen() passes through.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>

extern void *__real_dlopen(const char *filename, int flags);

static _Atomic(const char *) g_nothing_path = NULL;

void throttler_set_nothing_path(const char *path) {
    atomic_store_explicit(&g_nothing_path, path, memory_order_release);
}

void *__wrap_dlopen(const char *filename, int flags) {
    const char *redirect = atomic_load_explicit(&g_nothing_path, memory_order_acquire);
    if (filename != NULL && redirect != NULL &&
        strcmp(filename, "libshadowhook_nothing.so") == 0) {
        void *handle = __real_dlopen(redirect, flags);
        if (handle != NULL)
            return handle;
    }
    return __real_dlopen(filename, flags);
}
