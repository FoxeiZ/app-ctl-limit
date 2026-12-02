#include "cgroup_subsystem.hpp"
#include "../sys_utils.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

#if defined(__ANDROID__)
#include <android/log.h>
#define TAG "ZygiskThrottlerCgroup"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#else
#define LOGD(...) ((void)0)
#define LOGI(...) ((void)0)
#define LOGW(...) ((void)0)
#define LOGE(...) ((void)0)
#endif

namespace throttler {

bool CgroupSubsystem::write_file(const std::string &path, const std::string &content) {
    if (!sys_utils::write_sysfs_file(path, content)) {
        LOGW("failed to write sysfs file: %s", path.c_str());
        return false;
    }
    return true;
}

static bool has_exact_controller_token(const std::string &controllers, const char *target) {
    std::istringstream iss(controllers);
    std::string tok;
    while (iss >> tok) {
        if (tok == target) {
            return true;
        }
    }
    return false;
}

bool CgroupSubsystem::detect_cgroup_version() {
    struct stat st;
    // check cgroup v2 root and verify exact "cpu" controller token (avoid matching "cpuset"/"cpuacct")
    std::string v2_controllers = v2_root_ + "/cgroup.controllers";
    if (stat(v2_controllers.c_str(), &st) == 0) {
        std::ifstream f(v2_controllers);
        std::string controllers;
        if (f.is_open()) {
            std::getline(f, controllers);
        }
        if (has_exact_controller_token(controllers, "cpu")) {
            is_v2_ = true;
            base_path_ = v2_root_ + "/zygisk_throttler";
            LOGI("cgroup v2 detected at %s", v2_root_.c_str());
            return true;
        }
    }

    // fallback to cgroup v1
    if (stat(v1_root_.c_str(), &st) == 0) {
        is_v2_ = false;
        base_path_ = v1_root_ + "/zygisk_throttler";
        LOGI("cgroup v1 detected at %s", v1_root_.c_str());
        return true;
    }

    LOGE("neither cgroup v2 nor v1 cpuctl found");
    return false;
}

bool CgroupSubsystem::init() {
    if (!detect_cgroup_version()) {
        return false;
    }

    if (is_v2_) {
        bool v2_ok = write_file(v2_root_ + "/cgroup.subtree_control", "+cpu") &&
                     sys_utils::ensure_sysfs_dir(base_path_) &&
                     write_file(base_path_ + "/cgroup.subtree_control", "+cpu");
        if (!v2_ok) {
            struct stat st;
            if (stat(v1_root_.c_str(), &st) == 0) {
                LOGW("cgroup v2 cpu subtree setup failed; falling back to cgroup v1 %s", v1_root_.c_str());
                is_v2_ = false;
                base_path_ = v1_root_ + "/zygisk_throttler";
            } else {
                LOGE("cgroup v2 initialization failed and %s unavailable", v1_root_.c_str());
                return false;
            }
        }
    }

    if (!is_v2_ && !sys_utils::ensure_sysfs_dir(base_path_)) {
        LOGE("failed to create cgroup v1 base directory: %s", base_path_.c_str());
        return false;
    }

    return true;
}

bool CgroupSubsystem::setup_v2_hierarchy(const std::string &pkg, uint32_t quota_us, uint32_t period_us) {
    std::string app_dir = base_path_ + "/" + pkg;
    if (!sys_utils::ensure_sysfs_dir(app_dir)) {
        LOGE("failed to create cgroup v2 directory: %s", app_dir.c_str());
        return false;
    }

    // format: "<quota_us> <period_us>"
    std::string max_val = std::to_string(quota_us) + " " + std::to_string(period_us);
    std::string max_path = app_dir + "/cpu.max";
    if (!write_file(max_path, max_val)) {
        LOGE("failed to write %s to %s", max_val.c_str(), max_path.c_str());
        return false;
    }

    LOGI("cgroup v2 configured for %s: cpu.max=%s", pkg.c_str(), max_val.c_str());
    return true;
}

bool CgroupSubsystem::setup_v1_hierarchy(const std::string &pkg, uint32_t quota_us, uint32_t period_us,
                                         uint32_t utilization_percent) {
    std::string app_dir = base_path_ + "/" + pkg;
    if (!sys_utils::ensure_sysfs_dir(app_dir)) {
        LOGE("failed to create cgroup v1 directory: %s", app_dir.c_str());
        return false;
    }

    uint64_t clamped_pct = std::clamp<uint64_t>(utilization_percent, 1ULL, 100ULL);
    uint64_t shares = std::clamp<uint64_t>((1024ULL * clamped_pct) / 100ULL, 2ULL, 1024ULL);
    bool shares_ok = write_file(app_dir + "/cpu.shares", std::to_string(shares));

    std::string period_path = app_dir + "/cpu.cfs_period_us";
    std::string quota_path = app_dir + "/cpu.cfs_quota_us";
    struct stat st;
    bool has_cfs_bandwidth = (stat(period_path.c_str(), &st) == 0 && stat(quota_path.c_str(), &st) == 0);
    if (!has_cfs_bandwidth) {
        if (!shares_ok) {
            LOGE("kernel lacks CONFIG_CFS_BANDWIDTH and cpu.shares write failed for %s", pkg.c_str());
            return false;
        }
        LOGW("kernel lacks CONFIG_CFS_BANDWIDTH; applied cpu.shares=%llu fallback for %s",
             static_cast<unsigned long long>(shares), pkg.c_str());
        return true;
    }

    bool period_ok = write_file(period_path, std::to_string(period_us));
    bool quota_ok = write_file(quota_path, std::to_string(quota_us));
    if (!period_ok || !quota_ok) {
        LOGE("failed to write cgroup v1 cfs quota/period for %s", pkg.c_str());
        return false;
    }

    LOGI("cgroup v1 configured for %s: quota=%u period=%u shares=%llu",
         pkg.c_str(), quota_us, period_us, static_cast<unsigned long long>(shares));
    return true;
}

bool CgroupSubsystem::attach_pid(const std::string &pkg, int pid) {
    std::string app_dir = base_path_ + "/" + pkg;
    std::string pid_str = std::to_string(pid);
    std::string target_file = app_dir + "/cgroup.procs";
    if (!write_file(target_file, pid_str)) {
        if (!is_v2_) {
            target_file = app_dir + "/tasks";
            if (write_file(target_file, pid_str)) {
                LOGI("attached pid %d to %s", pid, target_file.c_str());
                return true;
            }
        }
        LOGE("failed to attach pid %d to %s", pid, target_file.c_str());
        return false;
    }
    LOGI("attached pid %d to %s", pid, target_file.c_str());
    return true;
}

bool CgroupSubsystem::unthrottle_process(int pid, const std::string &pkg) {
    std::string pid_str = std::to_string(pid);
    if (is_v2_) {
        std::string app_dir = base_path_ + "/" + pkg;
        // reset quota to unthrottled maximum
        write_file(app_dir + "/cpu.max", "max 100000");
        // move process back to root cgroup
        write_file(v2_root_ + "/cgroup.procs", pid_str);
    } else {
        std::string app_dir = base_path_ + "/" + pkg;
        // reset cfs quota to unthrottled when supported and restore standard shares
        std::string quota_path = app_dir + "/cpu.cfs_quota_us";
        struct stat st;
        if (stat(quota_path.c_str(), &st) == 0) {
            write_file(quota_path, "-1");
        }
        write_file(app_dir + "/cpu.shares", "1024");
        // move entire thread group back to root cpuctl
        if (!write_file(v1_root_ + "/cgroup.procs", pid_str)) {
            write_file(v1_root_ + "/tasks", pid_str);
        }
    }

    LOGI("unthrottled pid %d from cgroup quota for %s", pid, pkg.c_str());
    return true;
}

bool CgroupSubsystem::apply_to_process(int pid, const AppConfig &config) {
    if (!config.cpu_quota.enabled) {
        // leave process in Android's native cgroup when quota throttling is disabled
        return true;
    }

    const std::string &pkg = config.package_name;
    uint32_t quota = config.cpu_quota.quota_us;
    uint32_t period = config.cpu_quota.period_us;

    bool ok = is_v2_ ? setup_v2_hierarchy(pkg, quota, period)
                     : setup_v1_hierarchy(pkg, quota, period, config.cpu_quota.utilization_percent);
    if (!ok)
        return false;

    return attach_pid(pkg, pid);
}

bool is_cpu_cgroup_content_attached(const char *cgroup_content, const std::string &pkg) {
    if (!cgroup_content || pkg.empty())
        return false;

    const std::string expected = "/zygisk_throttler/" + pkg;
    bool saw_v1_cpu = false;
    bool v1_match = false;
    bool saw_v2 = false;
    bool v2_match = false;

    std::string content(cgroup_content);
    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        if (nl == std::string::npos)
            nl = content.size();

        std::string line = content.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        pos = nl + 1;

        size_t c1 = line.find(':');
        if (c1 == std::string::npos)
            continue;
        size_t c2 = line.find(':', c1 + 1);
        if (c2 == std::string::npos)
            continue;

        std::string controllers = line.substr(c1 + 1, c2 - (c1 + 1));
        std::string path = line.substr(c2 + 1);

        if (controllers.empty()) {
            saw_v2 = true;
            v2_match = (path == expected);
            continue;
        }

        // match exact comma-delimited "cpu" controller token so "cpuset" or "cpuacct" alone does not count
        bool has_cpu = false;
        size_t tok_start = 0;
        while (tok_start <= controllers.size()) {
            size_t comma = controllers.find(',', tok_start);
            if (comma == std::string::npos)
                comma = controllers.size();
            if (controllers.compare(tok_start, comma - tok_start, "cpu") == 0) {
                has_cpu = true;
                break;
            }
            tok_start = comma + 1;
        }
        if (has_cpu) {
            saw_v1_cpu = true;
            v1_match = (path == expected);
        }
    }

    if (saw_v1_cpu)
        return v1_match;
    if (saw_v2)
        return v2_match;
    return false;
}

} // namespace throttler
