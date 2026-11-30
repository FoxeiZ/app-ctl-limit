#ifndef ZYGISK_THROTTLER_TYPES_HPP
#define ZYGISK_THROTTLER_TYPES_HPP

#include <cstdint>
#include <cstring>
#include <signal.h>
#include <string>
#include <type_traits>
#include <unordered_map>

namespace throttler {

// real-time signal offset for live fps updates
inline int get_fps_signal() {
#ifdef SIGRTMIN
    return SIGRTMIN + 5;
#else
    return 46;
#endif
}

constexpr uint32_t IPC_MAGIC = 0x5A594754; // zygt
constexpr uint16_t IPC_VERSION = 6;

enum IpcCommand : uint16_t {
    CMD_CHECK_APP = 1,
    CMD_APPLY_ROOT = 2
};

enum class OverlayAlignment : uint8_t {
    TOP_LEFT = 0,
    TOP_RIGHT = 1,
    BOTTOM_LEFT = 2,
    BOTTOM_RIGHT = 3
};

enum class OverlayFontSize : uint8_t {
    SMALL = 0,
    MEDIUM = 1,
    LARGE = 2
};

enum class OverlayColor : uint8_t {
    BLACK = 0,
    WHITE = 1,
    GREEN = 2,
    YELLOW = 3
};

struct OverlayConfig {
    bool enabled = false;
    OverlayAlignment alignment = OverlayAlignment::TOP_LEFT;
    OverlayFontSize font_size = OverlayFontSize::MEDIUM;
    OverlayColor text_color = OverlayColor::GREEN;
    OverlayColor bg_color = OverlayColor::BLACK;
    OverlayColor border_color = OverlayColor::GREEN;
    OverlayColor shadow_color = OverlayColor::BLACK;
    uint8_t bg_opacity = 60; // 0-100%
    uint8_t border_opacity = 100; // 0-100%
    uint8_t shadow_opacity = 50; // 0-100%
    uint32_t update_interval_ms = 500; // minimum 100ms
    int32_t offset_x = 0;
    int32_t offset_y = 0;
    char custom_template[128] = "%fps% FPS";
};

struct FpsLimitConfig {
    bool enabled = false;
    uint32_t target_fps = 60;
};

struct AffinityConfig {
    bool enabled = false;
    char cores_str[32] = { 0 };
    uint64_t mask = 0;
};

struct CpuQuotaConfig {
    bool enabled = false;
    uint32_t utilization_percent = 100;
    uint32_t period_us = 100000;
    uint32_t quota_us = 100000;
};

struct GpuSpoofConfig {
    bool enabled = false;
    char vendor[64] = { 0 };
    char renderer[128] = { 0 };
    char version[64] = { 0 };
    char extensions[256] = { 0 };
    char device_model[64] = { 0 };
    char device_manufacturer[64] = { 0 };
};

enum class ResolutionMode : uint8_t {
    AUTO = 0,
    BUFFER = 1,
    VIEWPORT = 2
};

struct ResolutionConfig {
    bool enabled = false;
    float scale = 1.0f;
    int32_t fixed_width = 0;
    int32_t fixed_height = 0;
    ResolutionMode mode = ResolutionMode::AUTO;
};

struct TextureConfig {
    bool enabled = false;
    uint8_t downscale_factor = 1;
    uint32_t max_dimension = 0;
    bool force_16bit = false;
};

struct AppConfig {
    std::string package_name;
    FpsLimitConfig fps_limit;
    AffinityConfig affinity;
    CpuQuotaConfig cpu_quota;
    OverlayConfig overlay;
    GpuSpoofConfig gpu_spoof;
    ResolutionConfig resolution;
    TextureConfig texture;
};

struct ThrottlerConfig {
    int version = 1;
    AppConfig defaults;
    std::unordered_map<std::string, AppConfig> apps;
};

// naturally aligned fixed-width IPC wire structures
struct IpcHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t command;
    uint32_t payload_size;
};

struct IpcCheckAppReq {
    int32_t pid;
    int32_t uid; // target app uid from preAppSpecialize, used for /data/user/<n>
    char package_name[128];
};

struct IpcCheckAppResp {
    uint64_t affinity_mask;
    uint32_t target_fps;
    uint32_t period_us;
    uint32_t quota_us;
    uint32_t overlay_update_interval_ms;
    int32_t overlay_offset_x;
    int32_t overlay_offset_y;
    float resolution_scale;
    int32_t resolution_fixed_width;
    int32_t resolution_fixed_height;
    uint32_t texture_max_dimension;
    uint8_t should_throttle;
    uint8_t fps_enabled;
    uint8_t affinity_enabled;
    uint8_t cgroup_enabled;
    uint8_t overlay_enabled;
    uint8_t overlay_alignment;
    uint8_t overlay_font_size;
    uint8_t overlay_text_color;
    uint8_t overlay_bg_color;
    uint8_t overlay_border_color;
    uint8_t overlay_shadow_color;
    uint8_t overlay_bg_opacity;
    uint8_t overlay_border_opacity;
    uint8_t overlay_shadow_opacity;
    uint8_t gpu_spoof_enabled;
    uint8_t resolution_enabled;
    uint8_t resolution_mode;
    uint8_t texture_enabled;
    uint8_t texture_downscale_factor;
    uint8_t texture_force_16bit;
    char affinity_cores[32];
    char overlay_template[128];
    char gpu_vendor[64];
    char gpu_renderer[128];
    char gpu_version[64];
    char gpu_extensions[256];
    char device_model[64];
    char device_manufacturer[64];
};

struct IpcApplyRootReq {
    int32_t pid;
    uint32_t period_us;
    uint32_t quota_us;
    uint8_t cgroup_enabled;
    uint8_t cpuset_enabled;
    uint8_t reserved[2];
    char package_name[128];
    char cpuset_cores[32];
};

struct IpcApplyRootResp {
    uint8_t success;
    char error_msg[64];
};

static_assert(std::is_trivially_copyable_v<IpcHeader>);
static_assert(std::is_trivially_copyable_v<IpcCheckAppReq>);
static_assert(std::is_trivially_copyable_v<IpcCheckAppResp>);
static_assert(std::is_trivially_copyable_v<IpcApplyRootReq>);
static_assert(std::is_trivially_copyable_v<IpcApplyRootResp>);

} // namespace throttler

#endif
