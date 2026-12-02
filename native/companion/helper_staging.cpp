#include "helper_staging.hpp"
#include "../config.hpp"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>

#if defined(__ANDROID__)
#include <android/log.h>
#define TAG "ZygiskThrottlerCompanion"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#else
#define LOGD(...) ((void)0)
#define LOGI(...) ((void)0)
#define LOGW(...) ((void)0)
#endif

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#include <sys/utime.h>
#include <windows.h>
#else
#include <dirent.h>
#include <sys/xattr.h>
#include <unistd.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

namespace throttler {

namespace {

std::atomic<uint64_t> s_tmp_seq{0};

struct FileMeta {
    int64_t size = 0;
    int64_t mtime_sec = 0;
    int64_t mtime_nsec = 0;
    bool is_dir = false;
    uint32_t uid = 0;
    uint32_t gid = 0;
};

bool is_safe_pkg_component(const char *pkg) {
    if (!pkg || pkg[0] == '\0')
        return false;
    if (strstr(pkg, "..") != nullptr)
        return false;
    for (const char *p = pkg; *p != '\0'; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (c == '/' || c == '\\' || c < 0x20 || c == 0x7F)
            return false;
    }
    return true;
}

bool read_file_meta(const char *path, FileMeta *meta) {
    if (!path || path[0] == '\0' || !meta)
        return false;
#if defined(_WIN32)
    struct _stat64 st{};
    if (_stat64(path, &st) != 0)
        return false;
    meta->size = static_cast<int64_t>(st.st_size);
    meta->mtime_sec = static_cast<int64_t>(st.st_mtime);
    meta->mtime_nsec = 0;
    meta->is_dir = (st.st_mode & _S_IFDIR) != 0;
    meta->uid = 0;
    meta->gid = 0;
    return true;
#else
    struct stat st{};
    if (stat(path, &st) != 0)
        return false;
    meta->size = static_cast<int64_t>(st.st_size);
    meta->mtime_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
    meta->mtime_nsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
    meta->is_dir = S_ISDIR(st.st_mode);
    meta->uid = static_cast<uint32_t>(st.st_uid);
    meta->gid = static_cast<uint32_t>(st.st_gid);
    return true;
#endif
}

bool path_exists(const char *path) {
#if defined(_WIN32)
    return path && _access(path, 0) == 0;
#else
    return path && access(path, F_OK) == 0;
#endif
}

bool is_readable_file(const char *path) {
    FileMeta meta{};
    if (!read_file_meta(path, &meta) || meta.is_dir)
        return false;
#if defined(_WIN32)
    return _access(path, 4) == 0;
#else
    return access(path, R_OK) == 0;
#endif
}

bool is_directory(const char *path) {
    FileMeta meta{};
    return read_file_meta(path, &meta) && meta.is_dir;
}

bool format_path(char *out, size_t out_size, const char *fmt, ...) {
    if (!out || out_size == 0)
        return false;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(out, out_size, fmt, ap);
    va_end(ap);
    return n > 0 && static_cast<size_t>(n) < out_size;
}

bool module_is_active(const char *modules_dir, const char *mod_name) {
    char marker[PATH_MAX];
    if (!format_path(marker, sizeof(marker), "%s/%s/disable", modules_dir, mod_name))
        return false;
    if (path_exists(marker))
        return false;
    if (!format_path(marker, sizeof(marker), "%s/%s/remove", modules_dir, mod_name))
        return false;
    if (path_exists(marker))
        return false;
    return true;
}

bool try_module_helper(const char *modules_dir,
                       const char *mod_name,
                       const char *abi,
                       char *out,
                       size_t out_size) {
    if (!module_is_active(modules_dir, mod_name))
        return false;
    if (format_path(out, out_size, "%s/%s/helper/%s/libshadowhook_nothing.so",
                    modules_dir, mod_name, abi) &&
        is_readable_file(out)) {
        return true;
    }
    if (!format_path(out, out_size, "%s/%s/system/%s/libshadowhook_nothing.so",
                     modules_dir, mod_name, abi)) {
        return false;
    }
    return is_readable_file(out);
}

#if !defined(_WIN32)
bool read_selinux_context(const char *path, char *buf, size_t buf_size, ssize_t *out_len) {
    if (!path || !buf || buf_size == 0 || !out_len)
        return false;
    const ssize_t len = getxattr(path, "security.selinux", buf, buf_size);
    if (len <= 0)
        return false;
    *out_len = len;
    return true;
}

void apply_selinux_and_owner(const char *target,
                             bool apply_owner,
                             uid_t uid,
                             gid_t gid,
                             const char *sectx,
                             ssize_t sectx_len) {
    if (apply_owner && chown(target, uid, gid) != 0)
        LOGW("chown failed on %s: errno=%d", target, errno);
    if (sectx && sectx_len > 0 &&
        setxattr(target, "security.selinux", sectx, static_cast<size_t>(sectx_len), 0) != 0) {
        LOGW("setxattr(security.selinux) failed on %s: errno=%d", target, errno);
    }
}
#endif

bool ensure_code_cache_dir(const char *pkg_dir, const char *code_cache_dir) {
    if (is_directory(code_cache_dir))
        return true;

#if defined(_WIN32)
    return _mkdir(code_cache_dir) == 0 || is_directory(code_cache_dir);
#else
    char cache_dir[PATH_MAX];
    FileMeta ref_meta{};
    bool has_ref = format_path(cache_dir, sizeof(cache_dir), "%s/cache", pkg_dir) &&
                   read_file_meta(cache_dir, &ref_meta) && ref_meta.is_dir;
    const char *ref_path = has_ref ? cache_dir : pkg_dir;
    if (!has_ref)
        has_ref = read_file_meta(pkg_dir, &ref_meta) && ref_meta.is_dir;

    char sectx[256];
    ssize_t sectx_len = 0;
    const bool has_sectx = has_ref && read_selinux_context(ref_path, sectx, sizeof(sectx), &sectx_len);

    if (mkdir(code_cache_dir, 02771) != 0) {
        if (errno == EEXIST && is_directory(code_cache_dir))
            return true;
        return false;
    }

    if (chmod(code_cache_dir, 02771) != 0)
        LOGW("chmod failed on %s: errno=%d", code_cache_dir, errno);
    apply_selinux_and_owner(code_cache_dir,
                            has_ref,
                            static_cast<uid_t>(ref_meta.uid),
                            static_cast<gid_t>(ref_meta.gid),
                            has_sectx ? sectx : nullptr,
                            sectx_len);
    return true;
#endif
}

bool write_all_fd(int fd, const char *buf, size_t len) {
    size_t written = 0;
    while (written < len) {
#if defined(_WIN32)
        const int w = _write(fd, buf + written, static_cast<unsigned int>(len - written));
#else
        const ssize_t w = write(fd, buf + written, len - written);
#endif
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        written += static_cast<size_t>(w);
    }
    return true;
}

bool copy_file_atomic(const char *src, const char *dst, const char *dir_for_context) {
    if (!src || !dst)
        return false;

    const uint64_t seq = s_tmp_seq.fetch_add(1, std::memory_order_relaxed);
    char tmp_path[PATH_MAX];
#if defined(_WIN32)
    const int in_fd = _open(src, _O_RDONLY | _O_BINARY);
    if (in_fd < 0)
        return false;
    struct _stat64 src_st{};
    if (_fstat64(in_fd, &src_st) != 0 || (src_st.st_mode & _S_IFREG) == 0 || src_st.st_size <= 0) {
        _close(in_fd);
        return false;
    }

    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
    if (!format_path(tmp_path, sizeof(tmp_path), "%s.tmp.%lu.%llu",
                     dst, pid, static_cast<unsigned long long>(seq))) {
        _close(in_fd);
        return false;
    }
    const int out_fd = _open(tmp_path, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (out_fd < 0) {
        _close(in_fd);
        return false;
    }
#else
    const int in_fd = open(src, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0)
        return false;
    struct stat src_st{};
    if (fstat(in_fd, &src_st) != 0 || !S_ISREG(src_st.st_mode) || src_st.st_size <= 0) {
        close(in_fd);
        return false;
    }

    const long pid = static_cast<long>(getpid());
    if (!format_path(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%llu",
                     dst, pid, static_cast<unsigned long long>(seq))) {
        close(in_fd);
        return false;
    }
    const int out_fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (out_fd < 0) {
        close(in_fd);
        return false;
    }
#endif

    char buf[8192];
    bool ok = true;
    while (true) {
#if defined(_WIN32)
        const int r = _read(in_fd, buf, sizeof(buf));
#else
        const ssize_t r = read(in_fd, buf, sizeof(buf));
#endif
        if (r == 0)
            break;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (!write_all_fd(out_fd, buf, static_cast<size_t>(r))) {
            ok = false;
            break;
        }
    }

#if defined(_WIN32)
    _close(in_fd);
    if (!ok || _commit(out_fd) != 0)
        ok = false;
    _close(out_fd);
    if (!ok) {
        _unlink(tmp_path);
        return false;
    }
    struct _utimbuf times{};
    times.actime = static_cast<__time64_t>(src_st.st_mtime);
    times.modtime = static_cast<__time64_t>(src_st.st_mtime);
    _utime(tmp_path, &times);
    if (!MoveFileExA(tmp_path, dst, MOVEFILE_REPLACE_EXISTING)) {
        _unlink(tmp_path);
        return false;
    }
    return true;
#else
    close(in_fd);
    if (ok && fsync(out_fd) != 0)
        ok = false;
    if (ok && fchmod(out_fd, 0644) != 0)
        ok = false;
    close(out_fd);
    if (!ok) {
        unlink(tmp_path);
        return false;
    }

    if (dir_for_context) {
        FileMeta dir_meta{};
        const bool has_dir = read_file_meta(dir_for_context, &dir_meta) && dir_meta.is_dir;
        char sectx[256];
        ssize_t sectx_len = 0;
        const bool has_sectx =
            has_dir && read_selinux_context(dir_for_context, sectx, sizeof(sectx), &sectx_len);
        apply_selinux_and_owner(tmp_path,
                                has_dir,
                                static_cast<uid_t>(dir_meta.uid),
                                static_cast<gid_t>(dir_meta.gid),
                                has_sectx ? sectx : nullptr,
                                sectx_len);
    }

    const struct timespec times[2] = {src_st.st_atim, src_st.st_mtim};
    if (utimensat(AT_FDCWD, tmp_path, times, 0) != 0)
        LOGW("utimensat failed on %s: errno=%d", tmp_path, errno);

    if (rename(tmp_path, dst) != 0) {
        unlink(tmp_path);
        return false;
    }
    return true;
#endif
}

bool stage_into_package_dir(const char *src, const char *pkg_dir) {
    if (!is_directory(pkg_dir))
        return false;

    char code_cache_dir[PATH_MAX];
    if (!format_path(code_cache_dir, sizeof(code_cache_dir), "%s/code_cache", pkg_dir))
        return false;

    if (!ensure_code_cache_dir(pkg_dir, code_cache_dir))
        return false;

    char dst[PATH_MAX];
    if (!format_path(dst, sizeof(dst), "%s/libshadowhook_nothing.so", code_cache_dir))
        return false;

    if (!helper_needs_refresh(src, dst))
        return true;

    if (!copy_file_atomic(src, dst, code_cache_dir))
        return false;

    LOGI("staged shadowhook helper: %s", dst);
    return true;
}

} // namespace

bool find_shadowhook_helper(const char *modules_dir, bool is_64bit, char *out, size_t out_size) {
    if (!modules_dir || !out || out_size == 0)
        return false;

    const char *abi = is_64bit ? "lib64" : "lib";
    if (try_module_helper(modules_dir, "zygisk_throttler", abi, out, out_size))
        return true;

#if defined(_WIN32)
    char pattern[PATH_MAX];
    if (!format_path(pattern, sizeof(pattern), "%s/*", modules_dir))
        return false;
    WIN32_FIND_DATAA fd{};
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    bool found = false;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            continue;
        if (fd.cFileName[0] == '.' || strcmp(fd.cFileName, "zygisk_throttler") == 0)
            continue;
        if (try_module_helper(modules_dir, fd.cFileName, abi, out, out_size)) {
            found = true;
            break;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return found;
#else
    DIR *dir = opendir(modules_dir);
    if (!dir)
        return false;

    bool found = false;
    struct dirent *entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_name[0] == '.' || strcmp(entry->d_name, "zygisk_throttler") == 0)
            continue;
        if (try_module_helper(modules_dir, entry->d_name, abi, out, out_size)) {
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
#endif
}

bool helper_needs_refresh(const char *src_path, const char *dst_path) {
    FileMeta src_meta{};
    if (!read_file_meta(src_path, &src_meta) || src_meta.is_dir || src_meta.size <= 0)
        return false;

    FileMeta dst_meta{};
    if (!read_file_meta(dst_path, &dst_meta) || dst_meta.is_dir || dst_meta.size <= 0)
        return true;

    return dst_meta.size != src_meta.size ||
           dst_meta.mtime_sec != src_meta.mtime_sec ||
           dst_meta.mtime_nsec != src_meta.mtime_nsec;
}

bool ensure_shadowhook_helper_with_roots(const char *modules_dir,
                                       const char *user_root,
                                       const char *legacy_root,
                                       const char *package_name,
                                       int32_t uid,
                                       bool is_64bit) {
    char src[PATH_MAX];
    if (!find_shadowhook_helper(modules_dir, is_64bit, src, sizeof(src)))
        return false;

    const std::string pkg = base_package_name(package_name);
    if (!is_safe_pkg_component(pkg.c_str()))
        return false;

    char pkg_dir[PATH_MAX];
    if (user_root && user_root[0] != '\0') {
        const int32_t user = uid >= 0 ? uid / 100000 : 0;
        if (format_path(pkg_dir, sizeof(pkg_dir), "%s/%d/%s", user_root, user, pkg.c_str()) &&
            stage_into_package_dir(src, pkg_dir)) {
            return true;
        }
    }

    if (legacy_root && legacy_root[0] != '\0' &&
        format_path(pkg_dir, sizeof(pkg_dir), "%s/%s", legacy_root, pkg.c_str()) &&
        stage_into_package_dir(src, pkg_dir)) {
        return true;
    }

    return false;
}

std::string select_shadowhook_helper_path(const char *user_path,
                                          const char *legacy_path) {
    if (is_readable_file(user_path))
        return user_path;
    if (is_readable_file(legacy_path))
        return legacy_path;
    return {};
}

} // namespace throttler
