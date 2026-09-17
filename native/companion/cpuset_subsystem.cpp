#include "cpuset_subsystem.hpp"

#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <android/log.h>

#define TAG "ZygiskThrottlerCpuset"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

bool CpusetSubsystem::write_file(const std::string &path, const std::string &content) {
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t written = write(fd, content.c_str(), content.length());
    close(fd);
    return written == static_cast<ssize_t>(content.length());
}

std::string CpusetSubsystem::read_file(const std::string &path) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "";
    char buf[64] = {0};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return "";
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
    return std::string(buf);
}

bool CpusetSubsystem::init() {
    struct stat st;
    if (stat("/dev/cpuset", &st) != 0) {
        LOGW("/dev/cpuset not available on this device");
        available_ = false;
        return false;
    }

    if (stat(base_path_.c_str(), &st) != 0) {
        if (mkdir(base_path_.c_str(), 0755) != 0) {
            LOGE("failed to create cpuset dir: %s", base_path_.c_str());
            available_ = false;
            return false;
        }
    }

    // initialize mems and cpus from root cpuset if needed
    std::string root_mems = read_file("/dev/cpuset/mems");
    if (!root_mems.empty()) {
        write_file(base_path_ + "/mems", root_mems);
    } else {
        write_file(base_path_ + "/mems", "0");
    }

    std::string root_cpus = read_file("/dev/cpuset/cpus");
    if (!root_cpus.empty()) {
        write_file(base_path_ + "/cpus", root_cpus);
    }

    available_ = true;
    LOGI("cpuset subsystem initialized at %s", base_path_.c_str());
    return true;
}

bool CpusetSubsystem::apply_to_process(int pid, const AppConfig &config) {
    if (!available_ || !config.affinity.enabled) {
        return true;
    }

    const char *cores = config.affinity.cores_str;
    if (strlen(cores) > 0) {
        write_file(base_path_ + "/cpus", cores);
    }

    std::string pid_str = std::to_string(pid);
    if (!write_file(base_path_ + "/cgroup.procs", pid_str)) {
        write_file(base_path_ + "/tasks", pid_str);
    }

    LOGI("cpuset applied for pid %d with cores: %s", pid, cores);
    return true;
}

} // namespace throttler
