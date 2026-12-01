#include <EGL/egl.h>
#include <GLES3/gl31.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <jni.h>
#include <sched.h>
#include <sys/system_properties.h>
#include <time.h>
#include <vector>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

#define TAG "ThrottlerProbe"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

namespace {

uint64_t now_ns() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

struct PropResult {
    char value[PROP_VALUE_MAX];
};

void prop_cb(void *cookie, const char *name, const char *value, uint32_t serial) {
    (void)name;
    (void)serial;
    auto *res = static_cast<PropResult *>(cookie);
    if (res && value) {
        strncpy(res->value, value, PROP_VALUE_MAX - 1);
        res->value[PROP_VALUE_MAX - 1] = '\0';
    }
}

void log_sysprops_and_affinity() {
    char model_get[PROP_VALUE_MAX] = { 0 };
    char mfg_get[PROP_VALUE_MAX] = { 0 };
    __system_property_get("ro.product.model", model_get);
    __system_property_get("ro.product.manufacturer", mfg_get);
    LOGI("PROBE_SYSPROP_GET: model=%s manufacturer=%s", model_get, mfg_get);

    PropResult model_cb {};
    PropResult mfg_cb {};
    const prop_info *pi_m = __system_property_find("ro.product.model");
    if (pi_m) {
        __system_property_read_callback(pi_m, prop_cb, &model_cb);
    }
    const prop_info *pi_f = __system_property_find("ro.product.manufacturer");
    if (pi_f) {
        __system_property_read_callback(pi_f, prop_cb, &mfg_cb);
    }
    LOGI("PROBE_SYSPROP_CB: model=%s manufacturer=%s", model_cb.value, mfg_cb.value);

    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        uint64_t mask = 0;
        for (int i = 0; i < 16; ++i) {
            if (CPU_ISSET(i, &set)) {
                mask |= (1ULL << i);
            }
        }
        LOGI("PROBE_AFFINITY: mask=0x%llx", static_cast<unsigned long long>(mask));
    }
}

using GlGetStringFn = const GLubyte *(*)(GLenum);
using GlTexImage2DFn = void (*)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);

void inspect_texture(const char *label, GLuint tex) {
    glBindTexture(GL_TEXTURE_2D, tex);
    GLint w = 0, h = 0, fmt = 0, r = 0, g = 0, b = 0, a = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &fmt);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_RED_SIZE, &r);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_GREEN_SIZE, &g);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_BLUE_SIZE, &b);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_ALPHA_SIZE, &a);
    GLenum err = glGetError();
    LOGI("%s: %dx%d internal=0x%x rgba_bits=%d,%d,%d,%d glErr=0x%x", label, w, h, fmt, r, g, b, a, err);
}

struct EglState {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLContext ctx = EGL_NO_CONTEXT;
    bool ready = false;
};

thread_local EglState t_egl;

bool ensure_egl(ANativeWindow *win) {
    if (t_egl.ready) {
        return true;
    }
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, nullptr, nullptr)) {
        return false;
    }
    const EGLint cfg_attrs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = nullptr;
    EGLint num_cfg = 0;
    if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &num_cfg) || num_cfg < 1) {
        return false;
    }
    EGLSurface surf = eglCreateWindowSurface(dpy, cfg, win, nullptr);
    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (surf == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT) {
        return false;
    }
    if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
        return false;
    }
    t_egl = { dpy, surf, ctx, true };
    return true;
}

} // namespace

extern "C" JNIEXPORT void JNICALL
Java_com_throttler_probe_ProbeActivity_nativeRunGlesProbe(JNIEnv *env, jclass, jobject jsurface, jint pbo_bug_mode) {
    log_sysprops_and_affinity();

    ANativeWindow *win = ANativeWindow_fromSurface(env, jsurface);
    if (!win) {
        LOGI("PROBE_ERROR: ANativeWindow_fromSurface null");
        return;
    }
    if (!ensure_egl(win)) {
        LOGI("PROBE_ERROR: ensure_egl failed");
        ANativeWindow_release(win);
        return;
    }

    int nw = ANativeWindow_getWidth(win);
    int nh = ANativeWindow_getHeight(win);
    EGLint ew = 0, eh = 0;
    eglQuerySurface(t_egl.dpy, t_egl.surf, EGL_WIDTH, &ew);
    eglQuerySurface(t_egl.dpy, t_egl.surf, EGL_HEIGHT, &eh);
    LOGI("PROBE_DIMS: nw=%dx%d egl=%dx%d", nw, nh, ew, eh);

    const char *v = reinterpret_cast<const char *>(glGetString(GL_VENDOR));
    const char *r = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
    const char *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
    const char *ext = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
    LOGI("PROBE_GLES_DIRECT: VENDOR=%s RENDERER=%s VERSION=%s EXT_PREFIX=%.40s",
         v ? v : "", r ? r : "", ver ? ver : "", ext ? ext : "");

    auto gpa_get_str = reinterpret_cast<GlGetStringFn>(eglGetProcAddress("glGetString"));
    if (gpa_get_str) {
        const char *vr = reinterpret_cast<const char *>(gpa_get_str(GL_RENDERER));
        const char *vv = reinterpret_cast<const char *>(gpa_get_str(GL_VENDOR));
        LOGI("PROBE_GLES_GPA: VENDOR=%s RENDERER=%s", vv ? vv : "", vr ? vr : "");
    }

    // clear any prior GL error
    while (glGetError() != GL_NO_ERROR) {}

    std::vector<uint8_t> rgba(256 * 256 * 4, 0xAB);
    std::vector<uint8_t> rgb(256 * 256 * 3, 0xCD);

    GLuint tex[3] = { 0, 0, 0 };
    glGenTextures(3, tex);

    glBindTexture(GL_TEXTURE_2D, tex[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    inspect_texture("PROBE_TEX_RGBA", tex[0]);

    glBindTexture(GL_TEXTURE_2D, tex[1]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 256, 256, 0, GL_RGB, GL_UNSIGNED_BYTE, rgb.data());
    inspect_texture("PROBE_TEX_RGB", tex[1]);

    auto gpa_tex = reinterpret_cast<GlTexImage2DFn>(eglGetProcAddress("glTexImage2D"));
    if (gpa_tex) {
        glBindTexture(GL_TEXTURE_2D, tex[2]);
        gpa_tex(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        inspect_texture("PROBE_TEX_GPA", tex[2]);
    }

    // PBO test
    GLuint pbo = 0;
    glGenBuffers(1, &pbo);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
    glBufferData(GL_PIXEL_UNPACK_BUFFER, static_cast<GLsizeiptr>(rgba.size() + 64), nullptr, GL_STATIC_DRAW);
    GLuint pbo_tex = 0;
    glGenTextures(1, &pbo_tex);
    glBindTexture(GL_TEXTURE_2D, pbo_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    inspect_texture("PROBE_TEX_PBO_NULL", pbo_tex);
    if (pbo_bug_mode) {
        LOGI("PROBE_TEX_PBO_NONNULL_START: calling glTexImage2D with PBO offset 64");
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, reinterpret_cast<const void *>(64));
        inspect_texture("PROBE_TEX_PBO_NONNULL", pbo_tex);
    }
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glDeleteBuffers(1, &pbo);
    glDeleteTextures(1, &pbo_tex);
    glDeleteTextures(3, tex);

    // probe Vulkan physical device properties too if Vulkan is available
    VkApplicationInfo app_info { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app_info.pApplicationName = "ThrottlerProbe";
    app_info.apiVersion = VK_API_VERSION_1_1;
    const char *exts[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME };
    VkInstanceCreateInfo ici { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app_info;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = exts;

    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS) {
        uint32_t dev_count = 0;
        vkEnumeratePhysicalDevices(inst, &dev_count, nullptr);
        if (dev_count > 0) {
            std::vector<VkPhysicalDevice> devs(dev_count);
            vkEnumeratePhysicalDevices(inst, &dev_count, devs.data());
            VkPhysicalDeviceProperties props {};
            vkGetPhysicalDeviceProperties(devs[0], &props);
            LOGI("PROBE_VK_PROPS_DIRECT: deviceName=%s vendorID=0x%x", props.deviceName, props.vendorID);

            VkPhysicalDeviceProperties2 props2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
            vkGetPhysicalDeviceProperties2(devs[0], &props2);
            LOGI("PROBE_VK_PROPS2_DIRECT: deviceName=%s vendorID=0x%x",
                 props2.properties.deviceName, props2.properties.vendorID);

            auto pfn_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
                vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceProperties"));
            if (pfn_props) {
                VkPhysicalDeviceProperties p_ipa {};
                pfn_props(devs[0], &p_ipa);
                LOGI("PROBE_VK_PROPS_IPA: deviceName=%s vendorID=0x%x", p_ipa.deviceName, p_ipa.vendorID);
            }
            auto pfn_props2_khr = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2KHR>(
                vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceProperties2KHR"));
            if (pfn_props2_khr) {
                VkPhysicalDeviceProperties2KHR p2_khr { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2_KHR };
                pfn_props2_khr(devs[0], &p2_khr);
                LOGI("PROBE_VK_PROPS2KHR_IPA: deviceName=%s vendorID=0x%x",
                     p2_khr.properties.deviceName, p2_khr.properties.vendorID);
            }
        }
        vkDestroyInstance(inst, nullptr);
    } else {
        LOGI("PROBE_VK_PROPS: vkCreateInstance failed");
    }

    ANativeWindow_release(win);
}

extern "C" JNIEXPORT void JNICALL
Java_com_throttler_probe_ProbeActivity_nativeRunVulkanProbe(JNIEnv *env, jclass, jobject jsurface) {
    log_sysprops_and_affinity();

    ANativeWindow *win = ANativeWindow_fromSurface(env, jsurface);
    if (!win) {
        LOGI("PROBE_VK_ERROR: ANativeWindow_fromSurface null");
        return;
    }

    VkApplicationInfo app_info { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app_info.pApplicationName = "ThrottlerProbeVk";
    app_info.apiVersion = VK_API_VERSION_1_1;
    const char *inst_exts[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME };
    VkInstanceCreateInfo ici { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app_info;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = inst_exts;

    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) {
        LOGI("PROBE_VK_ERROR: vkCreateInstance failed");
        ANativeWindow_release(win);
        return;
    }

    VkAndroidSurfaceCreateInfoKHR sci { VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR };
    sci.window = win;
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    if (vkCreateAndroidSurfaceKHR(inst, &sci, nullptr, &surf) != VK_SUCCESS) {
        LOGI("PROBE_VK_ERROR: vkCreateAndroidSurfaceKHR failed");
        vkDestroyInstance(inst, nullptr);
        ANativeWindow_release(win);
        return;
    }

    uint32_t dev_count = 0;
    vkEnumeratePhysicalDevices(inst, &dev_count, nullptr);
    if (dev_count == 0) {
        LOGI("PROBE_VK_ERROR: no physical devices");
        vkDestroySurfaceKHR(inst, surf, nullptr);
        vkDestroyInstance(inst, nullptr);
        ANativeWindow_release(win);
        return;
    }
    std::vector<VkPhysicalDevice> devs(dev_count);
    vkEnumeratePhysicalDevices(inst, &dev_count, devs.data());
    VkPhysicalDevice pd = devs[0];

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    const char *dev_exts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dev_exts;

    VkDevice dev = VK_NULL_HANDLE;
    if (vkCreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS) {
        LOGI("PROBE_VK_ERROR: vkCreateDevice failed");
        vkDestroySurfaceKHR(inst, surf, nullptr);
        vkDestroyInstance(inst, nullptr);
        ANativeWindow_release(win);
        return;
    }

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    VkSurfaceCapabilitiesKHR caps {};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps);
    uint32_t fmt_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &fmt_count, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(fmt_count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &fmt_count, fmts.data());

    VkExtent2D ext = caps.currentExtent;
    if (ext.width == UINT32_MAX || ext.width == 0) {
        ext.width = 256;
        ext.height = 256;
    }

    VkSwapchainCreateInfoKHR swci { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    swci.surface = surf;
    swci.minImageCount = caps.minImageCount < 2 ? 2 : caps.minImageCount;
    swci.imageFormat = fmts[0].format;
    swci.imageColorSpace = fmts[0].colorSpace;
    swci.imageExtent = ext;
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    swci.preTransform = caps.currentTransform;
    swci.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    swci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    swci.clipped = VK_TRUE;

    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    if (vkCreateSwapchainKHR(dev, &swci, nullptr, &swapchain) != VK_SUCCESS) {
        LOGI("PROBE_VK_ERROR: vkCreateSwapchainKHR failed");
        vkDestroyDevice(dev, nullptr);
        vkDestroySurfaceKHR(inst, surf, nullptr);
        vkDestroyInstance(inst, nullptr);
        ANativeWindow_release(win);
        return;
    }

    auto pfn_present = reinterpret_cast<PFN_vkQueuePresentKHR>(vkGetDeviceProcAddr(dev, "vkQueuePresentKHR"));
    VkSemaphoreCreateInfo sem_ci { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkFenceCreateInfo fence_ci { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkSemaphore sem = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    vkCreateSemaphore(dev, &sem_ci, nullptr, &sem);
    vkCreateFence(dev, &fence_ci, nullptr, &fence);

    uint64_t t0 = 0;
    const int total_frames = 40;
    int presented = 0;
    for (int i = 0; i < total_frames; ++i) {
        uint32_t img_idx = 0;
        vkResetFences(dev, 1, &fence);
        VkResult acq = vkAcquireNextImageKHR(dev, swapchain, UINT64_MAX, sem, fence, &img_idx);
        if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
            LOGI("PROBE_VK_ERROR: acquire=%d", acq);
            break;
        }
        vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX);
        if (i == 5) {
            t0 = now_ns();
        }
        VkPresentInfoKHR pi { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &sem;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swapchain;
        pi.pImageIndices = &img_idx;
        if (pfn_present) {
            pfn_present(queue, &pi);
        } else {
            vkQueuePresentKHR(queue, &pi);
        }
        if (i >= 5) {
            ++presented;
        }
    }
    uint64_t t1 = now_ns();
    double elapsed_ms = static_cast<double>(t1 - t0) / 1e6;
    double fps = elapsed_ms > 0.0 ? (static_cast<double>(presented) * 1000.0 / elapsed_ms) : 0.0;
    LOGI("PROBE_VK_PRESENT: measured_frames=%d elapsed_ms=%.1f fps=%.2f", presented, elapsed_ms, fps);

    vkDeviceWaitIdle(dev);
    vkDestroyFence(dev, fence, nullptr);
    vkDestroySemaphore(dev, sem, nullptr);
    vkDestroySwapchainKHR(dev, swapchain, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroySurfaceKHR(inst, surf, nullptr);
    vkDestroyInstance(inst, nullptr);
    ANativeWindow_release(win);
}

static void render_step_impl(JNIEnv *env, jobject jsurface, jboolean first_frame) {
    ANativeWindow *win = ANativeWindow_fromSurface(env, jsurface);
    if (!win) {
        return;
    }
    if (!ensure_egl(win)) {
        ANativeWindow_release(win);
        return;
    }
    if (first_frame) {
        glClearColor(0.15f, 0.35f, 0.65f, 1.0f);
    } else {
        glClearColor(0.10f, 0.45f, 0.30f, 1.0f);
    }
    glClear(GL_COLOR_BUFFER_BIT);
    eglSwapBuffers(t_egl.dpy, t_egl.surf);
    ANativeWindow_release(win);
}

extern "C" JNIEXPORT void JNICALL
Java_com_throttler_probe_ProbeActivity_nativeRenderLoopStep(JNIEnv *env, jclass, jobject jsurface, jboolean first_frame) {
    render_step_impl(env, jsurface, first_frame);
}

extern "C" JNIEXPORT void JNICALL
Java_com_throttler_probe_ProbeSubActivity_nativeRenderLoopStep(JNIEnv *env, jclass, jobject jsurface, jboolean first_frame) {
    render_step_impl(env, jsurface, first_frame);
}
