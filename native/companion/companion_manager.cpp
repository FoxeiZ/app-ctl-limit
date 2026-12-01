#include "companion_manager.hpp"
#include "helper_staging.hpp"
#include "../ipc_io.hpp"

#include <android/log.h>
#include <climits>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define TAG "ZygiskThrottlerCompanion"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

static bool is_safe_package_name(const char *pkg) {
    if (!pkg || pkg[0] == '\0')
        return false;
    if (strstr(pkg, "..") != nullptr)
        return false;
    for (const char *p = pkg; *p != '\0'; ++p) {
        unsigned char c = static_cast<unsigned char>(*p);
        if (c == '/' || c == '\\' || c < 0x20 || c == 0x7F)
            return false;
    }
    return true;
}

namespace {

// zygisk-injected processes can be 32- or 64-bit; pick the matching helper
bool target_is_64bit(int32_t pid) {
    if (pid <= 0)
        return true;
    char path[64];
    char exe[PATH_MAX];
    snprintf(path, sizeof(path), "/proc/%d/exe", pid);
    const ssize_t n = readlink(path, exe, sizeof(exe) - 1);
    if (n <= 0)
        return true;
    exe[n] = '\0';
    return strstr(exe, "64") != nullptr;
}

// stage helper into code_cache so persistent and temporary root share one path
bool ensure_shadowhook_helper(const char *package_name, int32_t uid, int32_t pid) {
    const bool is_64bit = target_is_64bit(pid);
    return ensure_shadowhook_helper_with_roots("/data/adb/modules",
                                              "/data/user",
                                              "/data/data",
                                              package_name,
                                              uid,
                                              is_64bit);
}

} // namespace

CompanionManager &CompanionManager::instance() {
    static CompanionManager mgr;
    return mgr;
}

CompanionManager::CompanionManager() {
    subsystems_.push_back(std::make_unique<CgroupSubsystem>());
    subsystems_.push_back(std::make_unique<CpusetSubsystem>());
}

bool CompanionManager::init() {
    std::call_once(init_flag_, [this]() {
        LOGI("initializing root companion manager");
        ConfigManager::instance().load_from_file();

        for (auto &sub : subsystems_) {
            sub->init();
        }
    });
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
    if (!is_safe_package_name(req.package_name)) {
        LOGW("rejected invalid package name in CMD_CHECK_APP");
        return;
    }
    LOGD("check app request for package: %s (pid=%d)", req.package_name, req.pid);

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

        // apply authoritative root cgroup/cpuset rules in the same round-trip
        if (resp.should_throttle != 0 && req.pid > 0) {
            for (auto &sub : subsystems_) {
                if (!sub->apply_to_process(req.pid, cfg)) {
                    LOGW("subsystem %s failed for pid %d (%s)", sub->name(), req.pid, req.package_name);
                }
            }
        }

        // graphics features need ShadowHook's helper before the app hooks in
        const bool needs_shadowhook = cfg.fps_limit.enabled || cfg.overlay.enabled ||
                                      cfg.gpu_spoof.enabled || cfg.resolution.enabled ||
                                      cfg.texture.enabled;
        if (needs_shadowhook)
            ensure_shadowhook_helper(req.package_name, req.uid, req.pid);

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
    IpcApplyRootResp resp { };
    if (!is_safe_package_name(req.package_name) || req.pid <= 0) {
        LOGW("rejected invalid CMD_APPLY_ROOT request (pid=%d)", req.pid);
        resp.success = 0;
        strlcpy(resp.error_msg, "invalid package name or pid", sizeof(resp.error_msg));
        IpcHeader resp_hdr { IPC_MAGIC, IPC_VERSION, CMD_APPLY_ROOT, sizeof(resp) };
        write_exact(fd, &resp_hdr, sizeof(resp_hdr));
        write_exact(fd, &resp, sizeof(resp));
        return;
    }

    // use authoritative config from disk instead of trusting client-supplied quota/cpuset values
    ConfigManager::instance().load_from_file();
    auto app_cfg_opt = ConfigManager::instance().find_app_config(req.package_name);
    if (!app_cfg_opt.has_value()) {
        LOGW("CMD_APPLY_ROOT for unconfigured package: %s", req.package_name);
        resp.success = 0;
        strlcpy(resp.error_msg, "package not configured", sizeof(resp.error_msg));
        IpcHeader resp_hdr { IPC_MAGIC, IPC_VERSION, CMD_APPLY_ROOT, sizeof(resp) };
        write_exact(fd, &resp_hdr, sizeof(resp_hdr));
        write_exact(fd, &resp, sizeof(resp));
        return;
    }

    const AppConfig &cfg = app_cfg_opt.value();
    LOGI("applying root constraints to pid %d (%s)", req.pid, req.package_name);

    bool all_ok = true;
    for (auto &sub : subsystems_) {
        if (!sub->apply_to_process(req.pid, cfg)) {
            LOGW("subsystem %s failed for pid %d", sub->name(), req.pid);
            all_ok = false;
        }
    }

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
