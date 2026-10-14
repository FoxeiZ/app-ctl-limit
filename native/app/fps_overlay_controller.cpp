#include "fps_overlay_controller.hpp"
#include "fps_overlay_dex.hpp"
#include "hidden_api.hpp"
#include "template_formatter.hpp"
#include "thirdparty/cJSON/cJSON.h"

#include <android/log.h>
#include <cstring>
#include <fstream>
#include <sstream>
#include <time.h>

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
    res_config_ = config.resolution;
    res_dirty_.store(res_config_.enabled, std::memory_order_release);
    enabled_ = config_.enabled;
    last_update_ns_ = 0;
    LOGI("fps overlay controller initialized: enabled=%d, interval=%u ms, template=%s",
         enabled_ ? 1 : 0, config_.update_interval_ms, config_.custom_template);
    return true;
}

void FpsOverlayController::post_specialize() {
    JNIEnv *env = get_jni_env();
    if (!env)
        return;

    exempt_hidden_apis(env);
}

void FpsOverlayController::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_ = false;
    if (jvm_ && overlay_class_ && hide_mid_) {
        JNIEnv *env = get_jni_env();
        if (env) {
            jobject act = get_foreground_activity(env);
            if (act) {
                env->CallStaticVoidMethod(overlay_class_, hide_mid_, act);
                env->DeleteLocalRef(act);
            }
            env->DeleteGlobalRef(overlay_class_);
            overlay_class_ = nullptr;
        }
    }
    dex_loaded_ = false;
}

void FpsOverlayController::set_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (enabled_ == enabled)
        return;
    enabled_ = enabled;

    if (!enabled_) {
        JNIEnv *env = get_jni_env();
        if (env && overlay_class_ && hide_mid_) {
            jobject act = get_foreground_activity(env);
            if (act) {
                env->CallStaticVoidMethod(overlay_class_, hide_mid_, act);
                env->DeleteLocalRef(act);
            }
        }
    }
}

JNIEnv *FpsOverlayController::get_jni_env() {
    if (!jvm_)
        return nullptr;
    JNIEnv *env = nullptr;
    jint res = jvm_->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    if (res == JNI_EDETACHED) {
        if (jvm_->AttachCurrentThread(&env, nullptr) != JNI_OK) {
            return nullptr;
        }
    }
    return env;
}

bool FpsOverlayController::load_dex_class(JNIEnv *env) {
    if (dex_loaded_ && overlay_class_)
        return true;

    jclass bb_cls = env->FindClass("java/nio/ByteBuffer");
    if (!bb_cls)
        return false;
    jmethodID alloc_mid = env->GetStaticMethodID(bb_cls, "allocateDirect", "(I)Ljava/nio/ByteBuffer;");
    jobject bb = env->CallStaticObjectMethod(bb_cls, alloc_mid, static_cast<jint>(sizeof(g_fps_overlay_dex)));
    if (!bb)
        return false;

    void *addr = env->GetDirectBufferAddress(bb);
    if (!addr) {
        env->DeleteLocalRef(bb);
        return false;
    }
    memcpy(addr, g_fps_overlay_dex, sizeof(g_fps_overlay_dex));

    // get app classloader as parent
    jobject parent_loader = nullptr;
    jclass at_cls = env->FindClass("android/app/ActivityThread");
    if (at_cls) {
        jmethodID cur_app_mid = env->GetStaticMethodID(at_cls, "currentApplication", "()Landroid/app/Application;");
        if (cur_app_mid) {
            jobject app = env->CallStaticObjectMethod(at_cls, cur_app_mid);
            if (app) {
                jclass app_cls = env->GetObjectClass(app);
                jmethodID get_cl_mid = env->GetMethodID(app_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
                if (get_cl_mid) {
                    parent_loader = env->CallObjectMethod(app, get_cl_mid);
                }
                env->DeleteLocalRef(app);
            }
        }
    }

    jclass dex_loader_cls = env->FindClass("dalvik/system/InMemoryDexClassLoader");
    if (!dex_loader_cls) {
        env->DeleteLocalRef(bb);
        return false;
    }

    jmethodID ctor = env->GetMethodID(dex_loader_cls, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V");
    jobject dex_loader = env->NewObject(dex_loader_cls, ctor, bb, parent_loader);
    env->DeleteLocalRef(bb);
    if (parent_loader)
        env->DeleteLocalRef(parent_loader);
    if (!dex_loader)
        return false;

    jmethodID load_class_mid = env->GetMethodID(dex_loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    jstring cls_name = env->NewStringUTF("throttler.FpsOverlay");
    jobject cls = env->CallObjectMethod(dex_loader, load_class_mid, cls_name);
    env->DeleteLocalRef(cls_name);
    env->DeleteLocalRef(dex_loader);

    if (!cls || env->ExceptionCheck()) {
        env->ExceptionClear();
        LOGE("failed to load throttler.FpsOverlay from in-memory DEX");
        return false;
    }

    overlay_class_ = static_cast<jclass>(env->NewGlobalRef(cls));
    env->DeleteLocalRef(cls);

    configure_mid_ = env->GetStaticMethodID(overlay_class_, "configure",
                                            "(Landroid/app/Activity;IIIIIIIIIII)V");
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        LOGE("failed to get configure method ID in throttler.FpsOverlay");
    }

    update_text_mid_ = env->GetStaticMethodID(overlay_class_, "updateText",
                                              "(Landroid/app/Activity;Ljava/lang/String;)V");
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        LOGE("failed to get updateText method ID in throttler.FpsOverlay");
    }

    hide_mid_ = env->GetStaticMethodID(overlay_class_, "hide",
                                       "(Landroid/app/Activity;)V");
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        LOGE("failed to get hide method ID in throttler.FpsOverlay");
    }

    apply_resolution_mid_ = env->GetStaticMethodID(overlay_class_, "applyResolutionScale",
                                                   "(Landroid/app/Activity;ZFII)V");
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        LOGW("failed to get applyResolutionScale method ID in throttler.FpsOverlay");
    }

    dex_loaded_ = (configure_mid_ && update_text_mid_ && hide_mid_);
    LOGI("in-memory DEX overlay loaded: success=%d", dex_loaded_ ? 1 : 0);
    return dex_loaded_;
}

jobject FpsOverlayController::get_foreground_activity(JNIEnv *env) {
    jclass at_cls = env->FindClass("android/app/ActivityThread");
    if (!at_cls)
        return nullptr;

    jmethodID cat_mid = env->GetStaticMethodID(at_cls, "currentActivityThread", "()Landroid/app/ActivityThread;");
    if (!cat_mid)
        return nullptr;

    jobject at_obj = env->CallStaticObjectMethod(at_cls, cat_mid);
    if (!at_obj)
        return nullptr;

    jfieldID m_act_fid = env->GetFieldID(at_cls, "mActivities", "Landroid/util/ArrayMap;");
    if (!m_act_fid) {
        env->DeleteLocalRef(at_obj);
        return nullptr;
    }

    jobject m_act_map = env->GetObjectField(at_obj, m_act_fid);
    env->DeleteLocalRef(at_obj);
    if (!m_act_map)
        return nullptr;

    jclass map_cls = env->FindClass("android/util/ArrayMap");
    jmethodID val_mid = env->GetMethodID(map_cls, "values", "()Ljava/util/Collection;");
    if (!val_mid) {
        env->DeleteLocalRef(m_act_map);
        return nullptr;
    }

    jobject col = env->CallObjectMethod(m_act_map, val_mid);
    env->DeleteLocalRef(m_act_map);
    if (!col)
        return nullptr;

    jclass col_cls = env->FindClass("java/util/Collection");
    jmethodID to_array_mid = env->GetMethodID(col_cls, "toArray", "()[Ljava/lang/Object;");
    if (!to_array_mid) {
        env->DeleteLocalRef(col);
        return nullptr;
    }

    jobjectArray records = static_cast<jobjectArray>(env->CallObjectMethod(col, to_array_mid));
    env->DeleteLocalRef(col);
    if (!records)
        return nullptr;

    jsize len = env->GetArrayLength(records);
    jobject fallback_act = nullptr;

    for (jsize i = 0; i < len; ++i) {
        jobject rec = env->GetObjectArrayElement(records, i);
        if (!rec)
            continue;

        jclass rec_cls = env->GetObjectClass(rec);
        jfieldID paused_fid = env->GetFieldID(rec_cls, "paused", "Z");
        jboolean paused = paused_fid ? env->GetBooleanField(rec, paused_fid) : JNI_TRUE;

        jfieldID act_fid = env->GetFieldID(rec_cls, "activity", "Landroid/app/Activity;");
        jobject act = act_fid ? env->GetObjectField(rec, act_fid) : nullptr;
        env->DeleteLocalRef(rec);

        if (act) {
            if (!paused) {
                env->DeleteLocalRef(records);
                if (fallback_act)
                    env->DeleteLocalRef(fallback_act);
                return act;
            }
            if (!fallback_act) {
                fallback_act = act;
            } else {
                env->DeleteLocalRef(act);
            }
        }
    }
    env->DeleteLocalRef(records);
    return fallback_act;
}

void FpsOverlayController::apply_configuration(JNIEnv *env, jobject activity) {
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
}

void FpsOverlayController::reload_config_if_needed(JNIEnv *env) {
    if (!pending_reload_.exchange(false, std::memory_order_acq_rel))
        return;

    std::string cache_path = "/data/data/" + package_name_ + "/cache/throttler_overlay.json";
    std::ifstream ifs(cache_path);
    if (!ifs.is_open())
        return;

    std::stringstream buffer;
    buffer << ifs.rdbuf();
    std::string json_str = buffer.str();
    cJSON *root = cJSON_Parse(json_str.c_str());
    if (!root)
        return;

    cJSON *en = cJSON_GetObjectItem(root, "enabled");
    if (en)
        enabled_ = cJSON_IsTrue(en);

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

    cJSON *res_obj = cJSON_GetObjectItem(root, "resolution");
    if (res_obj) {
        cJSON *en = cJSON_GetObjectItem(res_obj, "enabled");
        if (en)
            res_config_.enabled = cJSON_IsTrue(en);
        cJSON *sc = cJSON_GetObjectItem(res_obj, "scale");
        if (sc && cJSON_IsNumber(sc))
            res_config_.scale = static_cast<float>(sc->valuedouble);
        cJSON *fw = cJSON_GetObjectItem(res_obj, "fixed_width");
        if (fw && cJSON_IsNumber(fw))
            res_config_.fixed_width = fw->valueint;
        cJSON *fh = cJSON_GetObjectItem(res_obj, "fixed_height");
        if (fh && cJSON_IsNumber(fh))
            res_config_.fixed_height = fh->valueint;
        res_dirty_.store(true, std::memory_order_release);
    }

    cJSON_Delete(root);

    jobject act = get_foreground_activity(env);
    if (act) {
        if (!enabled_ && overlay_class_ && hide_mid_) {
            env->CallStaticVoidMethod(overlay_class_, hide_mid_, act);
        } else if (enabled_) {
            apply_configuration(env, act);
        }
        if (res_dirty_.exchange(false, std::memory_order_acq_rel)) {
            apply_resolution(env, act);
        }
        env->DeleteLocalRef(act);
    }
    LOGI("fps overlay config reloaded on the fly: enabled=%d, template=%s",
         enabled_ ? 1 : 0, config_.custom_template);
}

void FpsOverlayController::apply_resolution(JNIEnv *env, jobject activity) {
    if (!env || !activity || !overlay_class_ || !apply_resolution_mid_)
        return;
    env->CallStaticVoidMethod(overlay_class_, apply_resolution_mid_, activity,
                              static_cast<jboolean>(res_config_.enabled),
                              static_cast<jfloat>(res_config_.scale),
                              static_cast<jint>(res_config_.fixed_width),
                              static_cast<jint>(res_config_.fixed_height));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    LOGI("applied Java SurfaceHolder resolution scale: enabled=%d, scale=%.2f, fixed=%dx%d",
         res_config_.enabled ? 1 : 0, res_config_.scale, res_config_.fixed_width, res_config_.fixed_height);
}

void FpsOverlayController::sync_resolution(bool enabled, float scale, int32_t fixed_w, int32_t fixed_h) {
    std::lock_guard<std::mutex> lock(mutex_);
    res_config_.enabled = enabled;
    res_config_.scale = scale;
    res_config_.fixed_width = fixed_w;
    res_config_.fixed_height = fixed_h;
    res_dirty_.store(true, std::memory_order_release);
}

static inline uint64_t get_time_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + ts.tv_nsec;
}

void FpsOverlayController::on_frame(double actual_fps, double frame_time_ms, uint32_t target_fps) {
    JNIEnv *env = get_jni_env();
    if (!env)
        return;

    reload_config_if_needed(env);

    if (res_dirty_.load(std::memory_order_acquire)) {
        if (load_dex_class(env)) {
            jobject act = get_foreground_activity(env);
            if (act) {
                if (res_dirty_.exchange(false, std::memory_order_acq_rel)) {
                    apply_resolution(env, act);
                }
                env->DeleteLocalRef(act);
            }
        }
    }

    if (!enabled_)
        return;

    uint64_t now_ns = get_time_ns();
    uint64_t min_interval_ns = static_cast<uint64_t>(config_.update_interval_ms) * 1000000ULL;
    if (last_update_ns_ != 0 && (now_ns - last_update_ns_) < min_interval_ns) {
        return;
    }
    last_update_ns_ = now_ns;

    if (!load_dex_class(env))
        return;

    jobject activity = get_foreground_activity(env);
    if (!activity)
        return;

    // ensure style configuration applied
    apply_configuration(env, activity);

    FpsMetrics metrics { actual_fps, frame_time_ms, target_fps };
    std::string text = TemplateFormatter::format(config_.custom_template, metrics);

    jstring jtext = env->NewStringUTF(text.c_str());
    env->CallStaticVoidMethod(overlay_class_, update_text_mid_, activity, jtext);
    env->DeleteLocalRef(jtext);
    env->DeleteLocalRef(activity);
}

} // namespace throttler
