#ifndef ZYGISK_THROTTLER_APP_MANAGER_HPP
#define ZYGISK_THROTTLER_APP_MANAGER_HPP

#include "../types.hpp"
#include "../subsystem.hpp"
#include "../zygisk.hpp"
#include <vector>
#include <memory>
#include <string>

namespace throttler {

class AppManager {
public:
    static AppManager &instance();

    void set_context(zygisk::Api *api, JNIEnv *env);
    bool on_pre_specialize(const char *process_name);
    void on_post_specialize();

private:
    AppManager();

    zygisk::Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
    bool should_throttle_ = false;
    AppConfig active_config_;

    std::vector<std::unique_ptr<IAppSubsystem>> subsystems_;

    bool query_companion_config(const char *process_name);
    bool notify_companion_pid(int pid);
};

} // namespace throttler

#endif
