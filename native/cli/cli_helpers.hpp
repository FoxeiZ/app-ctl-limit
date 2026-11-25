#ifndef ZYGISK_THROTTLER_CLI_HELPERS_HPP
#define ZYGISK_THROTTLER_CLI_HELPERS_HPP

#include "../config.hpp"
#include "command.hpp"
#include "live_sync.hpp"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <sys/stat.h>

namespace throttler::cli {

inline bool parse_long_arg(const std::string &str, long &out) {
    if (str.empty())
        return false;
    errno = 0;
    char *end = nullptr;
    long val = strtol(str.c_str(), &end, 10);
    if (errno != 0 || end == str.c_str() || *end != '\0')
        return false;
    out = val;
    return true;
}

inline bool parse_ulong_arg(const std::string &str, unsigned long &out) {
    if (str.empty() || str[0] == '-')
        return false;
    errno = 0;
    char *end = nullptr;
    unsigned long val = strtoul(str.c_str(), &end, 10);
    if (errno != 0 || end == str.c_str() || *end != '\0')
        return false;
    out = val;
    return true;
}

inline bool parse_float_arg(const std::string &str, float &out) {
    if (str.empty())
        return false;
    errno = 0;
    char *end = nullptr;
    float val = strtof(str.c_str(), &end);
    if (errno != 0 || end == str.c_str() || *end != '\0' || !std::isfinite(val))
        return false;
    out = val;
    return true;
}

inline std::string format_hex_mask(uint64_t mask) {
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(mask));
    return std::string(buf);
}

inline std::optional<std::string> resolve_package(const ParsedArgs &args) {
    auto pkg_opt = args.package();
    if (pkg_opt.has_value()) {
        return pkg_opt;
    }
    if (!args.positionals().empty()) {
        return args.positionals().front();
    }
    return std::nullopt;
}

template <typename ViewerFn>
int with_query_config(const ParsedArgs &args, ViewerFn &&viewer) {
    auto &mgr = ConfigManager::instance();
    if (!mgr.load_from_file()) {
        std::cerr << "error: unable to load configuration\n";
        return 1;
    }

    auto pkg_opt = resolve_package(args);
    AppConfig app;
    std::string target_label = "Global Defaults";

    if (pkg_opt.has_value()) {
        target_label = pkg_opt.value();
        auto found = mgr.find_app_config(target_label);
        if (found.has_value()) {
            app = found.value();
        } else {
            app = mgr.get_defaults();
            std::cerr << "package '" << target_label << "' is not configured (showing defaults)\n";
        }
    } else {
        app = mgr.get_defaults();
    }

    return viewer(app, target_label);
}

template <typename MutatorFn>
int with_edit_config(const ParsedArgs &args, const char *subsystem_label,
                     bool trigger_live_sync, MutatorFn &&mutator) {
    auto &mgr = ConfigManager::instance();
    struct stat cfg_st;
    bool config_exists = (stat(DEFAULT_CONFIG_PATH, &cfg_st) == 0);
    if (!mgr.load_from_file() && config_exists) {
        std::cerr << "error: existing config at " << DEFAULT_CONFIG_PATH
                  << " could not be loaded or parsed; aborting to avoid overwriting\n";
        return 1;
    }

    auto pkg_opt = resolve_package(args);
    bool is_app = pkg_opt.has_value();
    AppConfig cfg;

    if (is_app) {
        std::string pkg = pkg_opt.value();
        auto existing = mgr.find_app_config(pkg);
        if (existing.has_value()) {
            cfg = existing.value();
        } else {
            cfg = mgr.get_defaults();
            cfg.package_name = pkg;
        }
    } else {
        cfg = mgr.get_defaults();
    }

    int rc = mutator(cfg);
    if (rc != 0)
        return rc;

    if (is_app) {
        mgr.set_app_config(cfg);
        if (mgr.save_to_file()) {
            std::cout << "successfully saved " << subsystem_label << " config for " << cfg.package_name << "\n";
            if (trigger_live_sync) {
                apply_live_updates(cfg.package_name, cfg);
            }
            return 0;
        }
    } else {
        mgr.set_defaults(cfg);
        if (mgr.save_to_file()) {
            std::cout << "successfully saved global defaults for " << subsystem_label << "\n";
            return 0;
        }
    }

    std::cerr << "error: failed to write config file\n";
    return 1;
}

} // namespace throttler::cli

#endif
