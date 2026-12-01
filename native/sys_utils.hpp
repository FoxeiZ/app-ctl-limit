#ifndef ZYGISK_THROTTLER_SYS_UTILS_HPP
#define ZYGISK_THROTTLER_SYS_UTILS_HPP

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#else
#include <sched.h>
#include <time.h>
#include <unistd.h>
#endif

namespace throttler::sys_utils {

#if !defined(_WIN32)
inline uint64_t get_monotonic_ns() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

inline void fill_cpu_set(uint64_t mask, cpu_set_t &out) {
    CPU_ZERO(&out);
    for (int i = 0; i < 64; ++i) {
        if ((mask & (1ULL << static_cast<unsigned int>(i))) != 0) {
            CPU_SET(i, &out);
        }
    }
}
#endif

inline bool write_sysfs_file(const std::string &path, const std::string &content) {
#if defined(_WIN32)
    int fd = _open(path.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd < 0)
        return false;
    size_t total = 0;
    const size_t len = content.length();
    bool ok = true;
    while (total < len) {
        int w = _write(fd, content.data() + total, static_cast<unsigned int>(len - total));
        if (w <= 0) {
            ok = false;
            break;
        }
        total += static_cast<size_t>(w);
    }
    _close(fd);
    return ok;
#else
#if defined(__ANDROID__)
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
#else
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
#endif
    if (fd < 0)
        return false;
    size_t total = 0;
    const size_t len = content.length();
    bool ok = true;
    while (total < len) {
        ssize_t w = write(fd, content.data() + total, len - total);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (w == 0) {
            ok = false;
            break;
        }
        total += static_cast<size_t>(w);
    }
    close(fd);
    return ok;
#endif
}

inline bool ensure_sysfs_dir(const std::string &dir_path) {
#if defined(_WIN32)
    if (_mkdir(dir_path.c_str()) == 0)
        return true;
    if (errno == EEXIST) {
        struct _stat64 st {};
        return _stat64(dir_path.c_str(), &st) == 0 && ((st.st_mode & _S_IFDIR) != 0);
    }
    return false;
#else
    if (mkdir(dir_path.c_str(), 0755) == 0)
        return true;
    if (errno == EEXIST) {
        struct stat st {};
        return stat(dir_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    return false;
#endif
}

} // namespace throttler::sys_utils

#endif
