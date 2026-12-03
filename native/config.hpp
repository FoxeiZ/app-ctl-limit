#ifndef ZYGISK_THROTTLER_CONFIG_HPP
#define ZYGISK_THROTTLER_CONFIG_HPP

#include "types.hpp"
#include <mutex>
#include <optional>
#include <string>
#include <sys/stat.h>

namespace throttler {

constexpr const char *DEFAULT_CONFIG_PATH = "/data/adb/modules/zygisk_throttler/config.json";

std::string base_package_name(const char *process_name);
uint64_t parse_cores_mask(const char *cores_str);
std::string format_cores_list(uint64_t mask);
int count_mask_cores(uint64_t mask);
int get_effective_core_count(const AffinityConfig &affinity);
uint32_t calculate_quota_us(uint32_t period_us, uint32_t utilization_percent, int num_cores);

const char *overlay_alignment_to_str(OverlayAlignment align);
OverlayAlignment str_to_overlay_alignment(const char *str);

const char *overlay_font_size_to_str(OverlayFontSize size);
OverlayFontSize str_to_overlay_font_size(const char *str);

const char *overlay_color_to_str(OverlayColor col);
OverlayColor str_to_overlay_color(const char *str);

const char *resolution_mode_to_str(ResolutionMode mode);
ResolutionMode str_to_resolution_mode(const char *str);

bool get_gpu_preset(const char *preset_name, GpuSpoofConfig &out_cfg);

class ConfigManager {
public:
    static ConfigManager &instance();

    bool load_from_file(const std::string &path = DEFAULT_CONFIG_PATH, bool force = false);
    bool save_to_file(const std::string &path = DEFAULT_CONFIG_PATH);

    std::optional<AppConfig> find_app_config(const std::string &package_name);
    std::optional<AppConfig> find_app_config_with_fallback(const std::string &process_name);
    void set_app_config(const AppConfig &app_cfg);
    bool remove_app_config(const std::string &package_name);

    ThrottlerConfig get_config() const;
    AppConfig get_defaults() const;
    void set_defaults(const AppConfig &defaults);

private:
    struct FileStamp {
        time_t sec = 0;
        long nsec = 0;
        uint64_t ino = 0;
        bool valid = false;

        bool operator==(const FileStamp &other) const {
            return valid == other.valid && sec == other.sec && nsec == other.nsec && ino == other.ino;
        }
    };

    ConfigManager() = default;
    mutable std::mutex mutex_;
    std::string last_path_;
    FileStamp last_stamp_;
    ThrottlerConfig config_;
};

} // namespace throttler

#endif
