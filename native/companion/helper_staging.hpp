#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace throttler {

// locate libshadowhook_nothing.so in enabled, non-removed modules, preferring zygisk_throttler
bool find_shadowhook_helper(const char *modules_dir, bool is_64bit, char *out, size_t out_size);

// return true when dst is missing, empty, or differs in size or modification timestamp from src
bool helper_needs_refresh(const char *src_path, const char *dst_path);

// stage libshadowhook_nothing.so into the target app code_cache
bool ensure_shadowhook_helper_with_roots(const char *modules_dir,
                                       const char *user_root,
                                       const char *legacy_root,
                                       const char *package_name,
                                       int32_t uid,
                                       bool is_64bit);

// choose the staged helper path in code_cache for dlopen redirection
std::string select_shadowhook_helper_path(const char *user_path,
                                          const char *legacy_path);

} // namespace throttler
