#include "config.hpp"
#include "thirdparty/cJSON/cJSON.h"

#include <fstream>
#include <sstream>
#include <cstdio>
#include <unistd.h>
#include <android/log.h>

#define TAG "ZygiskThrottlerConfig"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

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
            last = strtol(p, &end, 10);
            p = end;
        }

        for (long c = start; c <= last && c < 64; ++c) {
            mask |= (1ULL << c);
        }
    }
    return mask;
}

int count_mask_cores(uint64_t mask) {
    int count = 0;
    while (mask) {
        count += (mask & 1);
        mask >>= 1;
    }
    return count > 0 ? count : 4;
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

static void parse_subsystems(cJSON *item, AppConfig &cfg, const AppConfig &defaults) {
    // fps limit
    cJSON *fps = cJSON_GetObjectItem(item, "fps_limit");
    if (fps) {
        cJSON *en = cJSON_GetObjectItem(fps, "enabled");
        cfg.fps_limit.enabled = en ? cJSON_IsTrue(en) : defaults.fps_limit.enabled;
        cJSON *val = cJSON_GetObjectItem(fps, "target_fps");
        cfg.fps_limit.target_fps = val ? val->valueint : defaults.fps_limit.target_fps;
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
            strncpy(cfg.affinity.cores_str, cores->valuestring, sizeof(cfg.affinity.cores_str) - 1);
        } else {
            strncpy(cfg.affinity.cores_str, defaults.affinity.cores_str, sizeof(cfg.affinity.cores_str) - 1);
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
        cfg.cpu_quota.utilization_percent = util ? util->valueint : defaults.cpu_quota.utilization_percent;
        cJSON *period = cJSON_GetObjectItem(quota, "period_us");
        cfg.cpu_quota.period_us = period ? period->valueint : defaults.cpu_quota.period_us;
    } else {
        cfg.cpu_quota = defaults.cpu_quota;
    }

    int cores = count_mask_cores(cfg.affinity.mask);
    cfg.cpu_quota.quota_us = calculate_quota_us(cfg.cpu_quota.period_us, cfg.cpu_quota.utilization_percent, cores);
}

bool ConfigManager::load_from_file(const std::string &path, bool force) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        return false;
    }

    if (!force && st.st_mtime == last_mtime_) {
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
    last_mtime_ = st.st_mtime;

    // parse defaults
    AppConfig base_defaults;
    base_defaults.fps_limit = {false, 60};
    strncpy(base_defaults.affinity.cores_str, "0-3", sizeof(base_defaults.affinity.cores_str));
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

    return item;
}

bool ConfigManager::save_to_file(const std::string &path) {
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

    // atomic file write using temp file and rename
    std::string tmp_path = path + ".tmp";
    FILE *fp = fopen(tmp_path.c_str(), "w");
    if (!fp) {
        free(json_out);
        return false;
    }
    fputs(json_out, fp);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    free(json_out);

    if (rename(tmp_path.c_str(), path.c_str()) != 0) {
        unlink(tmp_path.c_str());
        return false;
    }

    struct stat st;
    if (stat(path.c_str(), &st) == 0) {
        last_mtime_ = st.st_mtime;
    }
    return true;
}

std::optional<AppConfig> ConfigManager::find_app_config(const std::string &package_name) {
    auto it = config_.apps.find(package_name);
    if (it != config_.apps.end()) {
        return it->second;
    }
    return std::nullopt;
}

void ConfigManager::set_app_config(const AppConfig &app_cfg) {
    config_.apps[app_cfg.package_name] = app_cfg;
}

bool ConfigManager::remove_app_config(const std::string &package_name) {
    return config_.apps.erase(package_name) > 0;
}

} // namespace throttler
