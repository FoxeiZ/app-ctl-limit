#include "../companion/cgroup_subsystem.hpp"
#include "../companion/cpuset_subsystem.hpp"
#include "../config.hpp"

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
        << "  list                                  List all configured app "
           "throttling profiles\n"
        << "  get <package>                         Get configuration for a "
           "specific package\n"
        << "  set <package> [options]               Add or update configuration "
           "for a package\n"
        << "  remove <package>                      Remove configuration for a "
           "package\n"
        << "  status                                Show cgroup status and "
           "active throttled processes\n"
        << "\nOptions for 'set':\n"
        << "  --fps <n>                             Set target frame rate (e.g. "
           "45)\n"
        << "  --cores <range|mask>                  Set CPU core affinity (e.g. "
           "0-3 or 0x0F)\n"
        << "  --quota <percent>                     Set CPU quota utilization "
           "percentage (e.g. 70)\n"
        << "  --enable <fps|affinity|quota>         Enable a specific subsystem\n"
        << "  --disable <fps|affinity|quota>        Disable a specific "
           "subsystem\n";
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
    std::cout << std::left << std::setw(32) << "PACKAGE" << std::setw(12) << "FPS"
              << std::setw(14) << "CORES" << std::setw(12) << "QUOTA (%)"
              << std::setw(14) << "QUOTA (us)" << "\n";
    std::cout << std::string(84, '-') << "\n";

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

        std::cout << std::left << std::setw(32) << app.package_name << std::setw(12)
                  << fps_str << std::setw(14) << cores_str << std::setw(12)
                  << quota_str << std::setw(14) << us_str << "\n";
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
              << "\n";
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

static void apply_live_updates(const std::string &pkg, const AppConfig &cfg) {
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

        // live update fps limiter via real-time signal
        union sigval val;
        val.sival_int = cfg.fps_limit.enabled ? static_cast<int>(cfg.fps_limit.target_fps) : 0;
        int sig = get_fps_signal();
        if (sigqueue(pid, sig, val) == 0) {
            std::cout << "live updated FPS limit to "
                      << (cfg.fps_limit.enabled ? (std::to_string(cfg.fps_limit.target_fps) + " fps") : "disabled")
                      << " for PID " << pid << " (" << pkg << ")\n";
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
        } else if (arg == "--enable" && i + 1 < argc) {
            std::string sub = argv[++i];
            if (sub == "fps")
                cfg.fps_limit.enabled = true;
            else if (sub == "affinity")
                cfg.affinity.enabled = true;
            else if (sub == "quota")
                cfg.cpu_quota.enabled = true;
        } else if (arg == "--disable" && i + 1 < argc) {
            std::string sub = argv[++i];
            if (sub == "fps")
                cfg.fps_limit.enabled = false;
            else if (sub == "affinity")
                cfg.affinity.enabled = false;
            else if (sub == "quota")
                cfg.cpu_quota.enabled = false;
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
