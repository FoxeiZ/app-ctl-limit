#include "app_manager.hpp"
#include "affinity_controller.hpp"
#include "fps_limiter_controller.hpp"
#include "fps_overlay_controller.hpp"
#include "gpu_spoof_controller.hpp"
#include "graphics_hooks.hpp"
#include "resolution_controller.hpp"
#include "texture_controller.hpp"
#include <shadowhook.h>

#include <android/log.h>
#include <cstring>
#include <string>
#include <unistd.h>

#define TAG "ZygiskThrottlerApp"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

AppManager &AppManager::instance() {
    static AppManager mgr;
    return mgr;
}

AppManager::AppManager() {
    subsystems_.push_back(std::make_unique<AffinityController>());
}

void AppManager::set_context(zygisk::Api *api, JNIEnv *env) {
    api_ = api;
    env_ = env;
    if (env) {
        JavaVM *jvm = nullptr;
        if (env->GetJavaVM(&jvm) == JNI_OK && jvm) {
            FpsOverlayController::instance().set_jvm(jvm);
            ResolutionController::instance().set_jvm(jvm);
        }
    }
}

static bool read_all(int fd, void *buf, size_t len) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    size_t total = 0;
    while (total < len) {
        ssize_t n = read(fd, p + total, len - total);
        if (n <= 0)
            return false;
        total += n;
    }
    return true;
}

static bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t total = 0;
    while (total < len) {
        ssize_t n = write(fd, p + total, len - total);
        if (n <= 0)
            return false;
        total += n;
    }
    return true;
}

bool AppManager::query_companion_config(const char *process_name) {
    int fd = api_->connectCompanion();
    if (fd < 0) {
        LOGE("failed to connect to zygisk companion");
        return false;
    }

    IpcHeader hdr { IPC_MAGIC, IPC_VERSION, CMD_CHECK_APP, sizeof(IpcCheckAppReq) };
    IpcCheckAppReq req { };
    strlcpy(req.package_name, process_name, sizeof(req.package_name));

    if (!write_all(fd, &hdr, sizeof(hdr)) || !write_all(fd, &req, sizeof(req))) {
        close(fd);
        return false;
    }

    IpcHeader resp_hdr { };
    IpcCheckAppResp resp { };
    if (!read_all(fd, &resp_hdr, sizeof(resp_hdr)) || !read_all(fd, &resp, sizeof(resp))) {
        close(fd);
        return false;
    }
    close(fd);

    if (resp_hdr.magic != IPC_MAGIC || resp.should_throttle == 0) {
        return false;
    }

    active_config_.package_name = process_name;
    active_config_.fps_limit.enabled = (resp.fps_enabled != 0);
    active_config_.fps_limit.target_fps = resp.target_fps;

    active_config_.affinity.enabled = (resp.affinity_enabled != 0);
    active_config_.affinity.mask = resp.affinity_mask;
    strlcpy(active_config_.affinity.cores_str, resp.affinity_cores, sizeof(active_config_.affinity.cores_str));

    active_config_.cpu_quota.enabled = (resp.cgroup_enabled != 0);
    active_config_.cpu_quota.period_us = resp.period_us;
    active_config_.cpu_quota.quota_us = resp.quota_us;

    active_config_.overlay.enabled = (resp.overlay_enabled != 0);
    active_config_.overlay.alignment = static_cast<OverlayAlignment>(resp.overlay_alignment);
    active_config_.overlay.font_size = static_cast<OverlayFontSize>(resp.overlay_font_size);
    active_config_.overlay.text_color = static_cast<OverlayColor>(resp.overlay_text_color);
    active_config_.overlay.bg_color = static_cast<OverlayColor>(resp.overlay_bg_color);
    active_config_.overlay.border_color = static_cast<OverlayColor>(resp.overlay_border_color);
    active_config_.overlay.shadow_color = static_cast<OverlayColor>(resp.overlay_shadow_color);
    active_config_.overlay.bg_opacity = resp.overlay_bg_opacity;
    active_config_.overlay.border_opacity = resp.overlay_border_opacity;
    active_config_.overlay.shadow_opacity = resp.overlay_shadow_opacity;
    active_config_.overlay.update_interval_ms = resp.overlay_update_interval_ms;
    active_config_.overlay.offset_x = resp.overlay_offset_x;
    active_config_.overlay.offset_y = resp.overlay_offset_y;
    strlcpy(active_config_.overlay.custom_template, resp.overlay_template, sizeof(active_config_.overlay.custom_template));

    active_config_.gpu_spoof.enabled = (resp.gpu_spoof_enabled != 0);
    strlcpy(active_config_.gpu_spoof.vendor, resp.gpu_vendor, sizeof(active_config_.gpu_spoof.vendor));
    strlcpy(active_config_.gpu_spoof.renderer, resp.gpu_renderer, sizeof(active_config_.gpu_spoof.renderer));
    strlcpy(active_config_.gpu_spoof.version, resp.gpu_version, sizeof(active_config_.gpu_spoof.version));
    strlcpy(active_config_.gpu_spoof.extensions, resp.gpu_extensions, sizeof(active_config_.gpu_spoof.extensions));
    strlcpy(active_config_.gpu_spoof.device_model, resp.device_model, sizeof(active_config_.gpu_spoof.device_model));
    strlcpy(active_config_.gpu_spoof.device_manufacturer, resp.device_manufacturer, sizeof(active_config_.gpu_spoof.device_manufacturer));

    active_config_.resolution.enabled = (resp.resolution_enabled != 0);
    active_config_.resolution.scale = resp.resolution_scale;
    active_config_.resolution.fixed_width = resp.resolution_fixed_width;
    active_config_.resolution.fixed_height = resp.resolution_fixed_height;
    active_config_.resolution.mode = static_cast<ResolutionMode>(resp.resolution_mode);

    active_config_.texture.enabled = (resp.texture_enabled != 0);
    active_config_.texture.downscale_factor = resp.texture_downscale_factor;
    active_config_.texture.max_dimension = resp.texture_max_dimension;
    active_config_.texture.force_16bit = (resp.texture_force_16bit != 0);

    return true;
}

bool AppManager::notify_companion_pid(int pid) {
    int fd = api_->connectCompanion();
    if (fd < 0) {
        LOGE("failed to connect to zygisk companion in post_specialize");
        return false;
    }

    IpcHeader hdr { IPC_MAGIC, IPC_VERSION, CMD_APPLY_ROOT, sizeof(IpcApplyRootReq) };
    IpcApplyRootReq req { };
    req.pid = pid;
    strlcpy(req.package_name, active_config_.package_name.c_str(), sizeof(req.package_name));
    req.cgroup_enabled = active_config_.cpu_quota.enabled ? 1 : 0;
    req.period_us = active_config_.cpu_quota.period_us;
    req.quota_us = active_config_.cpu_quota.quota_us;
    req.cpuset_enabled = active_config_.affinity.enabled ? 1 : 0;
    strlcpy(req.cpuset_cores, active_config_.affinity.cores_str, sizeof(req.cpuset_cores));

    if (!write_all(fd, &hdr, sizeof(hdr)) || !write_all(fd, &req, sizeof(req))) {
        close(fd);
        return false;
    }

    IpcHeader resp_hdr { };
    IpcApplyRootResp resp { };
    if (read_all(fd, &resp_hdr, sizeof(resp_hdr)) && read_all(fd, &resp, sizeof(resp))) {
        LOGI("companion root constraints applied: success=%u", resp.success);
    }
    close(fd);
    return true;
}

bool AppManager::on_pre_specialize(const char *process_name) {
    if (!process_name || strlen(process_name) == 0) {
        api_->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
        return false;
    }

    should_throttle_ = query_companion_config(process_name);
    if (!should_throttle_) {
        // unload module for unthrottled processes
        LOGD("process %s not configured for throttling, unloading", process_name);
        api_->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
        return false;
    }

    LOGI("throttling enabled for target process: %s", process_name);

    for (auto &sub : subsystems_) {
        sub->init(active_config_);
    }
    FpsLimiterController::instance().init(active_config_);
    FpsOverlayController::instance().init(active_config_);
    GpuSpoofController::instance().init(active_config_);
    ResolutionController::instance().init(active_config_);
    TextureController::instance().init(active_config_);

    // notify root companion while still in pre_specialize where connectCompanion is allowed
    int pid = getpid();
    notify_companion_pid(pid);

    return true;
}

void AppManager::on_post_specialize() {
    if (!should_throttle_)
        return;

    int pid = getpid();
    LOGI("running post_specialize for pid %d (%s)", pid, active_config_.package_name.c_str());

    shadowhook_init(SHADOWHOOK_MODE_UNIQUE, true);

    for (auto &sub : subsystems_) {
        sub->post_specialize();
    }
    FpsLimiterController::instance().post_specialize();
    FpsOverlayController::instance().post_specialize();
    GpuSpoofController::instance().post_specialize();
    ResolutionController::instance().post_specialize();
    TextureController::instance().post_specialize();

    if (active_config_.fps_limit.enabled || active_config_.overlay.enabled || active_config_.resolution.enabled) {
        install_graphics_hooks();
    }
}

} // namespace throttler
