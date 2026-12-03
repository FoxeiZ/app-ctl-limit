#include "config.hpp"
#include "thirdparty/cJSON/cJSON.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#if defined(_WIN32)
#include <io.h>
#include <process.h>
#include <thread>
#else
#include <unistd.h>
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#define TAG "ZygiskThrottlerConfig"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#else
#define LOGD(...) ((void)0)
#define LOGE(...) ((void)0)
#endif

#if !defined(__ANDROID__) && !defined(__APPLE__) && !(defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 38)))
static size_t strlcpy(char *dst, const char *src, size_t size) {
    size_t src_len = strlen(src);
    if (size > 0) {
        size_t copy_len = (src_len >= size) ? (size - 1) : src_len;
        memcpy(dst, src, copy_len);
        dst[copy_len] = '\0';
    }
    return src_len;
}
#endif

namespace throttler {

std::string base_package_name(const char *process_name) {
    std::string name = process_name ? process_name : "";
    const size_t colon = name.find(':');
    return colon == std::string::npos ? name : name.substr(0, colon);
}

uint64_t parse_cores_mask(const char *cores_str) {
    if (!cores_str || strlen(cores_str) == 0) return 0;

    // check if hexadecimal string like "0x0F"
    if (strncmp(cores_str, "0x", 2) == 0 || strncmp(cores_str, "0X", 2) == 0) {
        return strtoull(cores_str, nullptr, 16);
    }

    // parse range like "0-3" or list "0,1,2,3"
    uint64_t mask = 0;
    const char *p = cores_str;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        if (!*p) break;

        char *end = nullptr;
        long start = strtol(p, &end, 10);
        if (end == p) break;
        p = end;

        long last = start;
        if (*p == '-') {
            p++;
            char *range_end = nullptr;
            last = strtol(p, &range_end, 10);
            if (range_end == p) break;
            p = range_end;
        }

        if (start < 0 || start >= 64 || last < start) {
            continue;
        }
        long clamped_last = std::min(last, 63L);
        for (long c = start; c <= clamped_last; ++c) {
            mask |= (1ULL << static_cast<unsigned int>(c));
        }
    }
    return mask;
}

std::string format_cores_list(uint64_t mask) {
    if (mask == 0)
        return "";

    std::string out;
    int i = 0;
    while (i < 64) {
        if ((mask & (1ULL << static_cast<unsigned int>(i))) == 0) {
            ++i;
            continue;
        }
        int start = i;
        while (i + 1 < 64 && (mask & (1ULL << static_cast<unsigned int>(i + 1))) != 0) {
            ++i;
        }
        int end = i;
        if (!out.empty()) {
            out.push_back(',');
        }
        if (start == end) {
            out += std::to_string(start);
        } else {
            out += std::to_string(start) + "-" + std::to_string(end);
        }
        ++i;
    }
    return out;
}

int count_mask_cores(uint64_t mask) {
    int count = 0;
    while (mask) {
        count += (mask & 1);
        mask >>= 1;
    }
    return count;
}

int get_effective_core_count(const AffinityConfig &affinity) {
    if (affinity.enabled && affinity.mask != 0) {
        return count_mask_cores(affinity.mask);
    }
#if defined(_WIN32)
    unsigned int online = std::thread::hardware_concurrency();
    return (online > 0) ? static_cast<int>(online) : 4;
#else
    long online = sysconf(_SC_NPROCESSORS_ONLN);
    return (online > 0) ? static_cast<int>(online) : 4;
#endif
}

uint32_t calculate_quota_us(uint32_t period_us, uint32_t utilization_percent, int num_cores) {
    if (num_cores <= 0) num_cores = 4;
    uint64_t total = (static_cast<uint64_t>(period_us) * num_cores * utilization_percent) / 100;
    return static_cast<uint32_t>(total);
}

ConfigManager &ConfigManager::instance() {
    static ConfigManager mgr;
    return mgr;
}

const char *overlay_alignment_to_str(OverlayAlignment align) {
    switch (align) {
        case OverlayAlignment::TOP_RIGHT: return "top-right";
        case OverlayAlignment::BOTTOM_LEFT: return "bottom-left";
        case OverlayAlignment::BOTTOM_RIGHT: return "bottom-right";
        case OverlayAlignment::TOP_LEFT:
        default: return "top-left";
    }
}

OverlayAlignment str_to_overlay_alignment(const char *str) {
    if (!str) return OverlayAlignment::TOP_LEFT;
    if (strcmp(str, "top-right") == 0 || strcmp(str, "tr") == 0) return OverlayAlignment::TOP_RIGHT;
    if (strcmp(str, "bottom-left") == 0 || strcmp(str, "bl") == 0) return OverlayAlignment::BOTTOM_LEFT;
    if (strcmp(str, "bottom-right") == 0 || strcmp(str, "br") == 0) return OverlayAlignment::BOTTOM_RIGHT;
    return OverlayAlignment::TOP_LEFT;
}

const char *overlay_font_size_to_str(OverlayFontSize size) {
    switch (size) {
        case OverlayFontSize::SMALL: return "small";
        case OverlayFontSize::LARGE: return "large";
        case OverlayFontSize::MEDIUM:
        default: return "medium";
    }
}

OverlayFontSize str_to_overlay_font_size(const char *str) {
    if (!str) return OverlayFontSize::MEDIUM;
    if (strcmp(str, "small") == 0) return OverlayFontSize::SMALL;
    if (strcmp(str, "large") == 0) return OverlayFontSize::LARGE;
    return OverlayFontSize::MEDIUM;
}

const char *overlay_color_to_str(OverlayColor col) {
    switch (col) {
        case OverlayColor::BLACK: return "black";
        case OverlayColor::WHITE: return "white";
        case OverlayColor::YELLOW: return "yellow";
        case OverlayColor::GREEN:
        default: return "green";
    }
}

OverlayColor str_to_overlay_color(const char *str) {
    if (!str) return OverlayColor::GREEN;
    if (strcmp(str, "black") == 0) return OverlayColor::BLACK;
    if (strcmp(str, "white") == 0) return OverlayColor::WHITE;
    if (strcmp(str, "yellow") == 0) return OverlayColor::YELLOW;
    return OverlayColor::GREEN;
}

const char *resolution_mode_to_str(ResolutionMode mode) {
    switch (mode) {
        case ResolutionMode::BUFFER: return "buffer";
        case ResolutionMode::VIEWPORT: return "viewport";
        case ResolutionMode::AUTO:
        default: return "auto";
    }
}

ResolutionMode str_to_resolution_mode(const char *str) {
    if (!str) return ResolutionMode::AUTO;
    if (strcmp(str, "buffer") == 0) return ResolutionMode::BUFFER;
    if (strcmp(str, "viewport") == 0) return ResolutionMode::VIEWPORT;
    return ResolutionMode::AUTO;
}

static void parse_subsystems(cJSON *item, AppConfig &cfg, const AppConfig &defaults) {
    // fps limit
    cJSON *fps = cJSON_GetObjectItem(item, "fps_limit");
    if (fps) {
        cJSON *en = cJSON_GetObjectItem(fps, "enabled");
        cfg.fps_limit.enabled = en ? cJSON_IsTrue(en) : defaults.fps_limit.enabled;
        cJSON *val = cJSON_GetObjectItem(fps, "target_fps");
        int parsed_fps = (val && cJSON_IsNumber(val)) ? val->valueint : static_cast<int>(defaults.fps_limit.target_fps);
        cfg.fps_limit.target_fps = static_cast<uint32_t>(std::max(1, parsed_fps));
    } else {
        cfg.fps_limit = defaults.fps_limit;
    }

    // affinity
    cJSON *aff = cJSON_GetObjectItem(item, "affinity");
    if (aff) {
        cJSON *en = cJSON_GetObjectItem(aff, "enabled");
        cfg.affinity.enabled = en ? cJSON_IsTrue(en) : defaults.affinity.enabled;
        cJSON *cores = cJSON_GetObjectItem(aff, "cores");
        if (cores && cores->valuestring) {
            strlcpy(cfg.affinity.cores_str, cores->valuestring, sizeof(cfg.affinity.cores_str));
        } else {
            strlcpy(cfg.affinity.cores_str, defaults.affinity.cores_str, sizeof(cfg.affinity.cores_str));
        }
        cfg.affinity.mask = parse_cores_mask(cfg.affinity.cores_str);
    } else {
        cfg.affinity = defaults.affinity;
    }

    // cpu quota
    cJSON *quota = cJSON_GetObjectItem(item, "cpu_quota");
    if (quota) {
        cJSON *en = cJSON_GetObjectItem(quota, "enabled");
        cfg.cpu_quota.enabled = en ? cJSON_IsTrue(en) : defaults.cpu_quota.enabled;
        cJSON *util = cJSON_GetObjectItem(quota, "utilization_percent");
        int parsed_util = (util && cJSON_IsNumber(util)) ? util->valueint : static_cast<int>(defaults.cpu_quota.utilization_percent);
        cfg.cpu_quota.utilization_percent = static_cast<uint32_t>(std::clamp(parsed_util, 1, 100));
        cJSON *period = cJSON_GetObjectItem(quota, "period_us");
        int parsed_period = (period && cJSON_IsNumber(period)) ? period->valueint : static_cast<int>(defaults.cpu_quota.period_us);
        cfg.cpu_quota.period_us = static_cast<uint32_t>(std::max(1000, parsed_period));
    } else {
        cfg.cpu_quota = defaults.cpu_quota;
    }

    int cores = get_effective_core_count(cfg.affinity);
    cfg.cpu_quota.quota_us = calculate_quota_us(cfg.cpu_quota.period_us, cfg.cpu_quota.utilization_percent, cores);

    // overlay
    cJSON *ov = cJSON_GetObjectItem(item, "overlay");
    if (ov) {
        cJSON *en = cJSON_GetObjectItem(ov, "enabled");
        cfg.overlay.enabled = en ? cJSON_IsTrue(en) : defaults.overlay.enabled;

        cJSON *al = cJSON_GetObjectItem(ov, "alignment");
        cfg.overlay.alignment = al && al->valuestring ? str_to_overlay_alignment(al->valuestring) : defaults.overlay.alignment;

        cJSON *fs = cJSON_GetObjectItem(ov, "font_size");
        cfg.overlay.font_size = fs && fs->valuestring ? str_to_overlay_font_size(fs->valuestring) : defaults.overlay.font_size;

        cJSON *colors = cJSON_GetObjectItem(ov, "colors");
        if (colors) {
            cJSON *tc = cJSON_GetObjectItem(colors, "text");
            cfg.overlay.text_color = tc && tc->valuestring ? str_to_overlay_color(tc->valuestring) : defaults.overlay.text_color;
            cJSON *bg = cJSON_GetObjectItem(colors, "background");
            cfg.overlay.bg_color = bg && bg->valuestring ? str_to_overlay_color(bg->valuestring) : defaults.overlay.bg_color;
            cJSON *bd = cJSON_GetObjectItem(colors, "border");
            cfg.overlay.border_color = bd && bd->valuestring ? str_to_overlay_color(bd->valuestring) : defaults.overlay.border_color;
            cJSON *sh = cJSON_GetObjectItem(colors, "shadow");
            cfg.overlay.shadow_color = sh && sh->valuestring ? str_to_overlay_color(sh->valuestring) : defaults.overlay.shadow_color;
        } else {
            cfg.overlay.text_color = defaults.overlay.text_color;
            cfg.overlay.bg_color = defaults.overlay.bg_color;
            cfg.overlay.border_color = defaults.overlay.border_color;
            cfg.overlay.shadow_color = defaults.overlay.shadow_color;
        }

        cJSON *opacity = cJSON_GetObjectItem(ov, "opacity");
        if (opacity) {
            cJSON *bg_op = cJSON_GetObjectItem(opacity, "background");
            cfg.overlay.bg_opacity = (bg_op && cJSON_IsNumber(bg_op)) ? static_cast<uint8_t>(std::clamp(bg_op->valueint, 0, 100)) : defaults.overlay.bg_opacity;
            cJSON *bd_op = cJSON_GetObjectItem(opacity, "border");
            cfg.overlay.border_opacity = (bd_op && cJSON_IsNumber(bd_op)) ? static_cast<uint8_t>(std::clamp(bd_op->valueint, 0, 100)) : defaults.overlay.border_opacity;
            cJSON *sh_op = cJSON_GetObjectItem(opacity, "shadow");
            cfg.overlay.shadow_opacity = (sh_op && cJSON_IsNumber(sh_op)) ? static_cast<uint8_t>(std::clamp(sh_op->valueint, 0, 100)) : defaults.overlay.shadow_opacity;
        } else {
            cfg.overlay.bg_opacity = defaults.overlay.bg_opacity;
            cfg.overlay.border_opacity = defaults.overlay.border_opacity;
            cfg.overlay.shadow_opacity = defaults.overlay.shadow_opacity;
        }

        cJSON *up = cJSON_GetObjectItem(ov, "update_interval_ms");
        cfg.overlay.update_interval_ms = (up && cJSON_IsNumber(up)) ? static_cast<uint32_t>(std::max(100, up->valueint)) : defaults.overlay.update_interval_ms;

        cJSON *ox = cJSON_GetObjectItem(ov, "offset_x");
        cfg.overlay.offset_x = (ox && cJSON_IsNumber(ox)) ? ox->valueint : defaults.overlay.offset_x;

        cJSON *oy = cJSON_GetObjectItem(ov, "offset_y");
        cfg.overlay.offset_y = (oy && cJSON_IsNumber(oy)) ? oy->valueint : defaults.overlay.offset_y;

        cJSON *tmpl = cJSON_GetObjectItem(ov, "template");
        if (tmpl && tmpl->valuestring) {
            strlcpy(cfg.overlay.custom_template, tmpl->valuestring, sizeof(cfg.overlay.custom_template));
        } else {
            strlcpy(cfg.overlay.custom_template, defaults.overlay.custom_template, sizeof(cfg.overlay.custom_template));
        }
    } else {
        cfg.overlay = defaults.overlay;
    }

    // gpu spoof
    cJSON *gpu = cJSON_GetObjectItem(item, "gpu_spoof");
    if (gpu) {
        cJSON *en = cJSON_GetObjectItem(gpu, "enabled");
        bool desired_enabled = en ? cJSON_IsTrue(en) : defaults.gpu_spoof.enabled;

        cJSON *preset = cJSON_GetObjectItem(gpu, "preset");
        bool preset_applied = false;
        if (preset && preset->valuestring) {
            preset_applied = get_gpu_preset(preset->valuestring, cfg.gpu_spoof);
        }
        // preserve explicit or inherited enabled state instead of letting preset silently flip it on
        cfg.gpu_spoof.enabled = desired_enabled;

        cJSON *vendor = cJSON_GetObjectItem(gpu, "vendor");
        if (vendor && vendor->valuestring) {
            strlcpy(cfg.gpu_spoof.vendor, vendor->valuestring, sizeof(cfg.gpu_spoof.vendor));
        } else if (!preset_applied) {
            strlcpy(cfg.gpu_spoof.vendor, defaults.gpu_spoof.vendor, sizeof(cfg.gpu_spoof.vendor));
        }

        cJSON *renderer = cJSON_GetObjectItem(gpu, "renderer");
        if (renderer && renderer->valuestring) {
            strlcpy(cfg.gpu_spoof.renderer, renderer->valuestring, sizeof(cfg.gpu_spoof.renderer));
        } else if (!preset_applied) {
            strlcpy(cfg.gpu_spoof.renderer, defaults.gpu_spoof.renderer, sizeof(cfg.gpu_spoof.renderer));
        }

        cJSON *ver = cJSON_GetObjectItem(gpu, "version");
        if (ver && ver->valuestring) {
            strlcpy(cfg.gpu_spoof.version, ver->valuestring, sizeof(cfg.gpu_spoof.version));
        } else if (!preset_applied) {
            strlcpy(cfg.gpu_spoof.version, defaults.gpu_spoof.version, sizeof(cfg.gpu_spoof.version));
        }

        cJSON *ext = cJSON_GetObjectItem(gpu, "extensions");
        if (ext && ext->valuestring) {
            strlcpy(cfg.gpu_spoof.extensions, ext->valuestring, sizeof(cfg.gpu_spoof.extensions));
        } else if (!preset_applied) {
            strlcpy(cfg.gpu_spoof.extensions, defaults.gpu_spoof.extensions, sizeof(cfg.gpu_spoof.extensions));
        }

        cJSON *model = cJSON_GetObjectItem(gpu, "device_model");
        if (model && model->valuestring) {
            strlcpy(cfg.gpu_spoof.device_model, model->valuestring, sizeof(cfg.gpu_spoof.device_model));
        } else if (!preset_applied) {
            strlcpy(cfg.gpu_spoof.device_model, defaults.gpu_spoof.device_model, sizeof(cfg.gpu_spoof.device_model));
        }

        cJSON *mfg = cJSON_GetObjectItem(gpu, "device_manufacturer");
        if (mfg && mfg->valuestring) {
            strlcpy(cfg.gpu_spoof.device_manufacturer, mfg->valuestring, sizeof(cfg.gpu_spoof.device_manufacturer));
        } else if (!preset_applied) {
            strlcpy(cfg.gpu_spoof.device_manufacturer, defaults.gpu_spoof.device_manufacturer, sizeof(cfg.gpu_spoof.device_manufacturer));
        }
    } else {
        cfg.gpu_spoof = defaults.gpu_spoof;
    }

    // resolution
    cJSON *res = cJSON_GetObjectItem(item, "resolution");
    if (res) {
        cJSON *en = cJSON_GetObjectItem(res, "enabled");
        cfg.resolution.enabled = en ? cJSON_IsTrue(en) : defaults.resolution.enabled;
        cJSON *scale = cJSON_GetObjectItem(res, "scale");
        float parsed_scale = (scale && cJSON_IsNumber(scale)) ? static_cast<float>(scale->valuedouble) : defaults.resolution.scale;
        cfg.resolution.scale = std::clamp(parsed_scale, 0.05f, 1.0f);
        cJSON *fw = cJSON_GetObjectItem(res, "fixed_width");
        cfg.resolution.fixed_width = (fw && cJSON_IsNumber(fw)) ? std::max(0, fw->valueint) : defaults.resolution.fixed_width;
        cJSON *fh = cJSON_GetObjectItem(res, "fixed_height");
        cfg.resolution.fixed_height = (fh && cJSON_IsNumber(fh)) ? std::max(0, fh->valueint) : defaults.resolution.fixed_height;
        cJSON *mode = cJSON_GetObjectItem(res, "mode");
        cfg.resolution.mode = (mode && mode->valuestring) ? str_to_resolution_mode(mode->valuestring) : defaults.resolution.mode;
    } else {
        cfg.resolution = defaults.resolution;
    }

    // texture
    cJSON *tex = cJSON_GetObjectItem(item, "texture");
    if (tex) {
        cJSON *en = cJSON_GetObjectItem(tex, "enabled");
        cfg.texture.enabled = en ? cJSON_IsTrue(en) : defaults.texture.enabled;
        cJSON *ds = cJSON_GetObjectItem(tex, "downscale_factor");
        int parsed_ds = (ds && cJSON_IsNumber(ds)) ? ds->valueint : static_cast<int>(defaults.texture.downscale_factor);
        cfg.texture.downscale_factor = static_cast<uint8_t>(std::clamp(parsed_ds, 1, 16));
        cJSON *max_dim = cJSON_GetObjectItem(tex, "max_dimension");
        int parsed_max = (max_dim && cJSON_IsNumber(max_dim)) ? max_dim->valueint : static_cast<int>(defaults.texture.max_dimension);
        cfg.texture.max_dimension = static_cast<uint32_t>(std::max(0, parsed_max));
        cJSON *f16 = cJSON_GetObjectItem(tex, "force_16bit");
        cfg.texture.force_16bit = f16 ? cJSON_IsTrue(f16) : defaults.texture.force_16bit;
    } else {
        cfg.texture = defaults.texture;
    }
}

bool get_gpu_preset(const char *preset_name, GpuSpoofConfig &out_cfg) {
    if (!preset_name) return false;
    std::string name = preset_name;
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (name == "adreno-750" || name == "adreno750" || name == "sd8gen3") {
        out_cfg.enabled = true;
        out_cfg.extensions[0] = '\0';
        strlcpy(out_cfg.vendor, "Qualcomm", sizeof(out_cfg.vendor));
        strlcpy(out_cfg.renderer, "Adreno (TM) 750", sizeof(out_cfg.renderer));
        strlcpy(out_cfg.version, "OpenGL ES 3.2 V@0615.0", sizeof(out_cfg.version));
        strlcpy(out_cfg.device_model, "SM-S928B", sizeof(out_cfg.device_model));
        strlcpy(out_cfg.device_manufacturer, "samsung", sizeof(out_cfg.device_manufacturer));
        return true;
    }
    if (name == "mali-g715" || name == "malig715" || name == "dimensity9200") {
        out_cfg.enabled = true;
        out_cfg.extensions[0] = '\0';
        strlcpy(out_cfg.vendor, "ARM", sizeof(out_cfg.vendor));
        strlcpy(out_cfg.renderer, "Mali-G715 Immortalis MC11", sizeof(out_cfg.renderer));
        strlcpy(out_cfg.version, "OpenGL ES 3.2 v1.r38p0", sizeof(out_cfg.version));
        strlcpy(out_cfg.device_model, "V2241A", sizeof(out_cfg.device_model));
        strlcpy(out_cfg.device_manufacturer, "vivo", sizeof(out_cfg.device_manufacturer));
        return true;
    }
    if (name == "apple-a16" || name == "applea16" || name == "iphone14pro") {
        out_cfg.enabled = true;
        out_cfg.extensions[0] = '\0';
        strlcpy(out_cfg.vendor, "Apple", sizeof(out_cfg.vendor));
        strlcpy(out_cfg.renderer, "Apple A16 GPU", sizeof(out_cfg.renderer));
        strlcpy(out_cfg.version, "OpenGL ES 3.0", sizeof(out_cfg.version));
        strlcpy(out_cfg.device_model, "iPhone15,2", sizeof(out_cfg.device_model));
        strlcpy(out_cfg.device_manufacturer, "Apple", sizeof(out_cfg.device_manufacturer));
        return true;
    }
    if (name == "adreno-660" || name == "adreno660" || name == "sd888") {
        out_cfg.enabled = true;
        out_cfg.extensions[0] = '\0';
        strlcpy(out_cfg.vendor, "Qualcomm", sizeof(out_cfg.vendor));
        strlcpy(out_cfg.renderer, "Adreno (TM) 660", sizeof(out_cfg.renderer));
        strlcpy(out_cfg.version, "OpenGL ES 3.2 V@0502.0", sizeof(out_cfg.version));
        strlcpy(out_cfg.device_model, "SM-G998B", sizeof(out_cfg.device_model));
        strlcpy(out_cfg.device_manufacturer, "samsung", sizeof(out_cfg.device_manufacturer));
        return true;
    }
    return false;
}

bool ConfigManager::load_from_file(const std::string &path, bool force) {
    std::lock_guard<std::mutex> lock(mutex_);
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        return false;
    }

#if defined(__linux__) || defined(__ANDROID__)
    FileStamp stamp { st.st_mtim.tv_sec, st.st_mtim.tv_nsec, st.st_ino, true };
#else
    FileStamp stamp { st.st_mtime, 0, st.st_ino, true };
#endif
    if (!force && path == last_path_ && stamp == last_stamp_) {
        return true;
    }

    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        return false;
    }

    std::stringstream buffer;
    buffer << ifs.rdbuf();
    std::string json_str = buffer.str();

    cJSON *root = cJSON_Parse(json_str.c_str());
    if (!root) {
        LOGE("failed to parse %s", path.c_str());
        return false;
    }

    config_.apps.clear();
    last_path_ = path;
    last_stamp_ = stamp;

    // parse defaults
    AppConfig base_defaults;
    base_defaults.fps_limit = {false, 60};
    strlcpy(base_defaults.affinity.cores_str, "0-3", sizeof(base_defaults.affinity.cores_str));
    base_defaults.affinity.mask = parse_cores_mask("0-3");
    base_defaults.affinity.enabled = false;
    base_defaults.cpu_quota = {false, 100, 100000, 100000};

    cJSON *def = cJSON_GetObjectItem(root, "defaults");
    if (def) {
        parse_subsystems(def, config_.defaults, base_defaults);
    } else {
        config_.defaults = base_defaults;
    }

    // parse apps
    cJSON *apps = cJSON_GetObjectItem(root, "apps");
    if (apps) {
        cJSON *app_item = apps->child;
        while (app_item) {
            if (app_item->string) {
                AppConfig app_cfg;
                app_cfg.package_name = app_item->string;
                parse_subsystems(app_item, app_cfg, config_.defaults);
                config_.apps[app_cfg.package_name] = app_cfg;
            }
            app_item = app_item->next;
        }
    }

    cJSON_Delete(root);
    LOGD("loaded config with %zu apps", config_.apps.size());
    return true;
}

static cJSON *serialize_subsystems(const AppConfig &cfg) {
    cJSON *item = cJSON_CreateObject();

    cJSON *fps = cJSON_CreateObject();
    cJSON_AddBoolToObject(fps, "enabled", cfg.fps_limit.enabled);
    cJSON_AddNumberToObject(fps, "target_fps", cfg.fps_limit.target_fps);
    cJSON_AddItemToObject(item, "fps_limit", fps);

    cJSON *aff = cJSON_CreateObject();
    cJSON_AddBoolToObject(aff, "enabled", cfg.affinity.enabled);
    cJSON_AddStringToObject(aff, "cores", cfg.affinity.cores_str);
    cJSON_AddItemToObject(item, "affinity", aff);

    cJSON *quota = cJSON_CreateObject();
    cJSON_AddBoolToObject(quota, "enabled", cfg.cpu_quota.enabled);
    cJSON_AddNumberToObject(quota, "utilization_percent", cfg.cpu_quota.utilization_percent);
    cJSON_AddNumberToObject(quota, "period_us", cfg.cpu_quota.period_us);
    cJSON_AddItemToObject(item, "cpu_quota", quota);

    cJSON *ov = cJSON_CreateObject();
    cJSON_AddBoolToObject(ov, "enabled", cfg.overlay.enabled);
    cJSON_AddStringToObject(ov, "alignment", overlay_alignment_to_str(cfg.overlay.alignment));
    cJSON_AddStringToObject(ov, "font_size", overlay_font_size_to_str(cfg.overlay.font_size));

    cJSON *colors = cJSON_CreateObject();
    cJSON_AddStringToObject(colors, "text", overlay_color_to_str(cfg.overlay.text_color));
    cJSON_AddStringToObject(colors, "background", overlay_color_to_str(cfg.overlay.bg_color));
    cJSON_AddStringToObject(colors, "border", overlay_color_to_str(cfg.overlay.border_color));
    cJSON_AddStringToObject(colors, "shadow", overlay_color_to_str(cfg.overlay.shadow_color));
    cJSON_AddItemToObject(ov, "colors", colors);

    cJSON *opacity = cJSON_CreateObject();
    cJSON_AddNumberToObject(opacity, "background", cfg.overlay.bg_opacity);
    cJSON_AddNumberToObject(opacity, "border", cfg.overlay.border_opacity);
    cJSON_AddNumberToObject(opacity, "shadow", cfg.overlay.shadow_opacity);
    cJSON_AddItemToObject(ov, "opacity", opacity);

    cJSON_AddNumberToObject(ov, "update_interval_ms", cfg.overlay.update_interval_ms);
    cJSON_AddNumberToObject(ov, "offset_x", cfg.overlay.offset_x);
    cJSON_AddNumberToObject(ov, "offset_y", cfg.overlay.offset_y);
    cJSON_AddStringToObject(ov, "template", cfg.overlay.custom_template);
    cJSON_AddItemToObject(item, "overlay", ov);

    cJSON *gpu = cJSON_CreateObject();
    cJSON_AddBoolToObject(gpu, "enabled", cfg.gpu_spoof.enabled);
    cJSON_AddStringToObject(gpu, "vendor", cfg.gpu_spoof.vendor);
    cJSON_AddStringToObject(gpu, "renderer", cfg.gpu_spoof.renderer);
    cJSON_AddStringToObject(gpu, "version", cfg.gpu_spoof.version);
    cJSON_AddStringToObject(gpu, "extensions", cfg.gpu_spoof.extensions);
    cJSON_AddStringToObject(gpu, "device_model", cfg.gpu_spoof.device_model);
    cJSON_AddStringToObject(gpu, "device_manufacturer", cfg.gpu_spoof.device_manufacturer);
    cJSON_AddItemToObject(item, "gpu_spoof", gpu);

    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "enabled", cfg.resolution.enabled);
    cJSON_AddNumberToObject(res, "scale", cfg.resolution.scale);
    cJSON_AddNumberToObject(res, "fixed_width", cfg.resolution.fixed_width);
    cJSON_AddNumberToObject(res, "fixed_height", cfg.resolution.fixed_height);
    cJSON_AddStringToObject(res, "mode", resolution_mode_to_str(cfg.resolution.mode));
    cJSON_AddItemToObject(item, "resolution", res);

    cJSON *tex = cJSON_CreateObject();
    cJSON_AddBoolToObject(tex, "enabled", cfg.texture.enabled);
    cJSON_AddNumberToObject(tex, "downscale_factor", cfg.texture.downscale_factor);
    cJSON_AddNumberToObject(tex, "max_dimension", cfg.texture.max_dimension);
    cJSON_AddBoolToObject(tex, "force_16bit", cfg.texture.force_16bit);
    cJSON_AddItemToObject(item, "texture", tex);

    return item;
}

bool ConfigManager::save_to_file(const std::string &path) {
    std::lock_guard<std::mutex> lock(mutex_);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "version", 1);

    cJSON *def = serialize_subsystems(config_.defaults);
    cJSON_AddItemToObject(root, "defaults", def);

    cJSON *apps = cJSON_CreateObject();
    for (const auto &pair : config_.apps) {
        cJSON *app_item = serialize_subsystems(pair.second);
        cJSON_AddItemToObject(apps, pair.first.c_str(), app_item);
    }
    cJSON_AddItemToObject(root, "apps", apps);

    char *json_out = cJSON_Print(root);
    cJSON_Delete(root);

    if (!json_out) return false;

    // atomic file write using PID-scoped temp file, full error checks, and rename
    static std::atomic<uint64_t> s_save_seq { 0 };
    const uint64_t seq = s_save_seq.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    int pid = _getpid();
#else
    int pid = static_cast<int>(getpid());
#endif
    std::string tmp_path = path + ".tmp." + std::to_string(pid) + "." + std::to_string(seq);
    FILE *fp = fopen(tmp_path.c_str(), "w");
    if (!fp) {
        free(json_out);
        return false;
    }

    bool write_ok = (fputs(json_out, fp) != EOF) && (fflush(fp) == 0);
    if (write_ok) {
#if defined(_WIN32)
        write_ok = (_commit(_fileno(fp)) == 0);
#else
        write_ok = (fsync(fileno(fp)) == 0);
#endif
    }
    if (fclose(fp) != 0) {
        write_ok = false;
    }
    free(json_out);

    if (!write_ok) {
        remove(tmp_path.c_str());
        return false;
    }

#if !defined(_WIN32)
    chmod(tmp_path.c_str(), 0644);
#else
    remove(path.c_str());
#endif
    if (rename(tmp_path.c_str(), path.c_str()) != 0) {
        remove(tmp_path.c_str());
        return false;
    }

    struct stat st;
    if (stat(path.c_str(), &st) == 0) {
        last_path_ = path;
#if defined(__linux__) || defined(__ANDROID__)
        last_stamp_ = { st.st_mtim.tv_sec, st.st_mtim.tv_nsec, st.st_ino, true };
#else
        last_stamp_ = { st.st_mtime, 0, st.st_ino, true };
#endif
    }
    return true;
}

std::optional<AppConfig> ConfigManager::find_app_config(const std::string &package_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = config_.apps.find(package_name);
    if (it != config_.apps.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::optional<AppConfig> ConfigManager::find_app_config_with_fallback(const std::string &process_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = config_.apps.find(process_name);
    if (it != config_.apps.end()) {
        return it->second;
    }
    const std::string base_pkg = base_package_name(process_name.c_str());
    if (!base_pkg.empty() && base_pkg != process_name) {
        auto base_it = config_.apps.find(base_pkg);
        if (base_it != config_.apps.end()) {
            return base_it->second;
        }
    }
    return std::nullopt;
}

void ConfigManager::set_app_config(const AppConfig &app_cfg) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.apps[app_cfg.package_name] = app_cfg;
}

bool ConfigManager::remove_app_config(const std::string &package_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_.apps.erase(package_name) > 0;
}

ThrottlerConfig ConfigManager::get_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

AppConfig ConfigManager::get_defaults() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_.defaults;
}

void ConfigManager::set_defaults(const AppConfig &defaults) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.defaults = defaults;
}

} // namespace throttler
