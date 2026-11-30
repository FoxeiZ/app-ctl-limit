#include "zygisk.hpp"
#include "app/app_manager.hpp"
#include "companion/companion_manager.hpp"

#include <unistd.h>
#include <android/log.h>

#define TAG "ZygiskThrottler"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

using zygisk::Api;
using zygisk::AppSpecializeArgs;
using zygisk::ServerSpecializeArgs;

class ZygiskThrottlerModule : public zygisk::ModuleBase {
public:
    void onLoad(Api *api, JNIEnv *env) override {
        this->api = api;
        this->env = env;
        throttler::AppManager::instance().set_context(api, env);
    }

    void preAppSpecialize(AppSpecializeArgs *args) override {
        if (!args || !args->nice_name) {
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        // drop system and isolated uids across all Android user profiles (app_id outside 10000..19999)
        int app_id = args->uid % 100000;
        if (app_id < 10000 || app_id > 19999) {
            LOGD("skipping non-app process with uid %d (app_id %d)", args->uid, app_id);
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        const char *process = env->GetStringUTFChars(args->nice_name, nullptr);
        if (process && process[0] != '\0') {
            throttler::AppManager::instance().on_pre_specialize(process, static_cast<int32_t>(args->uid));
            env->ReleaseStringUTFChars(args->nice_name, process);
        } else {
            if (process) {
                env->ReleaseStringUTFChars(args->nice_name, process);
            }
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
        }
    }

    void postAppSpecialize(const AppSpecializeArgs *args) override {
        (void)args;
        throttler::AppManager::instance().on_post_specialize();
    }

    void preServerSpecialize(ServerSpecializeArgs *args) override {
        (void)args;
        // system server does not need throttling; unload
        api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
    }

private:
    Api *api = nullptr;
    JNIEnv *env = nullptr;
};

static void throttler_companion_handler(int socket_fd) {
    throttler::CompanionManager::instance().handle_connection(socket_fd);
    close(socket_fd);
}

REGISTER_ZYGISK_MODULE(ZygiskThrottlerModule)
REGISTER_ZYGISK_COMPANION(throttler_companion_handler)
