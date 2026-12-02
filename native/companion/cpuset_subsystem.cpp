#include "cpuset_subsystem.hpp"
#include "../config.hpp"
#include "../sys_utils.hpp"

#include <cstring>
#include <fstream>
#include <sys/stat.h>

#if defined(__ANDROID__)
#include <android/log.h>
#define TAG "ZygiskThrottlerCpuset"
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

bool CpusetSubsystem::write_file(const std::string &path, const std::string &content) {
    return sys_utils::write_sysfs_file(path, content);
}

std::string CpusetSubsystem::read_file(const std::string &path) {
    std::ifstream ifs(path);
    if (!ifs.is_open())
        return "";
    std::string line;
    std::getline(ifs, line);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
    }
    return line;
}

bool CpusetSubsystem::init() {
    struct stat st;
    if (stat(root_path_.c_str(), &st) != 0) {
        LOGW("%s not available on this device", root_path_.c_str());
        available_ = false;
        return false;
    }

    if (!sys_utils::ensure_sysfs_dir(base_path_)) {
        LOGE("failed to create cpuset dir: %s", base_path_.c_str());
        available_ = false;
        return false;
    }

    // initialize mems and cpus from root cpuset if needed
    std::string root_mems = read_file(root_path_ + "/mems");
    if (!root_mems.empty()) {
        write_file(base_path_ + "/mems", root_mems);
    } else {
        write_file(base_path_ + "/mems", "0");
    }

    std::string root_cpus = read_file(root_path_ + "/cpus");
    if (!root_cpus.empty()) {
        write_file(base_path_ + "/cpus", root_cpus);
    }

    available_ = true;
    LOGI("cpuset subsystem initialized at %s", base_path_.c_str());
    return true;
}

bool CpusetSubsystem::apply_to_process(int pid, const AppConfig &config) {
    if (!available_) {
        return true;
    }
    if (!config.affinity.enabled) {
        // leave process in Android's native cpuset when affinity pinning is disabled
        return true;
    }

    const std::string &pkg = config.package_name;
    std::string app_dir = base_path_ + "/" + pkg;
    if (!sys_utils::ensure_sysfs_dir(app_dir)) {
        LOGE("failed to create app cpuset dir: %s", app_dir.c_str());
        return false;
    }

    // copy parent mems to prevent ENOSPC when attaching tasks
    std::string mems = read_file(app_dir + "/mems");
    if (mems.empty()) {
        mems = read_file(base_path_ + "/mems");
        if (mems.empty())
            mems = read_file(root_path_ + "/mems");
        if (mems.empty())
            mems = "0";
        if (!write_file(app_dir + "/mems", mems)) {
            LOGE("failed to write cpuset mems for %s", pkg.c_str());
            return false;
        }
    }

    // convert bitmask (including hex masks like 0x0F) into Linux cpuset list syntax
    uint64_t mask = config.affinity.mask;
    if (mask == 0 && config.affinity.cores_str[0] != '\0') {
        mask = parse_cores_mask(config.affinity.cores_str);
    }
    std::string cpu_list = format_cores_list(mask);
    if (cpu_list.empty()) {
        LOGW("empty or invalid cpu mask for %s (raw='%s')", pkg.c_str(), config.affinity.cores_str);
        return false;
    }
    if (!write_file(app_dir + "/cpus", cpu_list)) {
        LOGE("failed to write cpuset cpus '%s' for %s", cpu_list.c_str(), pkg.c_str());
        return false;
    }

    std::string pid_str = std::to_string(pid);
    bool attached = write_file(app_dir + "/cgroup.procs", pid_str) ||
                    write_file(app_dir + "/tasks", pid_str);
    if (!attached) {
        LOGE("failed to attach pid %d to cpuset %s", pid, app_dir.c_str());
        return false;
    }

    LOGI("cpuset applied for pid %d (%s) with cores: %s", pid, pkg.c_str(), cpu_list.c_str());
    return true;
}

bool CpusetSubsystem::unthrottle_process(int pid, const std::string &pkg) {
    (void)pkg;
    if (!available_) {
        return true;
    }

    // move process back to root cpuset containing all online cores
    std::string pid_str = std::to_string(pid);
    if (!write_file(root_path_ + "/cgroup.procs", pid_str)) {
        write_file(root_path_ + "/tasks", pid_str);
    }

    LOGI("unthrottled pid %d from cpuset (restored to root cpuset)", pid);
    return true;
}

bool is_cpuset_content_attached(const char *cpuset_content, const std::string &pkg) {
    if (!cpuset_content || pkg.empty())
        return false;

    std::string view(cpuset_content);
    while (!view.empty() && (view.back() == '\n' || view.back() == '\r' || view.back() == ' ')) {
        view.pop_back();
    }
    return view == ("/zygisk_throttler/" + pkg);
}

} // namespace throttler
