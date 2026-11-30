#ifndef ZYGISK_THROTTLER_APP_MANAGER_HPP
#define ZYGISK_THROTTLER_APP_MANAGER_HPP

#include "../subsystem.hpp"
#include "../types.hpp"
#include "../zygisk.hpp"
#include "affinity_controller.hpp"
#include <vector>

namespace throttler {

class AppManager {
public:
    static AppManager &instance();

    void set_context(zygisk::Api *api, JNIEnv *env);
    bool on_pre_specialize(const char *process_name, int32_t uid);
    void on_post_specialize();

private:
    AppManager();

    zygisk::Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
    bool should_throttle_ = false;
    AppConfig active_config_;

    AffinityController affinity_controller_;
    std::vector<IAppSubsystem *> subsystems_;

    bool query_companion_config(const char *process_name, int pid, int32_t uid);
};

} // namespace throttler

#endif
