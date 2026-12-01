#include "live_sync.hpp"
#include "../companion/cgroup_subsystem.hpp"
#include "../companion/cpuset_subsystem.hpp"
#include "../config.hpp"
#include "../sys_utils.hpp"
#include "../thirdparty/cJSON/cJSON.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <set>
#include <signal.h>
#include <sstream>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace throttler::cli {

static bool process_catches_signal(int pid, int sig) {
    if (sig <= 0 || sig > 64)
        return false;

    std::string status_path = "/proc/" + std::to_string(pid) + "/status";
    std::ifstream ifs(status_path);
    if (!ifs.is_open())
        return false;

    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind("SigCgt:", 0) == 0) {
            const char *hex = line.c_str() + 7;
            while (*hex == ' ' || *hex == '\t')
                ++hex;
            char *end = nullptr;
            unsigned long long mask = strtoull(hex, &end, 16);
            if (end == hex)
                return false;
            return (mask & (1ULL << static_cast<unsigned int>(sig - 1))) != 0;
        }
    }
    return false;
}

std::vector<int> find_running_pids(const std::string &pkg) {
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
            if (n >= pkg.length() && strncmp(buf, pkg.c_str(), pkg.length()) == 0) {
                char boundary = buf[pkg.length()];
                if (boundary == '\0' || boundary == ':') {
                    pids.push_back(static_cast<int>(pid));
                }
            }
        }
    }
    closedir(dir);
    return pids;
}

void apply_threads_affinity(int pid, const cpu_set_t *set) {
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

void reset_threads_affinity(int pid) {
    cpu_set_t all_cpus;
    sys_utils::fill_cpu_set(~0ULL, all_cpus);
    apply_threads_affinity(pid, &all_cpus);
}

static int read_process_uid(int pid) {
    std::string status_path = "/proc/" + std::to_string(pid) + "/status";
    std::ifstream ifs(status_path);
    if (!ifs.is_open())
        return -1;
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind("Uid:", 0) == 0) {
            std::istringstream iss(line.substr(4));
            int uid = -1;
            if (iss >> uid)
                return uid;
        }
    }
    return -1;
}

static std::atomic<uint64_t> s_cache_tmp_seq { 0 };

static void write_cache_file_to_dir(const std::string &cache_dir, const char *json_txt) {
    struct stat st;
    if (stat(cache_dir.c_str(), &st) != 0) {
        return;
    }

    const uint64_t seq = s_cache_tmp_seq.fetch_add(1, std::memory_order_relaxed);
    std::string file_path = cache_dir + "/throttler_overlay.json";
    std::string tmp_path = file_path + ".tmp." + std::to_string(getpid()) + "." + std::to_string(seq);

    FILE *fp = fopen(tmp_path.c_str(), "w");
    if (!fp) {
        return;
    }
    bool write_ok = (fputs(json_txt, fp) != EOF) && (fflush(fp) == 0) && (fsync(fileno(fp)) == 0);
    if (fclose(fp) != 0) {
        write_ok = false;
    }
    if (!write_ok) {
        remove(tmp_path.c_str());
        return;
    }

    chown(tmp_path.c_str(), st.st_uid, st.st_gid);
    chmod(tmp_path.c_str(), 0644);

    // copy SELinux context from cache_dir so MCS categories match the target app domain
    char selinux_ctx[256] = { 0 };
    ssize_t ctx_len = getxattr(cache_dir.c_str(), "security.selinux", selinux_ctx, sizeof(selinux_ctx) - 1);
    if (ctx_len > 0) {
        setxattr(tmp_path.c_str(), "security.selinux", selinux_ctx, static_cast<size_t>(ctx_len), 0);
    }

    if (rename(tmp_path.c_str(), file_path.c_str()) != 0) {
        remove(tmp_path.c_str());
    }
}

void sync_overlay_cache_file(const std::string &pkg, const OverlayConfig &overlay,
                             const ResolutionConfig *resolution) {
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

    if (resolution) {
        cJSON *res_obj = cJSON_CreateObject();
        cJSON_AddBoolToObject(res_obj, "enabled", resolution->enabled);
        cJSON_AddNumberToObject(res_obj, "scale", resolution->scale);
        cJSON_AddNumberToObject(res_obj, "fixed_width", resolution->fixed_width);
        cJSON_AddNumberToObject(res_obj, "fixed_height", resolution->fixed_height);
        cJSON_AddStringToObject(res_obj, "mode", resolution_mode_to_str(resolution->mode));
        cJSON_AddItemToObject(root, "resolution", res_obj);
    }

    char *json_txt = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json_txt) {
        return;
    }

    // write to every active Android user profile running this package (plus user 0 fallback)
    std::set<uint32_t> user_ids;
    for (int pid : find_running_pids(pkg)) {
        int uid = read_process_uid(pid);
        if (uid >= 0) {
            user_ids.insert(static_cast<uint32_t>(uid) / 100000U);
        }
    }
    if (user_ids.empty()) {
        user_ids.insert(0);
    }

    const std::string base_pkg = base_package_name(pkg.c_str());
    if (!base_pkg.empty()) {
        for (uint32_t user_id : user_ids) {
            std::string user_cache = "/data/user/" + std::to_string(user_id) + "/" + base_pkg + "/cache";
            struct stat st;
            if (stat(user_cache.c_str(), &st) == 0) {
                write_cache_file_to_dir(user_cache, json_txt);
            } else if (user_id == 0) {
                write_cache_file_to_dir("/data/data/" + base_pkg + "/cache", json_txt);
            }
        }
    }

    free(json_txt);
}

void apply_live_updates(const std::string &pkg, const AppConfig &cfg) {
    sync_overlay_cache_file(pkg, cfg.overlay, &cfg.resolution);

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
            uint64_t mask = cfg.affinity.mask;
            if (mask == 0 && cfg.affinity.cores_str[0] != '\0') {
                mask = parse_cores_mask(cfg.affinity.cores_str);
            }
            if (mask != 0) {
                cpu_set_t cs;
                sys_utils::fill_cpu_set(mask, cs);
                apply_threads_affinity(pid, &cs);
            }
        } else {
            if (cpuset.unthrottle_process(pid, pkg)) {
                std::cout << "live unthrottled cpuset affinity for PID " << pid << " (" << pkg << ")\n";
            }
            reset_threads_affinity(pid);
        }

        // live update fps limiter and overlay via real-time signal only if the process catches it
        int sig = get_fps_signal();
        if (!process_catches_signal(pid, sig)) {
            std::cout << "note: PID " << pid << " (" << pkg
                      << ") does not catch live-update signal; restart the app to apply in-process hooks\n";
            continue;
        }

        union sigval val;
        val.sival_int = cfg.fps_limit.enabled ? static_cast<int>(cfg.fps_limit.target_fps) : 0;
        if (sigqueue(pid, sig, val) == 0) {
            std::cout << "live updated FPS limit to "
                      << (cfg.fps_limit.enabled ? (std::to_string(cfg.fps_limit.target_fps) + " fps") : "disabled")
                      << " and synced overlay for PID " << pid << " (" << pkg << ")\n";
        } else {
            std::cerr << "warning: sigqueue failed for PID " << pid << ": " << strerror(errno) << "\n";
        }
    }
}

void unthrottle_live_app(const std::string &pkg) {
    OverlayConfig disabled_overlay;
    disabled_overlay.enabled = false;
    ResolutionConfig disabled_res;
    disabled_res.enabled = false;
    disabled_res.scale = 1.0f;
    sync_overlay_cache_file(pkg, disabled_overlay, &disabled_res);

    std::vector<int> pids = find_running_pids(pkg);
    if (pids.empty())
        return;

    CgroupSubsystem cgroup;
    cgroup.init();

    CpusetSubsystem cpuset;
    cpuset.init();

    int sig = get_fps_signal();
    for (int pid : pids) {
        cgroup.unthrottle_process(pid, pkg);
        cpuset.unthrottle_process(pid, pkg);
        reset_threads_affinity(pid);

        if (process_catches_signal(pid, sig)) {
            union sigval val;
            val.sival_int = 0;
            sigqueue(pid, sig, val);
        }
    }
}

} // namespace throttler::cli
