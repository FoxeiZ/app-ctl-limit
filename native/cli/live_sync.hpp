#ifndef ZYGISK_THROTTLER_CLI_LIVE_SYNC_HPP
#define ZYGISK_THROTTLER_CLI_LIVE_SYNC_HPP

#include "../types.hpp"
#include <sched.h>
#include <string>
#include <vector>

namespace throttler::cli {

std::vector<int> find_running_pids(const std::string &pkg);
void apply_threads_affinity(int pid, const cpu_set_t *set);
void reset_threads_affinity(int pid);
void sync_overlay_cache_file(const std::string &pkg, const OverlayConfig &overlay,
                             const ResolutionConfig *resolution = nullptr);
void apply_live_updates(const std::string &pkg, const AppConfig &cfg);
void unthrottle_live_app(const std::string &pkg);

} // namespace throttler::cli

#endif
