#ifndef ZYGISK_THROTTLER_TYPES_HPP
#define ZYGISK_THROTTLER_TYPES_HPP

#include <cstdint>
#include <string>
#include <unordered_map>
#include <cstring>
#include <signal.h>

namespace throttler {

// real-time signal offset for live fps updates
inline int get_fps_signal() {
    return SIGRTMIN + 5;
}

constexpr uint32_t IPC_MAGIC = 0x5A594754; // zygt
constexpr uint16_t IPC_VERSION = 1;


enum IpcCommand : uint16_t {
    CMD_CHECK_APP = 1,
    CMD_APPLY_ROOT = 2,
    CMD_PING = 3,
    CMD_LIVE_UPDATE = 4
};

struct FpsLimitConfig {
    bool enabled = false;
    uint32_t target_fps = 60;
};

struct AffinityConfig {
    bool enabled = false;
    char cores_str[32] = {0};
    uint64_t mask = 0;
};

struct CpuQuotaConfig {
    bool enabled = false;
    uint32_t utilization_percent = 100;
    uint32_t period_us = 100000;
    uint32_t quota_us = 100000;
};

struct AppConfig {
    std::string package_name;
    FpsLimitConfig fps_limit;
    AffinityConfig affinity;
    CpuQuotaConfig cpu_quota;
};

struct ThrottlerConfig {
    int version = 1;
    AppConfig defaults;
    std::unordered_map<std::string, AppConfig> apps;
};

#pragma pack(push, 1)

struct IpcHeader {
    uint32_t magic;
    uint16_t version;
    uint16_t command;
    uint32_t payload_size;
};

struct IpcCheckAppReq {
    char package_name[128];
};

struct IpcCheckAppResp {
    uint8_t should_throttle;
    uint8_t fps_enabled;
    uint32_t target_fps;
    uint8_t affinity_enabled;
    uint64_t affinity_mask;
    char affinity_cores[32];
    uint8_t cgroup_enabled;
    uint32_t period_us;
    uint32_t quota_us;
};

struct IpcApplyRootReq {
    int32_t pid;
    char package_name[128];
    uint8_t cgroup_enabled;
    uint32_t period_us;
    uint32_t quota_us;
    uint8_t cpuset_enabled;
    char cpuset_cores[32];
};

struct IpcApplyRootResp {
    uint8_t success;
    char error_msg[64];
};

#pragma pack(pop)

} // namespace throttler

#endif
