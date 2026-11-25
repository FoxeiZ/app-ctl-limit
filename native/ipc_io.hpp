#ifndef ZYGISK_THROTTLER_IPC_IO_HPP
#define ZYGISK_THROTTLER_IPC_IO_HPP

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <unistd.h>

namespace throttler {

inline bool read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    size_t total = 0;
    while (total < len) {
        ssize_t n = read(fd, p + total, len - total);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        total += static_cast<size_t>(n);
    }
    return true;
}

inline bool write_exact(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t total = 0;
    while (total < len) {
        ssize_t n = write(fd, p + total, len - total);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        total += static_cast<size_t>(n);
    }
    return true;
}

} // namespace throttler

#endif
