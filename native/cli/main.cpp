#include "../companion/cgroup_subsystem.hpp"
#include "../companion/cpuset_subsystem.hpp"
#include "../config.hpp"
#include "../thirdparty/cJSON/cJSON.h"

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

static void print_usage(const char *prog) {
    std::cout
        << "Usage: " << prog << " <command> [options]\n\n"
        << "Commands:\n"
        << "  list                                  List all configured app throttling profiles\n"
        << "  get <package>                         Get configuration for a specific package\n"
        << "  set <package> [options]               Add or update configuration for a package\n"
        << "  remove <package>                      Remove configuration for a package\n"
        << "  status                                Show cgroup status and active throttled processes\n"
        << "\nOptions for 'set':\n"
        << "  --fps <n>                             Set target frame rate (e.g. 45)\n"
        << "  --cores <range|mask>                  Set CPU core affinity (e.g. 0-3 or 0x0F)\n"
        << "  --quota <percent>                     Set CPU quota utilization percentage (e.g. 70)\n"
        << "  --overlay                             Enable FPS overlay\n"
        << "  --no-overlay                          Disable FPS overlay\n"
        << "  --overlay-align <tl|tr|bl|br>         Set overlay alignment (top-left, top-right, bottom-left, bottom-right)\n"
        << "  --overlay-size <small|medium|large>   Set overlay font size\n"
        << "  --overlay-text-color <color>          Set text color (black, white, green, yellow)\n"
        << "  --overlay-bg-color <color>            Set background color (black, white, green, yellow)\n"
        << "  --overlay-border-color <color>        Set border color (black, white, green, yellow)\n"
        << "  --overlay-shadow-color <color>        Set shadow color (black, white, green, yellow)\n"
        << "  --overlay-bg-opacity <0-100>          Set background opacity percentage\n"
        << "  --overlay-border-opacity <0-100>      Set border opacity percentage\n"
        << "  --overlay-shadow-opacity <0-100>      Set shadow opacity percentage\n"
        << "  --overlay-interval <ms>               Set update interval in ms (minimum 100)\n"
        << "  --overlay-template <template>         Set display template (e.g. \"%fps% FPS (%frame_time% ms)\")\n"
        << "  --enable <fps|affinity|quota|overlay> Enable a specific subsystem\n"
        << "  --disable <fps|affinity|quota|overlay> Disable a specific subsystem\n";
}

static void cmd_list() {
    auto &mgr = ConfigManager::instance();
    if (!mgr.load_from_file()) {
        std::cerr << "error: unable to load configuration from "
                  << DEFAULT_CONFIG_PATH << "\n";
        return;
    }

    const auto &cfg = mgr.get_config();
    std::cout << "Total of " << cfg.apps.size() << " app(s) configured\n";
    std::cout << std::left << std::setw(30) << "PACKAGE" << std::setw(10) << "FPS"
              << std::setw(12) << "CORES" << std::setw(12) << "QUOTA (%)"
              << std::setw(12) << "QUOTA (us)" << std::setw(10) << "OVERLAY" << "\n";
    std::cout << std::string(88, '-') << "\n";

    for (const auto &pair : cfg.apps) {
        const auto &app = pair.second;
        std::string fps_str = app.fps_limit.enabled
            ? std::to_string(app.fps_limit.target_fps)
            : "disabled";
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
}

static void cmd_get(const std::string &pkg) {
    auto &mgr = ConfigManager::instance();
    if (!mgr.load_from_file()) {
        std::cerr << "error: unable to load configuration\n";
        return;
    }

    auto app_opt = mgr.find_app_config(pkg);
    if (!app_opt.has_value()) {
        std::cout << "package '" << pkg << "' is not configured\n";
        return;
    }

    const auto &app = app_opt.value();
    std::cout << "Package: " << app.package_name << "\n"
              << "  FPS Limit:   "
              << (app.fps_limit.enabled
                      ? "enabled (" + std::to_string(app.fps_limit.target_fps) + " fps)"
                      : "disabled")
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
                std::cout << "live updated cgroup quota for PID " << pid << " (" << pkg
                          << ")\n";
            }
        } else {
            if (cgroup.unthrottle_process(pid, pkg)) {
                std::cout << "live unthrottled cgroup quota for PID " << pid << " (" << pkg
                          << ")\n";
            }
        }

        if (cfg.affinity.enabled) {
            if (cpuset.apply_to_process(pid, cfg)) {
                std::cout << "live updated cpuset affinity for PID " << pid << " (" << pkg
                          << ")\n";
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
                std::cout << "live unthrottled cpuset affinity for PID " << pid << " (" << pkg
                          << ")\n";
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

static void cmd_set(int argc, char **argv) {
    if (argc < 3) {
        std::cerr << "error: missing package name\n";
        return;
    }

    std::string pkg = argv[2];
    auto &mgr = ConfigManager::instance();
    mgr.load_from_file();

    AppConfig cfg;
    auto existing = mgr.find_app_config(pkg);
    if (existing.has_value()) {
        cfg = existing.value();
    } else {
        cfg = mgr.get_config().defaults;
        cfg.package_name = pkg;
    }

    for (int i = 3; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--fps" && i + 1 < argc) {
            cfg.fps_limit.target_fps = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
            cfg.fps_limit.enabled = true;
        } else if (arg == "--cores" && i + 1 < argc) {
            strncpy(cfg.affinity.cores_str, argv[++i],
                    sizeof(cfg.affinity.cores_str) - 1);
            cfg.affinity.mask = parse_cores_mask(cfg.affinity.cores_str);
            cfg.affinity.enabled = true;
        } else if (arg == "--quota" && i + 1 < argc) {
            cfg.cpu_quota.utilization_percent = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
            cfg.cpu_quota.enabled = true;
        } else if (arg == "--overlay") {
            cfg.overlay.enabled = true;
        } else if (arg == "--no-overlay") {
            cfg.overlay.enabled = false;
        } else if (arg == "--overlay-align" && i + 1 < argc) {
            cfg.overlay.alignment = str_to_overlay_alignment(argv[++i]);
            cfg.overlay.enabled = true;
        } else if (arg == "--overlay-size" && i + 1 < argc) {
            cfg.overlay.font_size = str_to_overlay_font_size(argv[++i]);
            cfg.overlay.enabled = true;
        } else if (arg == "--overlay-text-color" && i + 1 < argc) {
            cfg.overlay.text_color = str_to_overlay_color(argv[++i]);
            cfg.overlay.enabled = true;
        } else if (arg == "--overlay-bg-color" && i + 1 < argc) {
            cfg.overlay.bg_color = str_to_overlay_color(argv[++i]);
            cfg.overlay.enabled = true;
        } else if (arg == "--overlay-border-color" && i + 1 < argc) {
            cfg.overlay.border_color = str_to_overlay_color(argv[++i]);
            cfg.overlay.enabled = true;
        } else if (arg == "--overlay-shadow-color" && i + 1 < argc) {
            cfg.overlay.shadow_color = str_to_overlay_color(argv[++i]);
            cfg.overlay.enabled = true;
        } else if (arg == "--overlay-bg-opacity" && i + 1 < argc) {
            long op = strtol(argv[++i], nullptr, 10);
            cfg.overlay.bg_opacity = static_cast<uint8_t>(std::clamp<long>(op, 0, 100));
            cfg.overlay.enabled = true;
        } else if (arg == "--overlay-border-opacity" && i + 1 < argc) {
            long op = strtol(argv[++i], nullptr, 10);
            cfg.overlay.border_opacity = static_cast<uint8_t>(std::clamp<long>(op, 0, 100));
            cfg.overlay.enabled = true;
        } else if (arg == "--overlay-shadow-opacity" && i + 1 < argc) {
            long op = strtol(argv[++i], nullptr, 10);
            cfg.overlay.shadow_opacity = static_cast<uint8_t>(std::clamp<long>(op, 0, 100));
            cfg.overlay.enabled = true;
        } else if (arg == "--overlay-interval" && i + 1 < argc) {
            unsigned long ms = strtoul(argv[++i], nullptr, 10);
            cfg.overlay.update_interval_ms = static_cast<uint32_t>(std::max<unsigned long>(ms, 100));
            cfg.overlay.enabled = true;
        } else if (arg == "--overlay-template" && i + 1 < argc) {
            strncpy(cfg.overlay.custom_template, argv[++i], sizeof(cfg.overlay.custom_template) - 1);
            cfg.overlay.custom_template[sizeof(cfg.overlay.custom_template) - 1] = '\0';
            cfg.overlay.enabled = true;
        } else if (arg == "--enable" && i + 1 < argc) {
            std::string sub = argv[++i];
            if (sub == "fps")
                cfg.fps_limit.enabled = true;
            else if (sub == "affinity")
                cfg.affinity.enabled = true;
            else if (sub == "quota")
                cfg.cpu_quota.enabled = true;
            else if (sub == "overlay")
                cfg.overlay.enabled = true;
        } else if (arg == "--disable" && i + 1 < argc) {
            std::string sub = argv[++i];
            if (sub == "fps")
                cfg.fps_limit.enabled = false;
            else if (sub == "affinity")
                cfg.affinity.enabled = false;
            else if (sub == "quota")
                cfg.cpu_quota.enabled = false;
            else if (sub == "overlay")
                cfg.overlay.enabled = false;
        }
    }

    int cores = count_mask_cores(cfg.affinity.mask);
    cfg.cpu_quota.quota_us = calculate_quota_us(
        cfg.cpu_quota.period_us, cfg.cpu_quota.utilization_percent, cores);

    mgr.set_app_config(cfg);
    if (mgr.save_to_file()) {
        std::cout << "successfully saved config for " << pkg << "\n";
        apply_live_updates(pkg, cfg);
    } else {
        std::cerr << "error: failed to write config file\n";
    }
}

static void cmd_remove(const std::string &pkg) {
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
        } else {
            std::cerr << "error: failed to save config file\n";
        }
    } else {
        std::cout << "package '" << pkg << "' was not found in config\n";
    }
}

static void cmd_status() {
    CgroupSubsystem cgroup;
    bool cg_ok = cgroup.init();

    std::cout << "=== Zygisk Throttler Status ===\n";
    std::cout << "Cgroup Support:    "
              << (cg_ok ? (cgroup.is_v2() ? "cgroup v2 (/sys/fs/cgroup)"
                                          : "cgroup v1 (/dev/cpuctl)")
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
        std::cout << "Config File:       " << DEFAULT_CONFIG_PATH
                  << " (not found or error)\n";
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    std::string cmd = argv[1];
    if (cmd == "list" || cmd == "ls") {
        cmd_list();
    } else if (cmd == "get" && argc >= 3) {
        cmd_get(argv[2]);
    } else if (cmd == "set") {
        cmd_set(argc, argv);
    } else if (cmd == "remove" || cmd == "rm") {
        if (argc < 3) {
            std::cerr << "error: missing package name\n";
            return 1;
        }
        cmd_remove(argv[2]);
    } else if (cmd == "status") {
        cmd_status();
    } else {
        print_usage(argv[0]);
        return 1;
    }

    return 0;
}
