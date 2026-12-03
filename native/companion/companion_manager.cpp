#include "companion_manager.hpp"
#include "helper_staging.hpp"
#include "../ipc_io.hpp"

#include <algorithm>
#include <android/log.h>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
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

bool read_proc_leaf(int32_t pid, const char *leaf, char *buf, size_t buf_size, bool *out_exited) {
    if (out_exited)
        *out_exited = false;
    if (pid <= 0 || !leaf || !buf || buf_size < 2)
        return false;

    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/%s", pid, leaf);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (out_exited && (errno == ENOENT || errno == ESRCH))
            *out_exited = true;
        return false;
    }

    size_t total = 0;
    while (total + 1 < buf_size) {
        const ssize_t n = read(fd, buf + total, buf_size - 1 - total);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        total += static_cast<size_t>(n);
    }
    close(fd);
    while (total > 0 && (buf[total - 1] == '\n' || buf[total - 1] == '\r' || buf[total - 1] == ' '))
        --total;
    buf[total] = '\0';
    return true;
}

bool is_pid_alive(int32_t pid) {
    if (pid <= 0)
        return false;
    return kill(pid, 0) == 0 || errno == EPERM;
}

bool is_cpuset_attached(int32_t pid, const std::string &pkg, bool *out_exited) {
    char buf[256];
    if (!read_proc_leaf(pid, "cpuset", buf, sizeof(buf), out_exited))
        return false;
    return is_cpuset_content_attached(buf, pkg);
}

bool is_cpu_cgroup_attached(int32_t pid, const std::string &pkg, bool *out_exited) {
    char buf[1024];
    if (!read_proc_leaf(pid, "cgroup", buf, sizeof(buf), out_exited))
        return false;
    return is_cpu_cgroup_content_attached(buf, pkg);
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

CompanionManager::~CompanionManager() {
    {
        std::lock_guard<std::mutex> lock(reconciler_mutex_);
        stop_reconciler_ = true;
    }
    reconciler_cv_.notify_all();
    if (reconciler_thread_.joinable()) {
        reconciler_thread_.join();
    }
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

    auto app_cfg_opt = ConfigManager::instance().find_app_config_with_fallback(req.package_name);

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
            {
                std::lock_guard<std::mutex> lock(subsystems_mutex_);
                for (auto &sub : subsystems_) {
                    if (!sub->apply_to_process(req.pid, cfg)) {
                        LOGW("subsystem %s failed for pid %d (%s)", sub->name(), req.pid, req.package_name);
                    }
                }
            }
            // track even if cpu controls start disabled so live zctl changes persist across top-app moves
            track_process(req.pid, cfg.package_name);
        }

        // graphics features need ShadowHook's helper before the app hooks in
        const bool needs_shadowhook = cfg.fps_limit.enabled || cfg.overlay.enabled ||
                                      cfg.gpu_spoof.enabled || cfg.resolution.enabled ||
                                      cfg.texture.enabled;
        if (needs_shadowhook)
            ensure_shadowhook_helper(req.package_name, req.uid, req.pid);

        const char *cores_log = (resp.affinity_enabled && resp.affinity_cores[0] != '\0') ? resp.affinity_cores : "off";
        char quota_log[24];
        if (resp.cgroup_enabled) {
            snprintf(quota_log, sizeof(quota_log), "%u", resp.quota_us);
        } else {
            snprintf(quota_log, sizeof(quota_log), "off");
        }
        LOGI("matched target app %s: fps=%u, cores=%s, quota=%s, overlay=%d, gpu_spoof=%d, res_scale=%.2f, tex_ds=%u",
             req.package_name, resp.target_fps, cores_log, quota_log, resp.overlay_enabled,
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
    auto app_cfg_opt = ConfigManager::instance().find_app_config_with_fallback(req.package_name);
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
    {
        std::lock_guard<std::mutex> lock(subsystems_mutex_);
        for (auto &sub : subsystems_) {
            if (!sub->apply_to_process(req.pid, cfg)) {
                LOGW("subsystem %s failed for pid %d", sub->name(), req.pid);
                all_ok = false;
            }
        }
    }
    track_process(req.pid, cfg.package_name);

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

void CompanionManager::track_process(int32_t pid, const std::string &package_name) {
    if (pid <= 0 || package_name.empty())
        return;

    std::call_once(reconciler_start_flag_, [this]() {
        reconciler_thread_ = std::thread(&CompanionManager::reconcile_loop, this);
    });

    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(reconciler_mutex_);
        auto it = std::find_if(tracked_processes_.begin(), tracked_processes_.end(),
                               [pid](const TrackedProcess &p) { return p.pid == pid; });
        if (it != tracked_processes_.end()) {
            it->package_name = package_name;
            it->registered_at = now;
        } else {
            tracked_processes_.push_back({ pid, package_name, now });
        }
    }
    reconciler_cv_.notify_one();
}

void CompanionManager::reconcile_loop() {
    while (true) {
        std::vector<TrackedProcess> snapshot;
        {
            std::unique_lock<std::mutex> lock(reconciler_mutex_);
            reconciler_cv_.wait(lock, [this]() {
                return stop_reconciler_ || !tracked_processes_.empty();
            });
            if (stop_reconciler_)
                return;
            snapshot = tracked_processes_;
        }

        ConfigManager::instance().load_from_file();
        const auto now = std::chrono::steady_clock::now();
        bool fast_poll = false;
        std::vector<int32_t> stale_pids;

        for (const auto &proc : snapshot) {
            if (!is_pid_alive(proc.pid)) {
                stale_pids.push_back(proc.pid);
                continue;
            }

            auto app_cfg_opt = ConfigManager::instance().find_app_config(proc.package_name);
            if (!app_cfg_opt.has_value()) {
                continue;
            }
            const AppConfig &cfg = app_cfg_opt.value();
            if (!cfg.affinity.enabled && !cfg.cpu_quota.enabled) {
                continue;
            }

            if (now - proc.registered_at < std::chrono::seconds(5))
                fast_poll = true;

            bool exited = false;
            const bool cpuset_drifted = cfg.affinity.enabled && !is_cpuset_attached(proc.pid, cfg.package_name, &exited);
            if (exited) {
                stale_pids.push_back(proc.pid);
                continue;
            }
            const bool cgroup_drifted = cfg.cpu_quota.enabled && !is_cpu_cgroup_attached(proc.pid, cfg.package_name, &exited);
            if (exited) {
                stale_pids.push_back(proc.pid);
                continue;
            }

            if (cpuset_drifted || cgroup_drifted) {
                std::lock_guard<std::mutex> lock(subsystems_mutex_);
                for (auto &sub : subsystems_) {
                    sub->apply_to_process(proc.pid, cfg);
                }
                LOGI("reconciled drifted cgroup/cpuset for pid %d (%s)", proc.pid, cfg.package_name.c_str());
            }
        }

        if (!stale_pids.empty()) {
            std::lock_guard<std::mutex> lock(reconciler_mutex_);
            tracked_processes_.erase(
                std::remove_if(tracked_processes_.begin(), tracked_processes_.end(),
                               [&stale_pids](const TrackedProcess &p) {
                                   return std::find(stale_pids.begin(), stale_pids.end(), p.pid) != stale_pids.end();
                               }),
                tracked_processes_.end());
        }

        const auto wait_ms = fast_poll ? std::chrono::milliseconds(250) : std::chrono::milliseconds(1000);
        std::unique_lock<std::mutex> lock(reconciler_mutex_);
        reconciler_cv_.wait_for(lock, wait_ms, [this]() { return stop_reconciler_; });
        if (stop_reconciler_)
            return;
    }
}

} // namespace throttler
