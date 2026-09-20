#include "../companion/cgroup_subsystem.hpp"
#include "../companion/cpuset_subsystem.hpp"
#include "../config.hpp"
#include "../thirdparty/cJSON/cJSON.h"
#include "command.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <iomanip>
#include <iostream>
#include <sched.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace throttler;
using namespace throttler::cli;

static std::vector<int> find_running_pids(const std::string &pkg) {
    std::vector<int> pids;
    DIR *dir = opendir("/proc");
    if (!dir)
        return pids;

    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_type != DT_DIR)
            continue;
        char *endptr = nullptr;
        long pid = strtol(entry->d_name, &endptr, 10);
        if (endptr == entry->d_name || *endptr != '\0')
            continue;

        std::string cmdline_path = std::string("/proc/") + entry->d_name + "/cmdline";
        FILE *fp = fopen(cmdline_path.c_str(), "r");
        if (fp) {
            char buf[256] = { 0 };
            size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
            fclose(fp);
            if (n > 0) {
                if (strncmp(buf, pkg.c_str(), pkg.length()) == 0) {
                    pids.push_back(static_cast<int>(pid));
                }
            }
        }
    }
    closedir(dir);
    return pids;
}

static void apply_threads_affinity(int pid, const cpu_set_t *set) {
    std::string task_dir = "/proc/" + std::to_string(pid) + "/task";
    DIR *dir = opendir(task_dir.c_str());
    if (!dir)
        return;

    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_type != DT_DIR)
            continue;
        char *endptr = nullptr;
        long tid = strtol(entry->d_name, &endptr, 10);
        if (endptr == entry->d_name || *endptr != '\0')
            continue;

        sched_setaffinity(static_cast<pid_t>(tid), sizeof(cpu_set_t), set);
    }
    closedir(dir);
}

static void reset_threads_affinity(int pid) {
    cpu_set_t all_cpus;
    CPU_ZERO(&all_cpus);
    for (int i = 0; i < 64; ++i) {
        CPU_SET(i, &all_cpus);
    }
    apply_threads_affinity(pid, &all_cpus);
}

static void sync_overlay_cache_file(const std::string &pkg, const OverlayConfig &overlay) {
    std::string cache_dir = "/data/data/" + pkg + "/cache";
    struct stat st;
    if (stat(cache_dir.c_str(), &st) != 0) {
        return;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "enabled", overlay.enabled);
    cJSON_AddNumberToObject(root, "alignment", static_cast<int>(overlay.alignment));
    cJSON_AddNumberToObject(root, "font_size", static_cast<int>(overlay.font_size));
    cJSON_AddNumberToObject(root, "text_color", static_cast<int>(overlay.text_color));
    cJSON_AddNumberToObject(root, "bg_color", static_cast<int>(overlay.bg_color));
    cJSON_AddNumberToObject(root, "border_color", static_cast<int>(overlay.border_color));
    cJSON_AddNumberToObject(root, "shadow_color", static_cast<int>(overlay.shadow_color));
    cJSON_AddNumberToObject(root, "bg_opacity", overlay.bg_opacity);
    cJSON_AddNumberToObject(root, "border_opacity", overlay.border_opacity);
    cJSON_AddNumberToObject(root, "shadow_opacity", overlay.shadow_opacity);
    cJSON_AddNumberToObject(root, "update_interval_ms", overlay.update_interval_ms);
    cJSON_AddNumberToObject(root, "offset_x", overlay.offset_x);
    cJSON_AddNumberToObject(root, "offset_y", overlay.offset_y);
    cJSON_AddStringToObject(root, "template", overlay.custom_template);

    char *json_txt = cJSON_Print(root);
    if (!json_txt) {
        cJSON_Delete(root);
        return;
    }

    std::string file_path = cache_dir + "/throttler_overlay.json";
    std::string tmp_path = file_path + ".tmp";

    FILE *fp = fopen(tmp_path.c_str(), "w");
    if (fp) {
        fputs(json_txt, fp);
        fflush(fp);
        fsync(fileno(fp));
        fclose(fp);
        chown(tmp_path.c_str(), st.st_uid, st.st_gid);
        chmod(tmp_path.c_str(), 0644);
        rename(tmp_path.c_str(), file_path.c_str());
    }
    free(json_txt);
    cJSON_Delete(root);
}

static void apply_live_updates(const std::string &pkg, const AppConfig &cfg) {
    sync_overlay_cache_file(pkg, cfg.overlay);

    std::vector<int> pids = find_running_pids(pkg);
    if (pids.empty()) {
        std::cout << "note: process " << pkg << " is not currently running\n";
        return;
    }

    CgroupSubsystem cgroup;
    cgroup.init();

    CpusetSubsystem cpuset;
    cpuset.init();

    for (int pid : pids) {
        if (cfg.cpu_quota.enabled) {
            if (cgroup.apply_to_process(pid, cfg)) {
                std::cout << "live updated cgroup quota for PID " << pid << " (" << pkg << ")\n";
            }
        } else {
            if (cgroup.unthrottle_process(pid, pkg)) {
                std::cout << "live unthrottled cgroup quota for PID " << pid << " (" << pkg << ")\n";
            }
        }

        if (cfg.affinity.enabled) {
            if (cpuset.apply_to_process(pid, cfg)) {
                std::cout << "live updated cpuset affinity for PID " << pid << " (" << pkg << ")\n";
            }
            cpu_set_t cs;
            CPU_ZERO(&cs);
            for (int i = 0; i < 64; ++i) {
                if (cfg.affinity.mask & (1ULL << i)) {
                    CPU_SET(i, &cs);
                }
            }
            apply_threads_affinity(pid, &cs);
        } else {
            if (cpuset.unthrottle_process(pid, pkg)) {
                std::cout << "live unthrottled cpuset affinity for PID " << pid << " (" << pkg << ")\n";
            }
            reset_threads_affinity(pid);
        }

        // live update fps limiter and overlay via real-time signal
        union sigval val;
        val.sival_int = cfg.fps_limit.enabled ? static_cast<int>(cfg.fps_limit.target_fps) : 0;
        int sig = get_fps_signal();
        if (sigqueue(pid, sig, val) == 0) {
            std::cout << "live updated FPS limit to "
                      << (cfg.fps_limit.enabled ? (std::to_string(cfg.fps_limit.target_fps) + " fps") : "disabled")
                      << " and synced overlay for PID " << pid << " (" << pkg << ")\n";
        } else {
            std::cerr << "warning: sigqueue failed for PID " << pid << ": " << strerror(errno) << "\n";
        }
    }
}

static std::optional<std::string> resolve_package(const ParsedArgs &args) {
    auto pkg_opt = args.package();
    if (pkg_opt.has_value()) {
        return pkg_opt;
    }
    if (!args.positionals().empty()) {
        return args.positionals().front();
    }
    return std::nullopt;
}

static int handle_list(const ParsedArgs &) {
    auto &mgr = ConfigManager::instance();
    if (!mgr.load_from_file()) {
        std::cerr << "error: unable to load configuration from " << DEFAULT_CONFIG_PATH << "\n";
        return 1;
    }

    const auto &cfg = mgr.get_config();
    std::cout << "Total of " << cfg.apps.size() << " app(s) configured\n";
    std::cout << std::left << std::setw(30) << "PACKAGE" << std::setw(10) << "FPS"
              << std::setw(12) << "CORES" << std::setw(12) << "QUOTA (%)"
              << std::setw(12) << "QUOTA (us)" << std::setw(10) << "OVERLAY" << "\n";
    std::cout << std::string(88, '-') << "\n";

    for (const auto &pair : cfg.apps) {
        const auto &app = pair.second;
        std::string fps_str = app.fps_limit.enabled ? std::to_string(app.fps_limit.target_fps) : "disabled";
        std::string cores_str = app.affinity.enabled ? app.affinity.cores_str : "disabled";
        std::string quota_str = app.cpu_quota.enabled
            ? std::to_string(app.cpu_quota.utilization_percent) + "%"
            : "disabled";
        std::string us_str = app.cpu_quota.enabled ? std::to_string(app.cpu_quota.quota_us) : "-";
        std::string ov_str = app.overlay.enabled ? "enabled" : "disabled";

        std::cout << std::left << std::setw(30) << app.package_name << std::setw(10)
                  << fps_str << std::setw(12) << cores_str << std::setw(12)
                  << quota_str << std::setw(12) << us_str << std::setw(10) << ov_str << "\n";
    }
    return 0;
}

static int handle_status(const ParsedArgs &) {
    CgroupSubsystem cgroup;
    bool cg_ok = cgroup.init();

    std::cout << "=== Zygisk Throttler Status ===\n";
    std::cout << "Cgroup Support:    "
              << (cg_ok ? (cgroup.is_v2() ? "cgroup v2 (/sys/fs/cgroup)" : "cgroup v1 (/dev/cpuctl)")
                        : "Not detected")
              << "\n";

    struct stat st;
    bool cpuset_ok = (stat("/dev/cpuset", &st) == 0);
    std::cout << "Cpuset Support:    "
              << (cpuset_ok ? "Available (/dev/cpuset)" : "Not detected") << "\n";

    auto &mgr = ConfigManager::instance();
    if (mgr.load_from_file()) {
        std::cout << "Config File:       " << DEFAULT_CONFIG_PATH << " (loaded)\n";
        std::cout << "Configured Apps:   " << mgr.get_config().apps.size() << "\n";
    } else {
        std::cout << "Config File:       " << DEFAULT_CONFIG_PATH << " (not found or error)\n";
    }
    return 0;
}

static int handle_remove(const ParsedArgs &args) {
    auto pkg_opt = resolve_package(args);
    if (!pkg_opt.has_value()) {
        std::cerr << "error: missing package name\n";
        return 1;
    }

    std::string pkg = pkg_opt.value();
    auto &mgr = ConfigManager::instance();
    mgr.load_from_file();
    if (mgr.remove_app_config(pkg)) {
        if (mgr.save_to_file()) {
            std::cout << "successfully removed config for " << pkg << "\n";

            OverlayConfig disabled_overlay;
            disabled_overlay.enabled = false;
            sync_overlay_cache_file(pkg, disabled_overlay);

            std::vector<int> pids = find_running_pids(pkg);

            CgroupSubsystem cgroup;
            cgroup.init();

            CpusetSubsystem cpuset;
            cpuset.init();

            for (int pid : pids) {
                cgroup.unthrottle_process(pid, pkg);
                cpuset.unthrottle_process(pid, pkg);
                reset_threads_affinity(pid);

                union sigval val;
                val.sival_int = 0;
                sigqueue(pid, get_fps_signal(), val);
            }
            return 0;
        }
        std::cerr << "error: failed to save config file\n";
        return 1;
    }

    std::cout << "package '" << pkg << "' was not found in config\n";
    return 1;
}

static void print_full_config(const std::string &target_label, const AppConfig &app) {
    std::cout << "Target: " << target_label << "\n"
              << "  FPS Limit:   "
              << (app.fps_limit.enabled ? "enabled (" + std::to_string(app.fps_limit.target_fps) + " fps)" : "disabled")
              << "\n"
              << "  Affinity:    "
              << (app.affinity.enabled
                      ? "enabled (cores: " + std::string(app.affinity.cores_str) + ", mask: 0x" + std::to_string(app.affinity.mask) + ")"
                      : "disabled")
              << "\n"
              << "  CPU Quota:   "
              << (app.cpu_quota.enabled
                      ? "enabled (" + std::to_string(app.cpu_quota.utilization_percent) + "%, " + std::to_string(app.cpu_quota.quota_us) + " us)"
                      : "disabled")
              << "\n"
              << "  FPS Overlay: "
              << (app.overlay.enabled ? "enabled" : "disabled")
              << "\n"
              << "    Alignment: " << overlay_alignment_to_str(app.overlay.alignment) << "\n"
              << "    Font Size: " << overlay_font_size_to_str(app.overlay.font_size) << "\n"
              << "    Colors:    text: " << overlay_color_to_str(app.overlay.text_color)
              << ", bg: " << overlay_color_to_str(app.overlay.bg_color)
              << ", border: " << overlay_color_to_str(app.overlay.border_color)
              << ", shadow: " << overlay_color_to_str(app.overlay.shadow_color) << "\n"
              << "    Opacity:   bg: " << static_cast<int>(app.overlay.bg_opacity) << "%"
              << ", border: " << static_cast<int>(app.overlay.border_opacity) << "%"
              << ", shadow: " << static_cast<int>(app.overlay.shadow_opacity) << "%\n"
              << "    Interval:  " << app.overlay.update_interval_ms << " ms\n"
              << "    Template:  \"" << app.overlay.custom_template << "\"\n";
}

static int handle_get_root(const ParsedArgs &args) {
    auto &mgr = ConfigManager::instance();
    if (!mgr.load_from_file()) {
        std::cerr << "error: unable to load configuration\n";
        return 1;
    }

    auto pkg_opt = resolve_package(args);
    if (pkg_opt.has_value()) {
        std::string pkg = pkg_opt.value();
        auto app_opt = mgr.find_app_config(pkg);
        if (!app_opt.has_value()) {
            std::cout << "package '" << pkg << "' is not configured\n";
            return 1;
        }
        print_full_config(pkg, app_opt.value());
    } else {
        print_full_config("Global Defaults", mgr.get_defaults());
    }
    return 0;
}

static int handle_get_overlay(const ParsedArgs &args) {
    auto &mgr = ConfigManager::instance();
    if (!mgr.load_from_file()) {
        std::cerr << "error: unable to load configuration\n";
        return 1;
    }

    auto pkg_opt = resolve_package(args);
    AppConfig app = pkg_opt.has_value() ? mgr.find_app_config(pkg_opt.value()).value_or(mgr.get_defaults())
                                        : mgr.get_defaults();

    if (pkg_opt.has_value() && !mgr.find_app_config(pkg_opt.value()).has_value()) {
        std::cout << "package '" << pkg_opt.value() << "' is not configured (showing defaults)\n";
    }

    // if specific property is requested
    if (args.has("--align")) {
        std::cout << overlay_alignment_to_str(app.overlay.alignment) << "\n";
        return 0;
    }
    if (args.has("--size")) {
        std::cout << overlay_font_size_to_str(app.overlay.font_size) << "\n";
        return 0;
    }
    if (args.has("--text-color")) {
        std::cout << overlay_color_to_str(app.overlay.text_color) << "\n";
        return 0;
    }
    if (args.has("--bg-color")) {
        std::cout << overlay_color_to_str(app.overlay.bg_color) << "\n";
        return 0;
    }
    if (args.has("--border-color")) {
        std::cout << overlay_color_to_str(app.overlay.border_color) << "\n";
        return 0;
    }
    if (args.has("--shadow-color")) {
        std::cout << overlay_color_to_str(app.overlay.shadow_color) << "\n";
        return 0;
    }
    if (args.has("--bg-opacity")) {
        std::cout << static_cast<int>(app.overlay.bg_opacity) << "%\n";
        return 0;
    }
    if (args.has("--border-opacity")) {
        std::cout << static_cast<int>(app.overlay.border_opacity) << "%\n";
        return 0;
    }
    if (args.has("--shadow-opacity")) {
        std::cout << static_cast<int>(app.overlay.shadow_opacity) << "%\n";
        return 0;
    }
    if (args.has("--interval")) {
        std::cout << app.overlay.update_interval_ms << " ms\n";
        return 0;
    }
    if (args.has("--offset-x")) {
        std::cout << app.overlay.offset_x << " px\n";
        return 0;
    }
    if (args.has("--offset-y")) {
        std::cout << app.overlay.offset_y << " px\n";
        return 0;
    }
    if (args.has("--template")) {
        std::cout << app.overlay.custom_template << "\n";
        return 0;
    }

    std::string target = pkg_opt.has_value() ? pkg_opt.value() : "Global Defaults";
    std::cout << "Target: " << target << "\n"
              << "FPS Overlay: " << (app.overlay.enabled ? "enabled" : "disabled") << "\n"
              << "  Alignment: " << overlay_alignment_to_str(app.overlay.alignment) << "\n"
              << "  Font Size: " << overlay_font_size_to_str(app.overlay.font_size) << "\n"
              << "  Colors:    text: " << overlay_color_to_str(app.overlay.text_color)
              << ", bg: " << overlay_color_to_str(app.overlay.bg_color)
              << ", border: " << overlay_color_to_str(app.overlay.border_color)
              << ", shadow: " << overlay_color_to_str(app.overlay.shadow_color) << "\n"
              << "  Opacity:   bg: " << static_cast<int>(app.overlay.bg_opacity) << "%"
              << ", border: " << static_cast<int>(app.overlay.border_opacity) << "%"
              << ", shadow: " << static_cast<int>(app.overlay.shadow_opacity) << "%\n"
              << "  Interval:  " << app.overlay.update_interval_ms << " ms\n"
              << "  Offset:    x: " << app.overlay.offset_x << " px"
              << ", y: " << app.overlay.offset_y << " px\n"
              << "  Template:  \"" << app.overlay.custom_template << "\"\n";
    return 0;
}

static int handle_get_fps(const ParsedArgs &args) {
    auto &mgr = ConfigManager::instance();
    if (!mgr.load_from_file()) {
        std::cerr << "error: unable to load configuration\n";
        return 1;
    }

    auto pkg_opt = resolve_package(args);
    AppConfig app = pkg_opt.has_value() ? mgr.find_app_config(pkg_opt.value()).value_or(mgr.get_defaults())
                                        : mgr.get_defaults();

    if (pkg_opt.has_value() && !mgr.find_app_config(pkg_opt.value()).has_value()) {
        std::cout << "package '" << pkg_opt.value() << "' is not configured (showing defaults)\n";
    }

    if (args.has("--target")) {
        std::cout << app.fps_limit.target_fps << "\n";
        return 0;
    }

    std::string target = pkg_opt.has_value() ? pkg_opt.value() : "Global Defaults";
    std::cout << "Target: " << target << "\n"
              << "FPS Limit: "
              << (app.fps_limit.enabled ? "enabled (" + std::to_string(app.fps_limit.target_fps) + " fps)" : "disabled")
              << "\n";
    return 0;
}

static int handle_get_cpu(const ParsedArgs &args) {
    auto &mgr = ConfigManager::instance();
    if (!mgr.load_from_file()) {
        std::cerr << "error: unable to load configuration\n";
        return 1;
    }

    auto pkg_opt = resolve_package(args);
    AppConfig app = pkg_opt.has_value() ? mgr.find_app_config(pkg_opt.value()).value_or(mgr.get_defaults())
                                        : mgr.get_defaults();

    if (pkg_opt.has_value() && !mgr.find_app_config(pkg_opt.value()).has_value()) {
        std::cout << "package '" << pkg_opt.value() << "' is not configured (showing defaults)\n";
    }

    if (args.has("--cores")) {
        std::cout << app.affinity.cores_str << "\n";
        return 0;
    }
    if (args.has("--quota")) {
        std::cout << app.cpu_quota.utilization_percent << "%\n";
        return 0;
    }

    std::string target = pkg_opt.has_value() ? pkg_opt.value() : "Global Defaults";
    std::cout << "Target: " << target << "\n"
              << "  Affinity:  "
              << (app.affinity.enabled
                      ? "enabled (cores: " + std::string(app.affinity.cores_str) + ", mask: 0x" + std::to_string(app.affinity.mask) + ")"
                      : "disabled")
              << "\n"
              << "  CPU Quota: "
              << (app.cpu_quota.enabled
                      ? "enabled (" + std::to_string(app.cpu_quota.utilization_percent) + "%, " + std::to_string(app.cpu_quota.quota_us) + " us)"
                      : "disabled")
              << "\n";
    return 0;
}

static int handle_set_overlay(const ParsedArgs &args) {
    auto &mgr = ConfigManager::instance();
    mgr.load_from_file();

    auto pkg_opt = resolve_package(args);
    AppConfig cfg;
    bool is_app = pkg_opt.has_value();

    if (is_app) {
        std::string pkg = pkg_opt.value();
        auto existing = mgr.find_app_config(pkg);
        if (existing.has_value()) {
            cfg = existing.value();
        } else {
            cfg = mgr.get_defaults();
            cfg.package_name = pkg;
        }
    } else {
        cfg = mgr.get_defaults();
    }

    if (args.has("--enable")) {
        cfg.overlay.enabled = true;
    }
    if (args.has("--disable")) {
        cfg.overlay.enabled = false;
    }
    if (args.has("--align")) {
        cfg.overlay.alignment = str_to_overlay_alignment(args.get_or("--align", "top-left").c_str());
    }
    if (args.has("--size")) {
        cfg.overlay.font_size = str_to_overlay_font_size(args.get_or("--size", "medium").c_str());
    }
    if (args.has("--text-color")) {
        cfg.overlay.text_color = str_to_overlay_color(args.get_or("--text-color", "green").c_str());
    }
    if (args.has("--bg-color")) {
        cfg.overlay.bg_color = str_to_overlay_color(args.get_or("--bg-color", "black").c_str());
    }
    if (args.has("--border-color")) {
        cfg.overlay.border_color = str_to_overlay_color(args.get_or("--border-color", "green").c_str());
    }
    if (args.has("--shadow-color")) {
        cfg.overlay.shadow_color = str_to_overlay_color(args.get_or("--shadow-color", "black").c_str());
    }
    if (args.has("--bg-opacity")) {
        long op = strtol(args.get_or("--bg-opacity", "60").c_str(), nullptr, 10);
        cfg.overlay.bg_opacity = static_cast<uint8_t>(std::clamp<long>(op, 0, 100));
    }
    if (args.has("--border-opacity")) {
        long op = strtol(args.get_or("--border-opacity", "100").c_str(), nullptr, 10);
        cfg.overlay.border_opacity = static_cast<uint8_t>(std::clamp<long>(op, 0, 100));
    }
    if (args.has("--shadow-opacity")) {
        long op = strtol(args.get_or("--shadow-opacity", "50").c_str(), nullptr, 10);
        cfg.overlay.shadow_opacity = static_cast<uint8_t>(std::clamp<long>(op, 0, 100));
    }
    if (args.has("--interval")) {
        unsigned long ms = strtoul(args.get_or("--interval", "500").c_str(), nullptr, 10);
        cfg.overlay.update_interval_ms = static_cast<uint32_t>(std::max<unsigned long>(ms, 100));
    }
    if (args.has("--offset-x")) {
        long x = strtol(args.get_or("--offset-x", "0").c_str(), nullptr, 10);
        cfg.overlay.offset_x = static_cast<int32_t>(x);
    }
    if (args.has("--offset-y")) {
        long y = strtol(args.get_or("--offset-y", "0").c_str(), nullptr, 10);
        cfg.overlay.offset_y = static_cast<int32_t>(y);
    }
    if (args.has("--template")) {
        std::string tmpl = args.get_or("--template", "%fps% FPS");
        strncpy(cfg.overlay.custom_template, tmpl.c_str(), sizeof(cfg.overlay.custom_template) - 1);
        cfg.overlay.custom_template[sizeof(cfg.overlay.custom_template) - 1] = '\0';
    }

    if (is_app) {
        mgr.set_app_config(cfg);
        if (mgr.save_to_file()) {
            std::cout << "successfully saved overlay config for " << cfg.package_name << "\n";
            apply_live_updates(cfg.package_name, cfg);
            return 0;
        }
    } else {
        mgr.set_defaults(cfg);
        if (mgr.save_to_file()) {
            std::cout << "successfully saved global defaults for overlay\n";
            return 0;
        }
    }

    std::cerr << "error: failed to write config file\n";
    return 1;
}

static int handle_set_fps(const ParsedArgs &args) {
    auto &mgr = ConfigManager::instance();
    mgr.load_from_file();

    auto pkg_opt = resolve_package(args);
    AppConfig cfg;
    bool is_app = pkg_opt.has_value();

    if (is_app) {
        std::string pkg = pkg_opt.value();
        auto existing = mgr.find_app_config(pkg);
        if (existing.has_value()) {
            cfg = existing.value();
        } else {
            cfg = mgr.get_defaults();
            cfg.package_name = pkg;
        }
    } else {
        cfg = mgr.get_defaults();
    }

    if (args.has("--disable")) {
        cfg.fps_limit.enabled = false;
    }
    if (args.has("--enable")) {
        cfg.fps_limit.enabled = true;
        std::string val = args.get_or("--enable", "");
        if (!val.empty() && val != "true") {
            cfg.fps_limit.target_fps = static_cast<uint32_t>(strtoul(val.c_str(), nullptr, 10));
        }
    }
    if (args.has("--fps")) {
        cfg.fps_limit.target_fps = static_cast<uint32_t>(strtoul(args.get_or("--fps", "60").c_str(), nullptr, 10));
        cfg.fps_limit.enabled = true;
    }

    if (is_app) {
        mgr.set_app_config(cfg);
        if (mgr.save_to_file()) {
            std::cout << "successfully saved fps config for " << cfg.package_name << "\n";
            apply_live_updates(cfg.package_name, cfg);
            return 0;
        }
    } else {
        mgr.set_defaults(cfg);
        if (mgr.save_to_file()) {
            std::cout << "successfully saved global defaults for fps\n";
            return 0;
        }
    }

    std::cerr << "error: failed to write config file\n";
    return 1;
}

static int handle_set_cpu(const ParsedArgs &args) {
    auto &mgr = ConfigManager::instance();
    mgr.load_from_file();

    auto pkg_opt = resolve_package(args);
    AppConfig cfg;
    bool is_app = pkg_opt.has_value();

    if (is_app) {
        std::string pkg = pkg_opt.value();
        auto existing = mgr.find_app_config(pkg);
        if (existing.has_value()) {
            cfg = existing.value();
        } else {
            cfg = mgr.get_defaults();
            cfg.package_name = pkg;
        }
    } else {
        cfg = mgr.get_defaults();
    }

    if (args.has("--disable")) {
        cfg.affinity.enabled = false;
        cfg.cpu_quota.enabled = false;
    }
    if (args.has("--disable-affinity")) {
        cfg.affinity.enabled = false;
    }
    if (args.has("--disable-quota")) {
        cfg.cpu_quota.enabled = false;
    }
    if (args.has("--enable")) {
        cfg.affinity.enabled = true;
        std::string val = args.get_or("--enable", "");
        if (!val.empty() && val != "true") {
            strncpy(cfg.affinity.cores_str, val.c_str(), sizeof(cfg.affinity.cores_str) - 1);
            cfg.affinity.mask = parse_cores_mask(cfg.affinity.cores_str);
        }
    }
    if (args.has("--cores")) {
        std::string cores = args.get_or("--cores", "0-3");
        strncpy(cfg.affinity.cores_str, cores.c_str(), sizeof(cfg.affinity.cores_str) - 1);
        cfg.affinity.mask = parse_cores_mask(cfg.affinity.cores_str);
        cfg.affinity.enabled = true;
    }
    if (args.has("--quota")) {
        cfg.cpu_quota.utilization_percent = static_cast<uint32_t>(strtoul(args.get_or("--quota", "100").c_str(), nullptr, 10));
        cfg.cpu_quota.enabled = true;
    }
    if (args.has("--period")) {
        cfg.cpu_quota.period_us = static_cast<uint32_t>(strtoul(args.get_or("--period", "100000").c_str(), nullptr, 10));
    }

    int cores = count_mask_cores(cfg.affinity.mask);
    cfg.cpu_quota.quota_us = calculate_quota_us(
        cfg.cpu_quota.period_us, cfg.cpu_quota.utilization_percent, cores);

    if (is_app) {
        mgr.set_app_config(cfg);
        if (mgr.save_to_file()) {
            std::cout << "successfully saved cpu config for " << cfg.package_name << "\n";
            apply_live_updates(cfg.package_name, cfg);
            return 0;
        }
    } else {
        mgr.set_defaults(cfg);
        if (mgr.save_to_file()) {
            std::cout << "successfully saved global defaults for cpu\n";
            return 0;
        }
    }

    std::cerr << "error: failed to write config file\n";
    return 1;
}

static Command create_get_overlay_command() {
    Command cmd("overlay", "Get FPS overlay HUD configuration", handle_get_overlay);
    cmd.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--align", "", "Print alignment setting only", OptionType::NONE });
    cmd.add_option({ "--size", "", "Print font size setting only", OptionType::NONE });
    cmd.add_option({ "--text-color", "", "Print text color only", OptionType::NONE });
    cmd.add_option({ "--bg-color", "", "Print background color only", OptionType::NONE });
    cmd.add_option({ "--border-color", "", "Print border color only", OptionType::NONE });
    cmd.add_option({ "--shadow-color", "", "Print shadow color only", OptionType::NONE });
    cmd.add_option({ "--bg-opacity", "", "Print background opacity only", OptionType::NONE });
    cmd.add_option({ "--border-opacity", "", "Print border opacity only", OptionType::NONE });
    cmd.add_option({ "--shadow-opacity", "", "Print shadow opacity only", OptionType::NONE });
    cmd.add_option({ "--interval", "", "Print update interval only", OptionType::NONE });
    cmd.add_option({ "--template", "", "Print display template only", OptionType::NONE });
    return cmd;
}

static Command create_get_fps_command() {
    Command cmd("fps", "Get frame rate limiter configuration", handle_get_fps);
    cmd.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--target", "", "Print target FPS value only", OptionType::NONE });
    return cmd;
}

static Command create_get_cpu_command() {
    Command cmd("cpu", "Get CPU core affinity and quota configuration", handle_get_cpu);
    cmd.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--cores", "", "Print CPU cores affinity only", OptionType::NONE });
    cmd.add_option({ "--quota", "", "Print CPU quota utilization only", OptionType::NONE });
    return cmd;
}

static Command create_set_overlay_command() {
    Command cmd("overlay", "Configure FPS overlay HUD settings", handle_set_overlay);
    cmd.add_option({ "--package", "-p", "Target package (modifies global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--enable", "", "Enable FPS overlay", OptionType::NONE });
    cmd.add_option({ "--disable", "", "Disable FPS overlay", OptionType::NONE });
    cmd.add_option({ "--align", "", "Screen alignment", OptionType::REQUIRED, "<tl|tr|bl|br>" });
    cmd.add_option({ "--size", "", "Font size", OptionType::REQUIRED, "<small|medium|large>" });
    cmd.add_option({ "--text-color", "", "Text color", OptionType::REQUIRED, "<black|white|green|yellow>" });
    cmd.add_option({ "--bg-color", "", "Background color", OptionType::REQUIRED, "<black|white|green|yellow>" });
    cmd.add_option({ "--border-color", "", "Border color", OptionType::REQUIRED, "<black|white|green|yellow>" });
    cmd.add_option({ "--shadow-color", "", "Shadow color", OptionType::REQUIRED, "<black|white|green|yellow>" });
    cmd.add_option({ "--bg-opacity", "", "Background opacity percentage", OptionType::REQUIRED, "<0-100>" });
    cmd.add_option({ "--border-opacity", "", "Border opacity percentage", OptionType::REQUIRED, "<0-100>" });
    cmd.add_option({ "--shadow-opacity", "", "Shadow opacity percentage", OptionType::REQUIRED, "<0-100>" });
    cmd.add_option({ "--interval", "", "Update interval in milliseconds (minimum 100)", OptionType::REQUIRED, "<ms>" });
    cmd.add_option({ "--template", "", "Custom display template", OptionType::REQUIRED, "<str>" });
    cmd.add_option({ "--offset-x", "", "Horizontal offset in pixels (positive or negative)", OptionType::REQUIRED, "<px>" });
    cmd.add_option({ "--offset-y", "", "Vertical offset in pixels (positive or negative)", OptionType::REQUIRED, "<px>" });
    return cmd;
}

static Command create_set_fps_command() {
    Command cmd("fps", "Configure frame rate limiter settings", handle_set_fps);
    cmd.add_option({ "--package", "-p", "Target package (modifies global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--enable", "", "Enable frame rate limiter (optionally specify FPS)", OptionType::OPTIONAL, "[fps]" });
    cmd.add_option({ "--fps", "", "Set target frame rate (e.g. 30, 45, 60)", OptionType::REQUIRED, "<n>" });
    cmd.add_option({ "--disable", "", "Disable frame rate limiter", OptionType::NONE });
    return cmd;
}

static Command create_set_cpu_command() {
    Command cmd("cpu", "Configure CPU core affinity and quota settings", handle_set_cpu);
    cmd.add_option({ "--package", "-p", "Target package (modifies global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--enable", "", "Enable CPU core affinity (optionally specify cores)", OptionType::OPTIONAL, "[cores]" });
    cmd.add_option({ "--cores", "", "Set CPU core affinity range or bitmask (e.g. 0-3, 0x0F)", OptionType::REQUIRED, "<range|mask>" });
    cmd.add_option({ "--quota", "", "Set CPU quota utilization percentage (e.g. 70)", OptionType::REQUIRED, "<percent>" });
    cmd.add_option({ "--period", "", "Set CFS quota period in microseconds (e.g. 100000)", OptionType::REQUIRED, "<us>" });
    cmd.add_option({ "--disable", "", "Disable CPU core affinity and quota", OptionType::NONE });
    cmd.add_option({ "--disable-affinity", "", "Disable CPU core affinity only", OptionType::NONE });
    cmd.add_option({ "--disable-quota", "", "Disable CPU quota only", OptionType::NONE });
    return cmd;
}

static Command build_cli_tree() {
    Command root("zctl", "Zygisk Throttler command-line control utility");

    // list command
    Command cmd_list("list", "List all configured app throttling profiles", handle_list);
    cmd_list.add_alias("ls");
    root.add_subcommand(std::move(cmd_list));

    // status command
    Command cmd_status("status", "Show cgroup status and active throttled processes", handle_status);
    root.add_subcommand(std::move(cmd_status));

    // remove command
    Command cmd_remove("remove", "Remove configuration for a package", handle_remove);
    cmd_remove.add_alias("rm");
    cmd_remove.add_option({ "--package", "-p", "Target package to remove", OptionType::REQUIRED, "<pkg>" });
    root.add_subcommand(std::move(cmd_remove));

    // get command and subcommands
    Command cmd_get("get", "Get configuration for a subsystem, app, or global defaults", handle_get_root);
    cmd_get.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd_get.add_subcommand(create_get_overlay_command());
    cmd_get.add_subcommand(create_get_fps_command());
    cmd_get.add_subcommand(create_get_cpu_command());
    root.add_subcommand(std::move(cmd_get));

    // set command and subcommands
    Command cmd_set("set", "Modify configuration for an app or global defaults");
    cmd_set.add_subcommand(create_set_overlay_command());
    cmd_set.add_subcommand(create_set_fps_command());
    cmd_set.add_subcommand(create_set_cpu_command());
    root.add_subcommand(std::move(cmd_set));

    return root;
}

int main(int argc, char **argv) {
    auto cli = build_cli_tree();
    return cli.execute(argc, argv, 1);
}
