#include "cgroup_subsystem.hpp"

#include <algorithm>
#include <android/log.h>
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#define TAG "ZygiskThrottlerCgroup"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

bool CgroupSubsystem::write_file(const std::string &path, const std::string &content) {
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        LOGW("failed to open for write: %s", path.c_str());
        return false;
    }
    ssize_t written = write(fd, content.c_str(), content.length());
    close(fd);
    return written == static_cast<ssize_t>(content.length());
}

static bool create_dir_if_missing(const std::string &dir_path) {
    if (mkdir(dir_path.c_str(), 0755) == 0) {
        return true;
    }
    if (errno == EEXIST) {
        struct stat st;
        return stat(dir_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    return false;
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
    if (stat("/sys/fs/cgroup/cgroup.controllers", &st) == 0) {
        std::ifstream f("/sys/fs/cgroup/cgroup.controllers");
        std::string controllers;
        if (f.is_open()) {
            std::getline(f, controllers);
        }
        if (has_exact_controller_token(controllers, "cpu")) {
            is_v2_ = true;
            base_path_ = "/sys/fs/cgroup/zygisk_throttler";
            LOGI("cgroup v2 detected at /sys/fs/cgroup");
            return true;
        }
    }

    // fallback to cgroup v1
    if (stat("/dev/cpuctl", &st) == 0) {
        is_v2_ = false;
        base_path_ = "/dev/cpuctl/zygisk_throttler";
        LOGI("cgroup v1 detected at /dev/cpuctl");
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
        bool v2_ok = write_file("/sys/fs/cgroup/cgroup.subtree_control", "+cpu") &&
                     create_dir_if_missing(base_path_) &&
                     write_file(base_path_ + "/cgroup.subtree_control", "+cpu");
        if (!v2_ok) {
            struct stat st;
            if (stat("/dev/cpuctl", &st) == 0) {
                LOGW("cgroup v2 cpu subtree setup failed; falling back to cgroup v1 /dev/cpuctl");
                is_v2_ = false;
                base_path_ = "/dev/cpuctl/zygisk_throttler";
            } else {
                LOGE("cgroup v2 initialization failed and /dev/cpuctl unavailable");
                return false;
            }
        }
    }

    if (!is_v2_ && !create_dir_if_missing(base_path_)) {
        LOGE("failed to create cgroup v1 base directory: %s", base_path_.c_str());
        return false;
    }

    return true;
}

bool CgroupSubsystem::setup_v2_hierarchy(const std::string &pkg, uint32_t quota_us, uint32_t period_us) {
    std::string app_dir = base_path_ + "/" + pkg;
    if (!create_dir_if_missing(app_dir)) {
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
    if (!create_dir_if_missing(app_dir)) {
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
        write_file("/sys/fs/cgroup/cgroup.procs", pid_str);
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
        if (!write_file("/dev/cpuctl/cgroup.procs", pid_str)) {
            write_file("/dev/cpuctl/tasks", pid_str);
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

} // namespace throttler
