#ifndef ZYGISK_THROTTLER_JNI_UTILS_HPP
#define ZYGISK_THROTTLER_JNI_UTILS_HPP

#include "../thirdparty/cJSON/cJSON.h"
#include <cstddef>
#include <cstdint>
#include <jni.h>
#include <string>

namespace throttler {

class JniLocalFrame {
public:
    explicit JniLocalFrame(JNIEnv *env, jint capacity = 32)
        : env_(env) {
        if (env_ && env_->PushLocalFrame(capacity) == JNI_OK) {
            pushed_ = true;
        }
    }

    ~JniLocalFrame() {
        if (pushed_) {
            env_->PopLocalFrame(nullptr);
        }
    }

    JniLocalFrame(const JniLocalFrame &) = delete;
    JniLocalFrame &operator=(const JniLocalFrame &) = delete;

    jobject pop_with(jobject result) {
        if (!pushed_)
            return result;
        pushed_ = false;
        return env_->PopLocalFrame(result);
    }

    bool ok() const { return pushed_; }

private:
    JNIEnv *env_;
    bool pushed_ = false;
};

namespace jni_utils {

void set_jvm(JavaVM *jvm);
JNIEnv *get_jni_env();
bool clear_if_exception(JNIEnv *env, const char *context);

// loads a class from in-memory DEX bytecode and returns a global ref (or nullptr)
jclass load_in_memory_dex_class(JNIEnv *env, const uint8_t *dex_bytes, size_t dex_size, const char *class_name);

// returns a local ref to the current foreground Activity (caller must DeleteLocalRef)
jobject get_foreground_activity(JNIEnv *env);

// reads and parses throttler_overlay.json from the current Android user's app cache dir (caller owns cJSON*)
cJSON *read_app_cache_json(const std::string &package_name);

} // namespace jni_utils

} // namespace throttler

#endif
