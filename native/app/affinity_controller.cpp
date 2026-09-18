#include "affinity_controller.hpp"

#include <android/log.h>
#include <unistd.h>

#define TAG "ZygiskThrottlerAffinity"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

void AffinityController::setup_cpu_set() {
    CPU_ZERO(&cpu_set_);
    for (int i = 0; i < 64; ++i) {
        if (mask_ & (1ULL << i)) {
            CPU_SET(i, &cpu_set_);
        }
    }
}

bool AffinityController::init(const AppConfig &config) {
    enabled_ = config.affinity.enabled;
    mask_ = config.affinity.mask;

    if (enabled_ && mask_ != 0) {
        setup_cpu_set();
        LOGI("affinity controller initialized with mask: 0x%llX", static_cast<unsigned long long>(mask_));
    }
    return true;
}

void AffinityController::post_specialize() {
    if (!enabled_ || mask_ == 0)
        return;

    // apply affinity to calling main thread; child threads will inherit
    if (sched_setaffinity(0, sizeof(cpu_set_t), &cpu_set_) != 0) {
        LOGE("failed to set thread affinity for pid %d", getpid());
    } else {
        LOGI("applied affinity 0x%llX to pid %d", static_cast<unsigned long long>(mask_), getpid());
    }
}

void AffinityController::shutdown() {
    enabled_ = false;
}

} // namespace throttler
