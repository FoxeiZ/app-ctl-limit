#include "fps_overlay_controller.hpp"
#include "fps_limiter_controller.hpp"
#include "fps_overlay_dex.hpp"
#include "hidden_api.hpp"
#include "jni_utils.hpp"
#include "template_formatter.hpp"
#include "thirdparty/cJSON/cJSON.h"

#include <android/log.h>
#include <cstring>
#include <fstream>
#include <sstream>
#include <time.h>
#include <unistd.h>

#define TAG "ZygiskThrottlerOverlay"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler {

FpsOverlayController &FpsOverlayController::instance() {
    static FpsOverlayController controller;
    return controller;
}

bool FpsOverlayController::init(const AppConfig &config) {
    std::lock_guard<std::mutex> lock(mutex_);
    package_name_ = config.package_name;
    config_ = config.overlay;
    enabled_.store(config_.enabled, std::memory_order_release);
    last_update_ns_ = 0;
    style_dirty_ = true;
    LOGI("fps overlay controller initialized: enabled=%d, interval=%u ms, template=%s",
         config_.enabled ? 1 : 0, config_.update_interval_ms, config_.custom_template);
    return true;
}

void FpsOverlayController::post_specialize() {
    JNIEnv *env = jni_utils::get_jni_env();
    if (!env)
        return;

    exempt_hidden_apis(env);
}

void FpsOverlayController::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_.store(false, std::memory_order_release);
    if (overlay_class_ && hide_mid_) {
        JNIEnv *env = jni_utils::get_jni_env();
        if (env) {
            jobject act = jni_utils::get_foreground_activity(env);
            if (act) {
                env->CallStaticVoidMethod(overlay_class_, hide_mid_, act);
                jni_utils::clear_if_exception(env, "FpsOverlay.hide");
                env->DeleteLocalRef(act);
            }
            env->DeleteGlobalRef(overlay_class_);
            overlay_class_ = nullptr;
        }
    }
    if (last_activity_weak_) {
        JNIEnv *env = jni_utils::get_jni_env();
        if (env) {
            env->DeleteWeakGlobalRef(last_activity_weak_);
        }
        last_activity_weak_ = nullptr;
    }
    dex_loaded_ = false;
    style_dirty_ = true;
}

void FpsOverlayController::set_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (enabled_.load(std::memory_order_acquire) == enabled)
        return;
    enabled_.store(enabled, std::memory_order_release);

    if (!enabled && overlay_class_ && hide_mid_) {
        JNIEnv *env = jni_utils::get_jni_env();
        if (env) {
            jobject act = jni_utils::get_foreground_activity(env);
            if (act) {
                env->CallStaticVoidMethod(overlay_class_, hide_mid_, act);
                jni_utils::clear_if_exception(env, "FpsOverlay.hide");
                env->DeleteLocalRef(act);
            }
        }
    }
}

bool FpsOverlayController::load_dex_class_locked(JNIEnv *env) {
    if (dex_loaded_ && overlay_class_)
        return true;

    jclass cls = jni_utils::load_in_memory_dex_class(
        env, g_fps_overlay_dex, sizeof(g_fps_overlay_dex), "throttler.FpsOverlay");
    if (!cls)
        return false;

    overlay_class_ = cls;
    configure_mid_ = env->GetStaticMethodID(overlay_class_, "configure",
                                            "(Landroid/app/Activity;IIIIIIIIIII)V");
    if (jni_utils::clear_if_exception(env, "FpsOverlay.configure mid")) {
        LOGE("failed to get configure method ID in throttler.FpsOverlay");
    }

    update_text_mid_ = env->GetStaticMethodID(overlay_class_, "updateText",
                                              "(Landroid/app/Activity;Ljava/lang/String;)V");
    if (jni_utils::clear_if_exception(env, "FpsOverlay.updateText mid")) {
        LOGE("failed to get updateText method ID in throttler.FpsOverlay");
    }

    hide_mid_ = env->GetStaticMethodID(overlay_class_, "hide",
                                       "(Landroid/app/Activity;)V");
    if (jni_utils::clear_if_exception(env, "FpsOverlay.hide mid")) {
        LOGE("failed to get hide method ID in throttler.FpsOverlay");
    }

    dex_loaded_ = (configure_mid_ && update_text_mid_ && hide_mid_);
    LOGI("in-memory DEX overlay loaded: success=%d", dex_loaded_ ? 1 : 0);
    return dex_loaded_;
}

void FpsOverlayController::apply_configuration_locked(JNIEnv *env, jobject activity) {
    if (!dex_loaded_ || !overlay_class_ || !configure_mid_ || !activity)
        return;

    env->CallStaticVoidMethod(overlay_class_, configure_mid_,
                              activity,
                              static_cast<jint>(config_.alignment),
                              static_cast<jint>(config_.font_size),
                              static_cast<jint>(config_.text_color),
                              static_cast<jint>(config_.bg_color),
                              static_cast<jint>(config_.border_color),
                              static_cast<jint>(config_.shadow_color),
                              static_cast<jint>(config_.bg_opacity),
                              static_cast<jint>(config_.border_opacity),
                              static_cast<jint>(config_.shadow_opacity),
                              static_cast<jint>(config_.offset_x),
                              static_cast<jint>(config_.offset_y));
    jni_utils::clear_if_exception(env, "FpsOverlay.configure");
}

void FpsOverlayController::reload_config_if_needed_locked(JNIEnv *env) {
    bool should_reload = consume_overlay_reload_flag() ||
                         pending_reload_.exchange(false, std::memory_order_acq_rel);
    if (!should_reload)
        return;

    uint32_t user_id = static_cast<uint32_t>(getuid()) / 100000U;
    std::string cache_path = "/data/user/" + std::to_string(user_id) + "/" + package_name_ + "/cache/throttler_overlay.json";
    std::ifstream ifs(cache_path);
    if (!ifs.is_open()) {
        cache_path = "/data/data/" + package_name_ + "/cache/throttler_overlay.json";
        ifs.open(cache_path);
    }
    if (!ifs.is_open())
        return;

    std::stringstream buffer;
    buffer << ifs.rdbuf();
    std::string json_str = buffer.str();
    cJSON *root = cJSON_Parse(json_str.c_str());
    if (!root)
        return;

    cJSON *en = cJSON_GetObjectItem(root, "enabled");
    if (en) {
        config_.enabled = cJSON_IsTrue(en);
        enabled_.store(config_.enabled, std::memory_order_release);
    }

    cJSON *al = cJSON_GetObjectItem(root, "alignment");
    if (al && al->valueint >= 0 && al->valueint <= 3) {
        config_.alignment = static_cast<OverlayAlignment>(al->valueint);
    }

    cJSON *fs = cJSON_GetObjectItem(root, "font_size");
    if (fs && fs->valueint >= 0 && fs->valueint <= 2) {
        config_.font_size = static_cast<OverlayFontSize>(fs->valueint);
    }

    cJSON *tc = cJSON_GetObjectItem(root, "text_color");
    if (tc)
        config_.text_color = static_cast<OverlayColor>(tc->valueint);

    cJSON *bg = cJSON_GetObjectItem(root, "bg_color");
    if (bg)
        config_.bg_color = static_cast<OverlayColor>(bg->valueint);

    cJSON *bd = cJSON_GetObjectItem(root, "border_color");
    if (bd)
        config_.border_color = static_cast<OverlayColor>(bd->valueint);

    cJSON *sh = cJSON_GetObjectItem(root, "shadow_color");
    if (sh)
        config_.shadow_color = static_cast<OverlayColor>(sh->valueint);

    cJSON *bg_op = cJSON_GetObjectItem(root, "bg_opacity");
    if (bg_op)
        config_.bg_opacity = static_cast<uint8_t>(bg_op->valueint);

    cJSON *bd_op = cJSON_GetObjectItem(root, "border_opacity");
    if (bd_op)
        config_.border_opacity = static_cast<uint8_t>(bd_op->valueint);

    cJSON *sh_op = cJSON_GetObjectItem(root, "shadow_opacity");
    if (sh_op)
        config_.shadow_opacity = static_cast<uint8_t>(sh_op->valueint);

    cJSON *up = cJSON_GetObjectItem(root, "update_interval_ms");
    if (up && up->valueint >= 100)
        config_.update_interval_ms = up->valueint;

    cJSON *tmpl = cJSON_GetObjectItem(root, "template");
    if (tmpl && tmpl->valuestring) {
        strlcpy(config_.custom_template, tmpl->valuestring, sizeof(config_.custom_template));
    }

    cJSON *offset_x = cJSON_GetObjectItem(root, "offset_x");
    if (offset_x)
        config_.offset_x = offset_x->valueint;

    cJSON *offset_y = cJSON_GetObjectItem(root, "offset_y");
    if (offset_y)
        config_.offset_y = offset_y->valueint;

    cJSON_Delete(root);
    style_dirty_ = true;

    bool is_enabled = enabled_.load(std::memory_order_acquire);
    jobject act = jni_utils::get_foreground_activity(env);
    if (act) {
        if (!is_enabled && overlay_class_ && hide_mid_) {
            env->CallStaticVoidMethod(overlay_class_, hide_mid_, act);
            jni_utils::clear_if_exception(env, "FpsOverlay.hide");
        } else if (is_enabled && load_dex_class_locked(env)) {
            apply_configuration_locked(env, act);
            style_dirty_ = false;
        }
        env->DeleteLocalRef(act);
    }
    LOGI("fps overlay config reloaded on the fly: enabled=%d, template=%s",
         is_enabled ? 1 : 0, config_.custom_template);
}

static inline uint64_t get_time_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + ts.tv_nsec;
}

void FpsOverlayController::on_frame(double actual_fps, double frame_time_ms, uint32_t target_fps) {
    JNIEnv *env = jni_utils::get_jni_env();
    if (!env)
        return;

    std::lock_guard<std::mutex> lock(mutex_);
    reload_config_if_needed_locked(env);

    if (!enabled_.load(std::memory_order_acquire))
        return;

    uint64_t now_ns = get_time_ns();
    uint64_t min_interval_ns = static_cast<uint64_t>(config_.update_interval_ms) * 1000000ULL;
    if (last_update_ns_ != 0 && (now_ns - last_update_ns_) < min_interval_ns) {
        return;
    }
    last_update_ns_ = now_ns;

    if (!load_dex_class_locked(env))
        return;

    jobject activity = jni_utils::get_foreground_activity(env);
    if (!activity)
        return;

    // apply style only on first attach, live config reload, or foreground Activity change
    bool activity_changed = !last_activity_weak_ || !env->IsSameObject(last_activity_weak_, activity);
    if (style_dirty_ || activity_changed) {
        apply_configuration_locked(env, activity);
        if (last_activity_weak_) {
            env->DeleteWeakGlobalRef(last_activity_weak_);
        }
        last_activity_weak_ = env->NewWeakGlobalRef(activity);
        style_dirty_ = false;
    }

    FpsMetrics metrics { actual_fps, frame_time_ms, target_fps };
    std::string text = TemplateFormatter::format(config_.custom_template, metrics);

    jstring jtext = env->NewStringUTF(text.c_str());
    if (jtext) {
        env->CallStaticVoidMethod(overlay_class_, update_text_mid_, activity, jtext);
        jni_utils::clear_if_exception(env, "FpsOverlay.updateText");
        env->DeleteLocalRef(jtext);
    }
    env->DeleteLocalRef(activity);
}

} // namespace throttler
