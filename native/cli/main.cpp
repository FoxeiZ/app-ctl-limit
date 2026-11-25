#include "../companion/cgroup_subsystem.hpp"
#include "../config.hpp"
#include "cli_helpers.hpp"
#include "command.hpp"
#include "live_sync.hpp"

#include <algorithm>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sys/stat.h>

using namespace throttler;
using namespace throttler::cli;

static int handle_list(const ParsedArgs &) {
    auto &mgr = ConfigManager::instance();
    if (!mgr.load_from_file()) {
        std::cerr << "error: unable to load configuration from " << DEFAULT_CONFIG_PATH << "\n";
        return 1;
    }

    const auto cfg = mgr.get_config();
    std::cout << "Total of " << cfg.apps.size() << " app(s) configured\n";
    std::cout << std::left << std::setw(28) << "PACKAGE" << std::setw(8) << "FPS"
              << std::setw(8) << "CORES" << std::setw(8) << "QUOTA"
              << std::setw(8) << "HUD" << std::setw(16) << "GPU SPOOF"
              << std::setw(10) << "RES SCALE" << std::setw(10) << "TEXTURE" << "\n";
    std::cout << std::string(98, '-') << "\n";

    std::vector<std::string> sorted_pkgs;
    sorted_pkgs.reserve(cfg.apps.size());
    for (const auto &pair : cfg.apps) {
        sorted_pkgs.push_back(pair.first);
    }
    std::sort(sorted_pkgs.begin(), sorted_pkgs.end());

    for (const auto &pkg_key : sorted_pkgs) {
        const auto &app = cfg.apps.at(pkg_key);
        std::string fps_str = app.fps_limit.enabled ? std::to_string(app.fps_limit.target_fps) : "-";
        std::string cores_str = app.affinity.enabled ? app.affinity.cores_str : "-";
        std::string quota_str = app.cpu_quota.enabled
            ? std::to_string(app.cpu_quota.utilization_percent) + "%"
            : "-";
        std::string ov_str = app.overlay.enabled ? "on" : "off";
        std::string gpu_str = app.gpu_spoof.enabled
            ? (app.gpu_spoof.renderer[0] ? app.gpu_spoof.renderer : "on")
            : "off";
        std::string res_str = "off";
        if (app.resolution.enabled) {
            if (app.resolution.fixed_width > 0 && app.resolution.fixed_height > 0) {
                res_str = std::to_string(app.resolution.fixed_width) + "x" +
                          std::to_string(app.resolution.fixed_height);
            } else {
                res_str = std::to_string(app.resolution.scale).substr(0, 4) + "x";
            }
        }
        std::string tex_str = app.texture.enabled
            ? (std::to_string(app.texture.downscale_factor) + "x" + (app.texture.force_16bit ? " (16b)" : ""))
            : "off";

        std::cout << std::left << std::setw(28) << app.package_name << std::setw(8)
                  << fps_str << std::setw(8) << cores_str << std::setw(8)
                  << quota_str << std::setw(8) << ov_str << std::setw(16)
                  << gpu_str << std::setw(10) << res_str << std::setw(10) << tex_str << "\n";
    }
    return 0;
}

static int handle_status(const ParsedArgs &) {
    CgroupSubsystem cgroup;
    bool cg_ok = cgroup.init();

    std::cout << "=== Zygisk Throttler Status ===\n";
    std::cout << "Cgroup Support:    "
              << (cg_ok ? (cgroup.is_v2() ? "cgroup v2 (/sys/fs/cgroup)" : "cgroup v1 (/dev/cpuctl)")
                        : "Not detected")
              << "\n";

    struct stat st;
    bool cpuset_ok = (stat("/dev/cpuset", &st) == 0);
    std::cout << "Cpuset Support:    "
              << (cpuset_ok ? "Available (/dev/cpuset)" : "Not detected") << "\n";

    auto &mgr = ConfigManager::instance();
    if (mgr.load_from_file()) {
        std::cout << "Config File:       " << DEFAULT_CONFIG_PATH << " (loaded)\n";
        std::cout << "Configured Apps:   " << mgr.get_config().apps.size() << "\n";
    } else {
        std::cout << "Config File:       " << DEFAULT_CONFIG_PATH << " (not found or error)\n";
    }
    return 0;
}

static int handle_remove(const ParsedArgs &args) {
    auto pkg_opt = resolve_package(args);
    if (!pkg_opt.has_value()) {
        std::cerr << "error: missing package name\n";
        return 1;
    }

    std::string pkg = pkg_opt.value();
    auto &mgr = ConfigManager::instance();
    mgr.load_from_file();
    if (!mgr.remove_app_config(pkg)) {
        std::cout << "package '" << pkg << "' was not found in config\n";
        return 1;
    }

    if (!mgr.save_to_file()) {
        std::cerr << "error: failed to save config file\n";
        return 1;
    }

    std::cout << "successfully removed config for " << pkg << "\n";
    unthrottle_live_app(pkg);
    return 0;
}

static void print_full_config(const std::string &target_label, const AppConfig &app) {
    std::cout << "Target: " << target_label << "\n"
              << "  FPS Limit:   "
              << (app.fps_limit.enabled ? "enabled (" + std::to_string(app.fps_limit.target_fps) + " fps)" : "disabled")
              << "\n"
              << "  Affinity:    "
              << (app.affinity.enabled
                      ? "enabled (cores: " + std::string(app.affinity.cores_str) + ", mask: " + format_hex_mask(app.affinity.mask) + ")"
                      : "disabled")
              << "\n"
              << "  CPU Quota:   "
              << (app.cpu_quota.enabled
                      ? "enabled (" + std::to_string(app.cpu_quota.utilization_percent) + "%, " + std::to_string(app.cpu_quota.quota_us) + " us)"
                      : "disabled")
              << "\n"
              << "  FPS Overlay: "
              << (app.overlay.enabled ? "enabled" : "disabled") << "\n"
              << "    Alignment: " << overlay_alignment_to_str(app.overlay.alignment) << "\n"
              << "    Font Size: " << overlay_font_size_to_str(app.overlay.font_size) << "\n"
              << "    Colors:    text: " << overlay_color_to_str(app.overlay.text_color)
              << ", bg: " << overlay_color_to_str(app.overlay.bg_color)
              << ", border: " << overlay_color_to_str(app.overlay.border_color)
              << ", shadow: " << overlay_color_to_str(app.overlay.shadow_color) << "\n"
              << "    Opacity:   bg: " << static_cast<int>(app.overlay.bg_opacity) << "%"
              << ", border: " << static_cast<int>(app.overlay.border_opacity) << "%"
              << ", shadow: " << static_cast<int>(app.overlay.shadow_opacity) << "%\n"
              << "    Interval:  " << app.overlay.update_interval_ms << " ms\n"
              << "    Offset:    x: " << app.overlay.offset_x << " px, y: " << app.overlay.offset_y << " px\n"
              << "    Template:  \"" << app.overlay.custom_template << "\"\n"
              << "  GPU Spoof:   " << (app.gpu_spoof.enabled ? "enabled" : "disabled") << "\n";
    if (app.gpu_spoof.enabled) {
        std::cout << "    Vendor:       " << app.gpu_spoof.vendor << "\n"
                  << "    Renderer:     " << app.gpu_spoof.renderer << "\n"
                  << "    Version:      " << app.gpu_spoof.version << "\n"
                  << "    Extensions:   " << app.gpu_spoof.extensions << "\n"
                  << "    Model:        " << app.gpu_spoof.device_model << "\n"
                  << "    Manufacturer: " << app.gpu_spoof.device_manufacturer << "\n";
    }
    std::cout << "  Resolution:  " << (app.resolution.enabled ? "enabled" : "disabled") << "\n";
    if (app.resolution.enabled) {
        std::cout << "    Mode:         " << resolution_mode_to_str(app.resolution.mode) << "\n"
                  << "    Scale:        " << app.resolution.scale << "\n";
        if (app.resolution.fixed_width > 0 && app.resolution.fixed_height > 0) {
            std::cout << "    Fixed Size:   " << app.resolution.fixed_width << "x" << app.resolution.fixed_height << "\n";
        }
    }
    std::cout << "  Texture:     " << (app.texture.enabled ? "enabled" : "disabled") << "\n";
    if (app.texture.enabled) {
        std::cout << "    Downscale:    " << static_cast<int>(app.texture.downscale_factor) << "x\n"
                  << "    Max Size:     " << (app.texture.max_dimension > 0 ? std::to_string(app.texture.max_dimension) + " px" : "unlimited") << "\n"
                  << "    Force 16-bit: " << (app.texture.force_16bit ? "yes" : "no") << "\n";
    }
}

static int handle_get_root(const ParsedArgs &args) {
    auto &mgr = ConfigManager::instance();
    if (!mgr.load_from_file()) {
        std::cerr << "error: unable to load configuration\n";
        return 1;
    }

    auto pkg_opt = resolve_package(args);
    if (pkg_opt.has_value()) {
        std::string pkg = pkg_opt.value();
        auto app_opt = mgr.find_app_config(pkg);
        if (!app_opt.has_value()) {
            std::cout << "package '" << pkg << "' is not configured\n";
            return 1;
        }
        print_full_config(pkg, app_opt.value());
    } else {
        print_full_config("Global Defaults", mgr.get_defaults());
    }
    return 0;
}

static int handle_get_overlay(const ParsedArgs &args) {
    return with_query_config(args, [&](const AppConfig &app, const std::string &target) {
        if (args.has("--align")) { std::cout << overlay_alignment_to_str(app.overlay.alignment) << "\n"; return 0; }
        if (args.has("--size")) { std::cout << overlay_font_size_to_str(app.overlay.font_size) << "\n"; return 0; }
        if (args.has("--text-color")) { std::cout << overlay_color_to_str(app.overlay.text_color) << "\n"; return 0; }
        if (args.has("--bg-color")) { std::cout << overlay_color_to_str(app.overlay.bg_color) << "\n"; return 0; }
        if (args.has("--border-color")) { std::cout << overlay_color_to_str(app.overlay.border_color) << "\n"; return 0; }
        if (args.has("--shadow-color")) { std::cout << overlay_color_to_str(app.overlay.shadow_color) << "\n"; return 0; }
        if (args.has("--bg-opacity")) { std::cout << static_cast<int>(app.overlay.bg_opacity) << "%\n"; return 0; }
        if (args.has("--border-opacity")) { std::cout << static_cast<int>(app.overlay.border_opacity) << "%\n"; return 0; }
        if (args.has("--shadow-opacity")) { std::cout << static_cast<int>(app.overlay.shadow_opacity) << "%\n"; return 0; }
        if (args.has("--interval")) { std::cout << app.overlay.update_interval_ms << " ms\n"; return 0; }
        if (args.has("--offset-x")) { std::cout << app.overlay.offset_x << " px\n"; return 0; }
        if (args.has("--offset-y")) { std::cout << app.overlay.offset_y << " px\n"; return 0; }
        if (args.has("--template")) { std::cout << app.overlay.custom_template << "\n"; return 0; }

        std::cout << "Target: " << target << "\n"
                  << "FPS Overlay: " << (app.overlay.enabled ? "enabled" : "disabled") << "\n"
                  << "  Alignment: " << overlay_alignment_to_str(app.overlay.alignment) << "\n"
                  << "  Font Size: " << overlay_font_size_to_str(app.overlay.font_size) << "\n"
                  << "  Colors:    text: " << overlay_color_to_str(app.overlay.text_color)
                  << ", bg: " << overlay_color_to_str(app.overlay.bg_color)
                  << ", border: " << overlay_color_to_str(app.overlay.border_color)
                  << ", shadow: " << overlay_color_to_str(app.overlay.shadow_color) << "\n"
                  << "  Opacity:   bg: " << static_cast<int>(app.overlay.bg_opacity) << "%"
                  << ", border: " << static_cast<int>(app.overlay.border_opacity) << "%"
                  << ", shadow: " << static_cast<int>(app.overlay.shadow_opacity) << "%\n"
                  << "  Interval:  " << app.overlay.update_interval_ms << " ms\n"
                  << "  Offset:    x: " << app.overlay.offset_x << " px, y: " << app.overlay.offset_y << " px\n"
                  << "  Template:  \"" << app.overlay.custom_template << "\"\n";
        return 0;
    });
}

static int handle_get_fps(const ParsedArgs &args) {
    return with_query_config(args, [&](const AppConfig &app, const std::string &target) {
        if (args.has("--target")) {
            std::cout << app.fps_limit.target_fps << "\n";
            return 0;
        }
        std::cout << "Target: " << target << "\n"
                  << "FPS Limit: "
                  << (app.fps_limit.enabled ? "enabled (" + std::to_string(app.fps_limit.target_fps) + " fps)" : "disabled")
                  << "\n";
        return 0;
    });
}

static int handle_get_cpu(const ParsedArgs &args) {
    return with_query_config(args, [&](const AppConfig &app, const std::string &target) {
        if (args.has("--cores")) { std::cout << app.affinity.cores_str << "\n"; return 0; }
        if (args.has("--quota")) { std::cout << app.cpu_quota.utilization_percent << "%\n"; return 0; }

        std::cout << "Target: " << target << "\n"
                  << "  Affinity:  "
                  << (app.affinity.enabled
                          ? "enabled (cores: " + std::string(app.affinity.cores_str) + ", mask: " + format_hex_mask(app.affinity.mask) + ")"
                          : "disabled")
                  << "\n"
                  << "  CPU Quota: "
                  << (app.cpu_quota.enabled
                          ? "enabled (" + std::to_string(app.cpu_quota.utilization_percent) + "%, " + std::to_string(app.cpu_quota.quota_us) + " us)"
                          : "disabled")
                  << "\n";
        return 0;
    });
}

static int handle_get_gpu(const ParsedArgs &args) {
    return with_query_config(args, [&](const AppConfig &app, const std::string &target) {
        if (args.has("--renderer")) { std::cout << app.gpu_spoof.renderer << "\n"; return 0; }
        if (args.has("--vendor")) { std::cout << app.gpu_spoof.vendor << "\n"; return 0; }
        if (args.has("--version")) { std::cout << app.gpu_spoof.version << "\n"; return 0; }
        if (args.has("--extensions")) { std::cout << app.gpu_spoof.extensions << "\n"; return 0; }
        if (args.has("--model")) { std::cout << app.gpu_spoof.device_model << "\n"; return 0; }

        std::cout << "Target: " << target << "\n"
                  << "GPU Spoofing: " << (app.gpu_spoof.enabled ? "enabled" : "disabled") << "\n"
                  << "  Vendor:       " << app.gpu_spoof.vendor << "\n"
                  << "  Renderer:     " << app.gpu_spoof.renderer << "\n"
                  << "  Version:      " << app.gpu_spoof.version << "\n"
                  << "  Extensions:   " << app.gpu_spoof.extensions << "\n"
                  << "  Model:        " << app.gpu_spoof.device_model << "\n"
                  << "  Manufacturer: " << app.gpu_spoof.device_manufacturer << "\n";
        return 0;
    });
}

static int handle_get_resolution(const ParsedArgs &args) {
    return with_query_config(args, [&](const AppConfig &app, const std::string &target) {
        if (args.has("--scale")) { std::cout << app.resolution.scale << "\n"; return 0; }

        std::cout << "Target: " << target << "\n"
                  << "Resolution Control: " << (app.resolution.enabled ? "enabled" : "disabled") << "\n"
                  << "  Mode:         " << resolution_mode_to_str(app.resolution.mode) << "\n"
                  << "  Scale:        " << app.resolution.scale << "\n";
        if (app.resolution.fixed_width > 0 && app.resolution.fixed_height > 0) {
            std::cout << "  Fixed Size:   " << app.resolution.fixed_width << "x" << app.resolution.fixed_height << "\n";
        }
        return 0;
    });
}

static int handle_get_texture(const ParsedArgs &args) {
    return with_query_config(args, [&](const AppConfig &app, const std::string &target) {
        if (args.has("--downscale")) { std::cout << static_cast<int>(app.texture.downscale_factor) << "\n"; return 0; }

        std::cout << "Target: " << target << "\n"
                  << "Texture Control: " << (app.texture.enabled ? "enabled" : "disabled") << "\n"
                  << "  Downscale Factor: " << static_cast<int>(app.texture.downscale_factor) << "x\n"
                  << "  Max Dimension:    " << (app.texture.max_dimension > 0 ? std::to_string(app.texture.max_dimension) + " px" : "unlimited") << "\n"
                  << "  Force 16-bit:     " << (app.texture.force_16bit ? "yes" : "no") << "\n";
        return 0;
    });
}

static bool is_valid_alignment(const std::string &s) {
    return s == "top-left" || s == "tl" || s == "top-right" || s == "tr" ||
           s == "bottom-left" || s == "bl" || s == "bottom-right" || s == "br";
}

static bool is_valid_font_size(const std::string &s) {
    return s == "small" || s == "medium" || s == "large";
}

static bool is_valid_color(const std::string &s) {
    return s == "black" || s == "white" || s == "green" || s == "yellow";
}

static int handle_set_overlay(const ParsedArgs &args) {
    return with_edit_config(args, "overlay", true, [&](AppConfig &cfg) -> int {
        if (args.has("--enable")) cfg.overlay.enabled = true;
        if (args.has("--disable")) cfg.overlay.enabled = false;
        if (args.has("--align")) {
            std::string val = args.get_or("--align", "");
            if (!is_valid_alignment(val)) {
                std::cerr << "error: invalid --align '" << val << "' (expected tl|tr|bl|br|top-left|top-right|bottom-left|bottom-right)\n";
                return 1;
            }
            cfg.overlay.alignment = str_to_overlay_alignment(val.c_str());
        }
        if (args.has("--size")) {
            std::string val = args.get_or("--size", "");
            if (!is_valid_font_size(val)) {
                std::cerr << "error: invalid --size '" << val << "' (expected small|medium|large)\n";
                return 1;
            }
            cfg.overlay.font_size = str_to_overlay_font_size(val.c_str());
        }
        if (args.has("--text-color")) {
            std::string val = args.get_or("--text-color", "");
            if (!is_valid_color(val)) {
                std::cerr << "error: invalid --text-color '" << val << "' (expected black|white|green|yellow)\n";
                return 1;
            }
            cfg.overlay.text_color = str_to_overlay_color(val.c_str());
        }
        if (args.has("--bg-color")) {
            std::string val = args.get_or("--bg-color", "");
            if (!is_valid_color(val)) {
                std::cerr << "error: invalid --bg-color '" << val << "' (expected black|white|green|yellow)\n";
                return 1;
            }
            cfg.overlay.bg_color = str_to_overlay_color(val.c_str());
        }
        if (args.has("--border-color")) {
            std::string val = args.get_or("--border-color", "");
            if (!is_valid_color(val)) {
                std::cerr << "error: invalid --border-color '" << val << "' (expected black|white|green|yellow)\n";
                return 1;
            }
            cfg.overlay.border_color = str_to_overlay_color(val.c_str());
        }
        if (args.has("--shadow-color")) {
            std::string val = args.get_or("--shadow-color", "");
            if (!is_valid_color(val)) {
                std::cerr << "error: invalid --shadow-color '" << val << "' (expected black|white|green|yellow)\n";
                return 1;
            }
            cfg.overlay.shadow_color = str_to_overlay_color(val.c_str());
        }

        if (args.has("--bg-opacity")) {
            long op = 0;
            if (!parse_long_arg(args.get_or("--bg-opacity", ""), op)) {
                std::cerr << "error: invalid --bg-opacity value\n";
                return 1;
            }
            cfg.overlay.bg_opacity = static_cast<uint8_t>(std::clamp<long>(op, 0, 100));
        }
        if (args.has("--border-opacity")) {
            long op = 0;
            if (!parse_long_arg(args.get_or("--border-opacity", ""), op)) {
                std::cerr << "error: invalid --border-opacity value\n";
                return 1;
            }
            cfg.overlay.border_opacity = static_cast<uint8_t>(std::clamp<long>(op, 0, 100));
        }
        if (args.has("--shadow-opacity")) {
            long op = 0;
            if (!parse_long_arg(args.get_or("--shadow-opacity", ""), op)) {
                std::cerr << "error: invalid --shadow-opacity value\n";
                return 1;
            }
            cfg.overlay.shadow_opacity = static_cast<uint8_t>(std::clamp<long>(op, 0, 100));
        }
        if (args.has("--interval")) {
            unsigned long ms = 0;
            if (!parse_ulong_arg(args.get_or("--interval", ""), ms)) {
                std::cerr << "error: invalid --interval value\n";
                return 1;
            }
            cfg.overlay.update_interval_ms = static_cast<uint32_t>(std::max<unsigned long>(ms, 100));
        }
        if (args.has("--offset-x")) {
            long x = 0;
            if (!parse_long_arg(args.get_or("--offset-x", ""), x)) {
                std::cerr << "error: invalid --offset-x value\n";
                return 1;
            }
            cfg.overlay.offset_x = static_cast<int32_t>(x);
        }
        if (args.has("--offset-y")) {
            long y = 0;
            if (!parse_long_arg(args.get_or("--offset-y", ""), y)) {
                std::cerr << "error: invalid --offset-y value\n";
                return 1;
            }
            cfg.overlay.offset_y = static_cast<int32_t>(y);
        }
        if (args.has("--template")) {
            std::string tmpl = args.get_or("--template", "%fps% FPS");
            strlcpy(cfg.overlay.custom_template, tmpl.c_str(), sizeof(cfg.overlay.custom_template));
        }
        return 0;
    });
}

static int handle_set_fps(const ParsedArgs &args) {
    return with_edit_config(args, "fps", true, [&](AppConfig &cfg) -> int {
        if (args.has("--disable")) cfg.fps_limit.enabled = false;
        if (args.has("--enable")) {
            cfg.fps_limit.enabled = true;
            std::string val = args.get_or("--enable", "");
            if (!val.empty() && val != "true") {
                unsigned long fps_val = 0;
                if (!parse_ulong_arg(val, fps_val) || fps_val == 0) {
                    std::cerr << "error: invalid FPS value '" << val << "'\n";
                    return 1;
                }
                cfg.fps_limit.target_fps = static_cast<uint32_t>(fps_val);
            }
        }
        if (args.has("--fps")) {
            unsigned long fps_val = 0;
            std::string val = args.get_or("--fps", "");
            if (!parse_ulong_arg(val, fps_val) || fps_val == 0) {
                std::cerr << "error: invalid --fps value '" << val << "' (must be >= 1)\n";
                return 1;
            }
            cfg.fps_limit.target_fps = static_cast<uint32_t>(fps_val);
            cfg.fps_limit.enabled = true;
        }
        return 0;
    });
}

static int handle_set_cpu(const ParsedArgs &args) {
    return with_edit_config(args, "cpu", true, [&](AppConfig &cfg) -> int {
        if (args.has("--disable")) {
            cfg.affinity.enabled = false;
            cfg.cpu_quota.enabled = false;
        }
        if (args.has("--disable-affinity")) cfg.affinity.enabled = false;
        if (args.has("--disable-quota")) cfg.cpu_quota.enabled = false;
        if (args.has("--enable")) {
            cfg.affinity.enabled = true;
            std::string val = args.get_or("--enable", "");
            if (!val.empty() && val != "true") {
                uint64_t parsed = parse_cores_mask(val.c_str());
                if (parsed == 0) {
                    std::cerr << "error: invalid CPU core mask '" << val << "'\n";
                    return 1;
                }
                strlcpy(cfg.affinity.cores_str, val.c_str(), sizeof(cfg.affinity.cores_str));
                cfg.affinity.mask = parsed;
            }
        }
        if (args.has("--cores")) {
            std::string cores = args.get_or("--cores", "");
            uint64_t parsed = parse_cores_mask(cores.c_str());
            if (parsed == 0) {
                std::cerr << "error: invalid --cores value '" << cores << "' (expected e.g. 0-3, 0,1,2,3, or 0x0F)\n";
                return 1;
            }
            strlcpy(cfg.affinity.cores_str, cores.c_str(), sizeof(cfg.affinity.cores_str));
            cfg.affinity.mask = parsed;
            cfg.affinity.enabled = true;
        }
        if (args.has("--quota")) {
            unsigned long q = 0;
            if (!parse_ulong_arg(args.get_or("--quota", ""), q) || q == 0 || q > 100) {
                std::cerr << "error: invalid --quota value (must be 1-100)\n";
                return 1;
            }
            cfg.cpu_quota.utilization_percent = static_cast<uint32_t>(q);
            cfg.cpu_quota.enabled = true;
        }
        if (args.has("--period")) {
            unsigned long period = 0;
            if (!parse_ulong_arg(args.get_or("--period", ""), period) || period < 1000) {
                std::cerr << "error: invalid --period value (must be >= 1000 us)\n";
                return 1;
            }
            cfg.cpu_quota.period_us = static_cast<uint32_t>(period);
        }

        int cores = get_effective_core_count(cfg.affinity);
        cfg.cpu_quota.quota_us = calculate_quota_us(
            cfg.cpu_quota.period_us, cfg.cpu_quota.utilization_percent, cores);
        return 0;
    });
}

static int handle_set_gpu(const ParsedArgs &args) {
    return with_edit_config(args, "GPU spoof", false, [&](AppConfig &cfg) -> int {
        if (args.has("--enable")) cfg.gpu_spoof.enabled = true;
        if (args.has("--disable")) cfg.gpu_spoof.enabled = false;
        if (args.has("--preset")) {
            std::string preset = args.get_or("--preset", "");
            if (get_gpu_preset(preset.c_str(), cfg.gpu_spoof)) {
                cfg.gpu_spoof.enabled = true;
                std::cout << "applied preset: " << preset << "\n";
            } else {
                std::cerr << "error: unknown preset '" << preset << "'. Available: adreno-750, mali-g715, apple-a16, adreno-660\n";
                return 1;
            }
        }
        if (args.has("--vendor")) {
            strlcpy(cfg.gpu_spoof.vendor, args.get_or("--vendor", "").c_str(), sizeof(cfg.gpu_spoof.vendor));
            cfg.gpu_spoof.enabled = true;
        }
        if (args.has("--renderer")) {
            strlcpy(cfg.gpu_spoof.renderer, args.get_or("--renderer", "").c_str(), sizeof(cfg.gpu_spoof.renderer));
            cfg.gpu_spoof.enabled = true;
        }
        if (args.has("--version")) {
            strlcpy(cfg.gpu_spoof.version, args.get_or("--version", "").c_str(), sizeof(cfg.gpu_spoof.version));
            cfg.gpu_spoof.enabled = true;
        }
        if (args.has("--extensions")) {
            strlcpy(cfg.gpu_spoof.extensions, args.get_or("--extensions", "").c_str(), sizeof(cfg.gpu_spoof.extensions));
            cfg.gpu_spoof.enabled = true;
        }
        if (args.has("--model")) {
            strlcpy(cfg.gpu_spoof.device_model, args.get_or("--model", "").c_str(), sizeof(cfg.gpu_spoof.device_model));
            cfg.gpu_spoof.enabled = true;
        }
        if (args.has("--manufacturer")) {
            strlcpy(cfg.gpu_spoof.device_manufacturer, args.get_or("--manufacturer", "").c_str(), sizeof(cfg.gpu_spoof.device_manufacturer));
            cfg.gpu_spoof.enabled = true;
        }
        return 0;
    });
}

static int handle_set_resolution(const ParsedArgs &args) {
    return with_edit_config(args, "resolution", true, [&](AppConfig &cfg) -> int {
        if (args.has("--enable")) cfg.resolution.enabled = true;
        if (args.has("--disable")) cfg.resolution.enabled = false;
        if (args.has("--mode")) {
            std::string mode_str = args.get_or("--mode", "auto");
            if (mode_str != "auto" && mode_str != "buffer" && mode_str != "viewport") {
                std::cerr << "error: invalid --mode '" << mode_str << "' (expected auto, buffer, or viewport)\n";
                return 1;
            }
            cfg.resolution.mode = str_to_resolution_mode(mode_str.c_str());
        }
        if (args.has("--scale")) {
            float sc = 1.0f;
            if (!parse_float_arg(args.get_or("--scale", ""), sc) || sc <= 0.05f || sc > 1.0f) {
                std::cerr << "error: invalid --scale value (expected number in (0.05, 1.0])\n";
                return 1;
            }
            cfg.resolution.scale = sc;
            // clear fixed dimensions when switching back to scale-factor mode unless explicitly set together
            if (!args.has("--width") && !args.has("--height")) {
                cfg.resolution.fixed_width = 0;
                cfg.resolution.fixed_height = 0;
            }
            cfg.resolution.enabled = true;
        }
        if (args.has("--width")) {
            long w = 0;
            if (!parse_long_arg(args.get_or("--width", ""), w) || w < 0) {
                std::cerr << "error: invalid --width value (expected integer >= 0)\n";
                return 1;
            }
            cfg.resolution.fixed_width = static_cast<int32_t>(w);
            cfg.resolution.enabled = true;
        }
        if (args.has("--height")) {
            long h = 0;
            if (!parse_long_arg(args.get_or("--height", ""), h) || h < 0) {
                std::cerr << "error: invalid --height value (expected integer >= 0)\n";
                return 1;
            }
            cfg.resolution.fixed_height = static_cast<int32_t>(h);
            cfg.resolution.enabled = true;
        }
        if ((cfg.resolution.fixed_width > 0) != (cfg.resolution.fixed_height > 0)) {
            std::cerr << "error: both --width and --height must be positive for fixed resolution (or both 0 to clear)\n";
            return 1;
        }
        return 0;
    });
}

static int handle_set_texture(const ParsedArgs &args) {
    return with_edit_config(args, "texture", false, [&](AppConfig &cfg) -> int {
        if (args.has("--enable")) cfg.texture.enabled = true;
        if (args.has("--disable")) cfg.texture.enabled = false;
        if (args.has("--downscale")) {
            unsigned long ds = 0;
            if (!parse_ulong_arg(args.get_or("--downscale", ""), ds) || ds < 1 || ds > 16) {
                std::cerr << "error: invalid --downscale factor (expected 1-16)\n";
                return 1;
            }
            cfg.texture.downscale_factor = static_cast<uint8_t>(ds);
            cfg.texture.enabled = true;
        }
        if (args.has("--max-size")) {
            unsigned long max_dim = 0;
            if (!parse_ulong_arg(args.get_or("--max-size", ""), max_dim)) {
                std::cerr << "error: invalid --max-size value (expected integer >= 0)\n";
                return 1;
            }
            cfg.texture.max_dimension = static_cast<uint32_t>(max_dim);
            cfg.texture.enabled = true;
        }
        if (args.has("--16bit")) {
            std::string val = args.get_or("--16bit", "true");
            cfg.texture.force_16bit = (val != "0" && val != "false");
            cfg.texture.enabled = true;
        }
        return 0;
    });
}

static Command create_get_overlay_command() {
    Command cmd("overlay", "Get FPS overlay HUD configuration", handle_get_overlay);
    cmd.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--align", "", "Print alignment setting only", OptionType::NONE });
    cmd.add_option({ "--size", "", "Print font size setting only", OptionType::NONE });
    cmd.add_option({ "--text-color", "", "Print text color only", OptionType::NONE });
    cmd.add_option({ "--bg-color", "", "Print background color only", OptionType::NONE });
    cmd.add_option({ "--border-color", "", "Print border color only", OptionType::NONE });
    cmd.add_option({ "--shadow-color", "", "Print shadow color only", OptionType::NONE });
    cmd.add_option({ "--bg-opacity", "", "Print background opacity only", OptionType::NONE });
    cmd.add_option({ "--border-opacity", "", "Print border opacity only", OptionType::NONE });
    cmd.add_option({ "--shadow-opacity", "", "Print shadow opacity only", OptionType::NONE });
    cmd.add_option({ "--interval", "", "Print update interval only", OptionType::NONE });
    cmd.add_option({ "--offset-x", "", "Print horizontal offset only", OptionType::NONE });
    cmd.add_option({ "--offset-y", "", "Print vertical offset only", OptionType::NONE });
    cmd.add_option({ "--template", "", "Print display template only", OptionType::NONE });
    return cmd;
}

static Command create_get_fps_command() {
    Command cmd("fps", "Get frame rate limiter configuration", handle_get_fps);
    cmd.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--target", "", "Print target FPS value only", OptionType::NONE });
    return cmd;
}

static Command create_get_cpu_command() {
    Command cmd("cpu", "Get CPU core affinity and quota configuration", handle_get_cpu);
    cmd.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--cores", "", "Print CPU cores affinity only", OptionType::NONE });
    cmd.add_option({ "--quota", "", "Print CPU quota utilization only", OptionType::NONE });
    return cmd;
}

static Command create_get_gpu_command() {
    Command cmd("gpu", "Get GPU and device identity spoofing configuration", handle_get_gpu);
    cmd.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--renderer", "", "Print renderer only", OptionType::NONE });
    cmd.add_option({ "--vendor", "", "Print vendor only", OptionType::NONE });
    cmd.add_option({ "--version", "", "Print GL version only", OptionType::NONE });
    cmd.add_option({ "--extensions", "", "Print GL extensions only", OptionType::NONE });
    cmd.add_option({ "--model", "", "Print device model only", OptionType::NONE });
    return cmd;
}

static Command create_get_resolution_command() {
    Command cmd("resolution", "Get resolution scaling configuration", handle_get_resolution);
    cmd.add_alias("res");
    cmd.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--scale", "", "Print resolution scale only", OptionType::NONE });
    return cmd;
}

static Command create_get_texture_command() {
    Command cmd("texture", "Get OpenGL ES texture control configuration", handle_get_texture);
    cmd.add_alias("tex");
    cmd.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--downscale", "", "Print downscale factor only", OptionType::NONE });
    return cmd;
}

static Command create_set_overlay_command() {
    Command cmd("overlay", "Configure FPS overlay HUD settings", handle_set_overlay);
    cmd.add_option({ "--package", "-p", "Target package (modifies global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--enable", "", "Enable FPS overlay", OptionType::NONE });
    cmd.add_option({ "--disable", "", "Disable FPS overlay", OptionType::NONE });
    cmd.add_option({ "--align", "", "Screen alignment", OptionType::REQUIRED, "<tl|tr|bl|br>" });
    cmd.add_option({ "--size", "", "Font size", OptionType::REQUIRED, "<small|medium|large>" });
    cmd.add_option({ "--text-color", "", "Text color", OptionType::REQUIRED, "<black|white|green|yellow>" });
    cmd.add_option({ "--bg-color", "", "Background color", OptionType::REQUIRED, "<black|white|green|yellow>" });
    cmd.add_option({ "--border-color", "", "Border color", OptionType::REQUIRED, "<black|white|green|yellow>" });
    cmd.add_option({ "--shadow-color", "", "Shadow color", OptionType::REQUIRED, "<black|white|green|yellow>" });
    cmd.add_option({ "--bg-opacity", "", "Background opacity percentage", OptionType::REQUIRED, "<0-100>" });
    cmd.add_option({ "--border-opacity", "", "Border opacity percentage", OptionType::REQUIRED, "<0-100>" });
    cmd.add_option({ "--shadow-opacity", "", "Shadow opacity percentage", OptionType::REQUIRED, "<0-100>" });
    cmd.add_option({ "--interval", "", "Update interval in milliseconds (minimum 100)", OptionType::REQUIRED, "<ms>" });
    cmd.add_option({ "--template", "", "Custom display template", OptionType::REQUIRED, "<str>" });
    cmd.add_option({ "--offset-x", "", "Horizontal offset in pixels (positive or negative)", OptionType::REQUIRED, "<px>" });
    cmd.add_option({ "--offset-y", "", "Vertical offset in pixels (positive or negative)", OptionType::REQUIRED, "<px>" });
    return cmd;
}

static Command create_set_fps_command() {
    Command cmd("fps", "Configure frame rate limiter settings", handle_set_fps);
    cmd.add_option({ "--package", "-p", "Target package (modifies global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--enable", "", "Enable frame rate limiter (optionally specify FPS)", OptionType::OPTIONAL, "[fps]" });
    cmd.add_option({ "--fps", "", "Set target frame rate (e.g. 30, 45, 60)", OptionType::REQUIRED, "<n>" });
    cmd.add_option({ "--disable", "", "Disable frame rate limiter", OptionType::NONE });
    return cmd;
}

static Command create_set_cpu_command() {
    Command cmd("cpu", "Configure CPU core affinity and quota settings", handle_set_cpu);
    cmd.add_option({ "--package", "-p", "Target package (modifies global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--enable", "", "Enable CPU core affinity (optionally specify cores)", OptionType::OPTIONAL, "[cores]" });
    cmd.add_option({ "--cores", "", "Set CPU core affinity range or bitmask (e.g. 0-3, 0x0F)", OptionType::REQUIRED, "<range|mask>" });
    cmd.add_option({ "--quota", "", "Set CPU quota utilization percentage (e.g. 70)", OptionType::REQUIRED, "<percent>" });
    cmd.add_option({ "--period", "", "Set CFS quota period in microseconds (e.g. 100000)", OptionType::REQUIRED, "<us>" });
    cmd.add_option({ "--disable", "", "Disable CPU core affinity and quota", OptionType::NONE });
    cmd.add_option({ "--disable-affinity", "", "Disable CPU core affinity only", OptionType::NONE });
    cmd.add_option({ "--disable-quota", "", "Disable CPU quota only", OptionType::NONE });
    return cmd;
}

static Command create_set_gpu_command() {
    Command cmd("gpu", "Configure GPU and device identity spoofing", handle_set_gpu);
    cmd.add_option({ "--package", "-p", "Target package (modifies global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--enable", "", "Enable GPU spoofing", OptionType::NONE });
    cmd.add_option({ "--disable", "", "Disable GPU spoofing", OptionType::NONE });
    cmd.add_option({ "--preset", "", "Apply GPU preset (adreno-750, mali-g715, apple-a16, adreno-660)", OptionType::REQUIRED, "<preset>" });
    cmd.add_option({ "--vendor", "", "Set GPU vendor name", OptionType::REQUIRED, "<name>" });
    cmd.add_option({ "--renderer", "", "Set GPU renderer string", OptionType::REQUIRED, "<name>" });
    cmd.add_option({ "--version", "", "Set OpenGL ES version string", OptionType::REQUIRED, "<ver>" });
    cmd.add_option({ "--extensions", "", "Set OpenGL ES extensions string", OptionType::REQUIRED, "<ext>" });
    cmd.add_option({ "--model", "", "Set device model string", OptionType::REQUIRED, "<model>" });
    cmd.add_option({ "--manufacturer", "", "Set device manufacturer string", OptionType::REQUIRED, "<mfg>" });
    return cmd;
}

static Command create_set_resolution_command() {
    Command cmd("resolution", "Configure resolution scaling", handle_set_resolution);
    cmd.add_alias("res");
    cmd.add_option({ "--package", "-p", "Target package (modifies global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--enable", "", "Enable resolution scaling", OptionType::NONE });
    cmd.add_option({ "--disable", "", "Disable resolution scaling", OptionType::NONE });
    cmd.add_option({ "--mode", "", "Set resolution mode (auto, buffer, viewport)", OptionType::REQUIRED, "<mode>" });
    cmd.add_option({ "--scale", "", "Set resolution scale factor (e.g. 0.5, 0.75)", OptionType::REQUIRED, "<scale>" });
    cmd.add_option({ "--width", "", "Set fixed width", OptionType::REQUIRED, "<px>" });
    cmd.add_option({ "--height", "", "Set fixed height", OptionType::REQUIRED, "<px>" });
    return cmd;
}

static Command create_set_texture_command() {
    Command cmd("texture", "Configure OpenGL ES texture control", handle_set_texture);
    cmd.add_alias("tex");
    cmd.add_option({ "--package", "-p", "Target package (modifies global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd.add_option({ "--enable", "", "Enable texture control", OptionType::NONE });
    cmd.add_option({ "--disable", "", "Disable texture control", OptionType::NONE });
    cmd.add_option({ "--downscale", "", "Set texture downscale factor (e.g. 2, 4)", OptionType::REQUIRED, "<factor>" });
    cmd.add_option({ "--max-size", "", "Set maximum texture dimension in pixels (e.g. 512, 1024)", OptionType::REQUIRED, "<px>" });
    cmd.add_option({ "--16bit", "", "Force 16-bit texture format (RGB565 / RGBA4444)", OptionType::OPTIONAL, "[0|1]" });
    return cmd;
}

static Command build_cli_tree() {
    Command root("zctl", "Zygisk Throttler command-line control utility");

    Command cmd_list("list", "List all configured app throttling profiles", handle_list);
    cmd_list.add_alias("ls");
    root.add_subcommand(std::move(cmd_list));

    Command cmd_status("status", "Show cgroup status and active throttled processes", handle_status);
    root.add_subcommand(std::move(cmd_status));

    Command cmd_remove("remove", "Remove configuration for a package", handle_remove);
    cmd_remove.add_alias("rm");
    cmd_remove.add_option({ "--package", "-p", "Target package to remove", OptionType::REQUIRED, "<pkg>" });
    root.add_subcommand(std::move(cmd_remove));

    Command cmd_get("get", "Get configuration for a subsystem, app, or global defaults", handle_get_root);
    cmd_get.add_option({ "--package", "-p", "Target package (queries global defaults if omitted)", OptionType::REQUIRED, "<pkg>" });
    cmd_get.add_subcommand(create_get_overlay_command());
    cmd_get.add_subcommand(create_get_fps_command());
    cmd_get.add_subcommand(create_get_cpu_command());
    cmd_get.add_subcommand(create_get_gpu_command());
    cmd_get.add_subcommand(create_get_resolution_command());
    cmd_get.add_subcommand(create_get_texture_command());
    root.add_subcommand(std::move(cmd_get));

    Command cmd_set("set", "Modify configuration for an app or global defaults");
    cmd_set.add_subcommand(create_set_overlay_command());
    cmd_set.add_subcommand(create_set_fps_command());
    cmd_set.add_subcommand(create_set_cpu_command());
    cmd_set.add_subcommand(create_set_gpu_command());
    cmd_set.add_subcommand(create_set_resolution_command());
    cmd_set.add_subcommand(create_set_texture_command());
    root.add_subcommand(std::move(cmd_set));

    // top-level convenience shortcuts
    root.add_subcommand(create_set_gpu_command());
    root.add_subcommand(create_set_resolution_command());
    root.add_subcommand(create_set_texture_command());

    return root;
}

int main(int argc, char **argv) {
    auto cli = build_cli_tree();
    return cli.execute(argc, argv, 1);
}
