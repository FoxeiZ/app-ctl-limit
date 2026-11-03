#include "companion_manager.hpp"

#include <android/log.h>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

#define TAG "ZygiskThrottlerCompanion"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

CompanionManager &CompanionManager::instance() {
    static CompanionManager mgr;
    return mgr;
}

CompanionManager::CompanionManager() {
    subsystems_.push_back(std::make_unique<CgroupSubsystem>());
    subsystems_.push_back(std::make_unique<CpusetSubsystem>());
}

bool CompanionManager::init() {
    if (initialized_)
        return true;

    LOGI("initializing root companion manager");
    ConfigManager::instance().load_from_file();

    for (auto &sub : subsystems_) {
        sub->init();
    }

    initialized_ = true;
    return true;
}

static bool read_exact(int fd, void *buf, size_t len) {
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

static bool write_exact(int fd, const void *buf, size_t len) {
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

void CompanionManager::handle_check_app(int fd, const IpcHeader &hdr) {
    if (hdr.payload_size != sizeof(IpcCheckAppReq)) {
        LOGE("invalid payload size for CMD_CHECK_APP: %u", hdr.payload_size);
        return;
    }

    IpcCheckAppReq req { };
    if (!read_exact(fd, &req, sizeof(req))) {
        LOGE("failed to read IpcCheckAppReq");
        return;
    }

    req.package_name[sizeof(req.package_name) - 1] = '\0';
    LOGD("check app request for package: %s", req.package_name);

    // check config on disk
    ConfigManager::instance().load_from_file();

    auto app_cfg_opt = ConfigManager::instance().find_app_config(req.package_name);

    IpcCheckAppResp resp { };
    if (app_cfg_opt.has_value()) {
        const auto &cfg = app_cfg_opt.value();
        resp.should_throttle = (cfg.fps_limit.enabled || cfg.affinity.enabled || cfg.cpu_quota.enabled ||
                                cfg.overlay.enabled || cfg.gpu_spoof.enabled || cfg.resolution.enabled ||
                                cfg.texture.enabled) ? 1 : 0;
        resp.fps_enabled = cfg.fps_limit.enabled ? 1 : 0;
        resp.target_fps = cfg.fps_limit.target_fps;

        resp.affinity_enabled = cfg.affinity.enabled ? 1 : 0;
        resp.affinity_mask = cfg.affinity.mask;
        strlcpy(resp.affinity_cores, cfg.affinity.cores_str, sizeof(resp.affinity_cores));

        resp.cgroup_enabled = cfg.cpu_quota.enabled ? 1 : 0;
        resp.period_us = cfg.cpu_quota.period_us;
        resp.quota_us = cfg.cpu_quota.quota_us;

        resp.overlay_enabled = cfg.overlay.enabled ? 1 : 0;
        resp.overlay_alignment = static_cast<uint8_t>(cfg.overlay.alignment);
        resp.overlay_font_size = static_cast<uint8_t>(cfg.overlay.font_size);
        resp.overlay_text_color = static_cast<uint8_t>(cfg.overlay.text_color);
        resp.overlay_bg_color = static_cast<uint8_t>(cfg.overlay.bg_color);
        resp.overlay_border_color = static_cast<uint8_t>(cfg.overlay.border_color);
        resp.overlay_shadow_color = static_cast<uint8_t>(cfg.overlay.shadow_color);
        resp.overlay_bg_opacity = cfg.overlay.bg_opacity;
        resp.overlay_border_opacity = cfg.overlay.border_opacity;
        resp.overlay_shadow_opacity = cfg.overlay.shadow_opacity;
        resp.overlay_update_interval_ms = cfg.overlay.update_interval_ms;
        resp.overlay_offset_x = cfg.overlay.offset_x;
        resp.overlay_offset_y = cfg.overlay.offset_y;
        strlcpy(resp.overlay_template, cfg.overlay.custom_template, sizeof(resp.overlay_template));

        resp.gpu_spoof_enabled = cfg.gpu_spoof.enabled ? 1 : 0;
        strlcpy(resp.gpu_vendor, cfg.gpu_spoof.vendor, sizeof(resp.gpu_vendor));
        strlcpy(resp.gpu_renderer, cfg.gpu_spoof.renderer, sizeof(resp.gpu_renderer));
        strlcpy(resp.gpu_version, cfg.gpu_spoof.version, sizeof(resp.gpu_version));
        strlcpy(resp.gpu_extensions, cfg.gpu_spoof.extensions, sizeof(resp.gpu_extensions));
        strlcpy(resp.device_model, cfg.gpu_spoof.device_model, sizeof(resp.device_model));
        strlcpy(resp.device_manufacturer, cfg.gpu_spoof.device_manufacturer, sizeof(resp.device_manufacturer));

        resp.resolution_enabled = cfg.resolution.enabled ? 1 : 0;
        resp.resolution_scale = cfg.resolution.scale;
        resp.resolution_fixed_width = cfg.resolution.fixed_width;
        resp.resolution_fixed_height = cfg.resolution.fixed_height;
        resp.resolution_mode = static_cast<uint8_t>(cfg.resolution.mode);

        resp.texture_enabled = cfg.texture.enabled ? 1 : 0;
        resp.texture_downscale_factor = cfg.texture.downscale_factor;
        resp.texture_max_dimension = cfg.texture.max_dimension;
        resp.texture_force_16bit = cfg.texture.force_16bit ? 1 : 0;

        LOGI("matched target app %s: fps=%u, cores=%s, quota=%u, overlay=%d, gpu_spoof=%d, res_scale=%.2f, tex_ds=%u",
             req.package_name, resp.target_fps, resp.affinity_cores, resp.quota_us, resp.overlay_enabled,
             resp.gpu_spoof_enabled, resp.resolution_scale, resp.texture_downscale_factor);
    } else {
        resp.should_throttle = 0;
        LOGD("package %s not in throttler config", req.package_name);
    }

    IpcHeader resp_hdr { IPC_MAGIC, IPC_VERSION, CMD_CHECK_APP, sizeof(resp) };
    write_exact(fd, &resp_hdr, sizeof(resp_hdr));
    write_exact(fd, &resp, sizeof(resp));
}

void CompanionManager::handle_apply_root(int fd, const IpcHeader &hdr) {
    if (hdr.payload_size != sizeof(IpcApplyRootReq)) {
        LOGE("invalid payload size for CMD_APPLY_ROOT: %u", hdr.payload_size);
        return;
    }

    IpcApplyRootReq req { };
    if (!read_exact(fd, &req, sizeof(req))) {
        LOGE("failed to read IpcApplyRootReq");
        return;
    }

    req.package_name[sizeof(req.package_name) - 1] = '\0';
    LOGI("applying root constraints to pid %d (%s)", req.pid, req.package_name);

    AppConfig cfg { };
    cfg.package_name = req.package_name;
    cfg.cpu_quota.enabled = (req.cgroup_enabled != 0);
    cfg.cpu_quota.period_us = req.period_us;
    cfg.cpu_quota.quota_us = req.quota_us;
    cfg.affinity.enabled = (req.cpuset_enabled != 0);
    strlcpy(cfg.affinity.cores_str, req.cpuset_cores, sizeof(cfg.affinity.cores_str));

    bool all_ok = true;
    for (auto &sub : subsystems_) {
        if (!sub->apply_to_process(req.pid, cfg)) {
            LOGW("subsystem %s failed for pid %d", sub->name(), req.pid);
            all_ok = false;
        }
    }

    IpcApplyRootResp resp { };
    resp.success = all_ok ? 1 : 0;
    if (!all_ok) {
        strlcpy(resp.error_msg, "partial or total root subsystem failure", sizeof(resp.error_msg));
    }

    IpcHeader resp_hdr { IPC_MAGIC, IPC_VERSION, CMD_APPLY_ROOT, sizeof(resp) };
    write_exact(fd, &resp_hdr, sizeof(resp_hdr));
    write_exact(fd, &resp, sizeof(resp));
}

void CompanionManager::handle_connection(int fd) {
    init();

    IpcHeader hdr { };
    if (!read_exact(fd, &hdr, sizeof(hdr))) {
        return;
    }

    if (hdr.magic != IPC_MAGIC || hdr.version != IPC_VERSION) {
        LOGE("invalid IPC header magic (0x%08X) or version (%u)", hdr.magic, hdr.version);
        return;
    }

    switch (hdr.command) {
    case CMD_CHECK_APP:
        handle_check_app(fd, hdr);
        break;
    case CMD_APPLY_ROOT:
        handle_apply_root(fd, hdr);
        break;
    default:
        LOGW("unknown IPC command: %u", hdr.command);
        break;
    }
}

} // namespace throttler
