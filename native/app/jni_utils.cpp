#include "jni_utils.hpp"
#include "../config.hpp"

#include <android/log.h>
#include <atomic>
#include <cstring>
#include <fstream>
#include <mutex>
#include <pthread.h>
#include <sstream>
#include <unistd.h>

#define TAG "ZygiskThrottlerJni"
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace throttler::jni_utils {

namespace {

std::atomic<JavaVM *> s_jvm { nullptr };
pthread_key_t s_detach_key {};
std::once_flag s_key_once;

struct ActivityReflectionCache {
    bool initialized = false;
    bool valid = false;
    jclass at_cls = nullptr;
    jmethodID cur_at_mid = nullptr;
    jfieldID m_activities_fid = nullptr;
    jmethodID map_values_mid = nullptr;
    jmethodID col_to_array_mid = nullptr;
    jfieldID rec_paused_fid = nullptr;
    jfieldID rec_activity_fid = nullptr;
};

std::mutex s_cache_mutex;
ActivityReflectionCache s_act_cache;

void detach_thread_destructor(void *ptr) {
    auto *jvm = static_cast<JavaVM *>(ptr);
    if (jvm) {
        jvm->DetachCurrentThread();
    }
}

void ensure_detach_key() {
    std::call_once(s_key_once, []() {
        pthread_key_create(&s_detach_key, detach_thread_destructor);
    });
}

bool init_activity_cache(JNIEnv *env) {
    std::lock_guard<std::mutex> lock(s_cache_mutex);
    if (s_act_cache.initialized)
        return s_act_cache.valid;

    JniLocalFrame frame(env, 16);
    if (!frame.ok())
        return false;

    jclass at_local = env->FindClass("android/app/ActivityThread");
    if (clear_if_exception(env, "FindClass ActivityThread") || !at_local) {
        return false;
    }

    jmethodID cat_mid = env->GetStaticMethodID(at_local, "currentActivityThread", "()Landroid/app/ActivityThread;");
    jfieldID m_act_fid = env->GetFieldID(at_local, "mActivities", "Landroid/util/ArrayMap;");
    if (clear_if_exception(env, "ActivityThread reflection") || !cat_mid || !m_act_fid) {
        return false;
    }

    jclass map_local = env->FindClass("android/util/ArrayMap");
    if (clear_if_exception(env, "FindClass ArrayMap") || !map_local) {
        return false;
    }
    jmethodID val_mid = env->GetMethodID(map_local, "values", "()Ljava/util/Collection;");
    if (clear_if_exception(env, "ArrayMap.values") || !val_mid) {
        return false;
    }

    jclass col_local = env->FindClass("java/util/Collection");
    if (clear_if_exception(env, "FindClass Collection") || !col_local) {
        return false;
    }
    jmethodID to_arr_mid = env->GetMethodID(col_local, "toArray", "()[Ljava/lang/Object;");
    if (clear_if_exception(env, "Collection.toArray") || !to_arr_mid) {
        return false;
    }

    s_act_cache.at_cls = static_cast<jclass>(env->NewGlobalRef(at_local));
    s_act_cache.cur_at_mid = cat_mid;
    s_act_cache.m_activities_fid = m_act_fid;
    s_act_cache.map_values_mid = val_mid;
    s_act_cache.col_to_array_mid = to_arr_mid;
    s_act_cache.initialized = true;
    s_act_cache.valid = (s_act_cache.at_cls != nullptr);
    return s_act_cache.valid;
}

} // namespace

void set_jvm(JavaVM *jvm) {
    s_jvm.store(jvm, std::memory_order_release);
    if (jvm) {
        ensure_detach_key();
    }
}

JNIEnv *get_jni_env() {
    JavaVM *jvm = s_jvm.load(std::memory_order_acquire);
    if (!jvm)
        return nullptr;

    JNIEnv *env = nullptr;
    jint res = jvm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    if (res == JNI_OK)
        return env;

    if (res == JNI_EDETACHED) {
        ensure_detach_key();
        if (jvm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
            return nullptr;
        }
        // register destructor so native render threads detach cleanly before exit
        pthread_setspecific(s_detach_key, jvm);
        return env;
    }
    return nullptr;
}

bool clear_if_exception(JNIEnv *env, const char *context) {
    if (env && env->ExceptionCheck()) {
        env->ExceptionClear();
        LOGW("JNI exception cleared in %s", context ? context : "unknown");
        return true;
    }
    return false;
}

jclass load_in_memory_dex_class(JNIEnv *env, const uint8_t *dex_bytes, size_t dex_size, const char *class_name) {
    if (!env || !dex_bytes || dex_size == 0 || !class_name)
        return nullptr;

    JniLocalFrame frame(env, 32);
    if (!frame.ok())
        return nullptr;

    jclass bb_cls = env->FindClass("java/nio/ByteBuffer");
    if (clear_if_exception(env, "FindClass ByteBuffer") || !bb_cls)
        return nullptr;

    jmethodID alloc_mid = env->GetStaticMethodID(bb_cls, "allocateDirect", "(I)Ljava/nio/ByteBuffer;");
    if (clear_if_exception(env, "ByteBuffer.allocateDirect") || !alloc_mid)
        return nullptr;

    jobject bb = env->CallStaticObjectMethod(bb_cls, alloc_mid, static_cast<jint>(dex_size));
    if (clear_if_exception(env, "allocateDirect call") || !bb)
        return nullptr;

    void *addr = env->GetDirectBufferAddress(bb);
    if (!addr)
        return nullptr;
    memcpy(addr, dex_bytes, dex_size);

    // obtain application classloader as parent
    jobject parent_loader = nullptr;
    jclass at_cls = env->FindClass("android/app/ActivityThread");
    if (!clear_if_exception(env, "FindClass ActivityThread") && at_cls) {
        jmethodID cur_app_mid = env->GetStaticMethodID(at_cls, "currentApplication", "()Landroid/app/Application;");
        if (!clear_if_exception(env, "currentApplication mid") && cur_app_mid) {
            jobject app = env->CallStaticObjectMethod(at_cls, cur_app_mid);
            if (!clear_if_exception(env, "currentApplication call") && app) {
                jclass app_cls = env->GetObjectClass(app);
                jmethodID get_cl_mid = env->GetMethodID(app_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
                if (!clear_if_exception(env, "getClassLoader mid") && get_cl_mid) {
                    parent_loader = env->CallObjectMethod(app, get_cl_mid);
                    clear_if_exception(env, "getClassLoader call");
                }
            }
        }
    }

    jclass dex_loader_cls = env->FindClass("dalvik/system/InMemoryDexClassLoader");
    if (clear_if_exception(env, "FindClass InMemoryDexClassLoader") || !dex_loader_cls)
        return nullptr;

    jmethodID ctor = env->GetMethodID(dex_loader_cls, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V");
    if (clear_if_exception(env, "InMemoryDexClassLoader ctor") || !ctor)
        return nullptr;

    jobject dex_loader = env->NewObject(dex_loader_cls, ctor, bb, parent_loader);
    if (clear_if_exception(env, "InMemoryDexClassLoader NewObject") || !dex_loader)
        return nullptr;

    jmethodID load_class_mid = env->GetMethodID(dex_loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    if (clear_if_exception(env, "loadClass mid") || !load_class_mid)
        return nullptr;

    jstring cls_name_str = env->NewStringUTF(class_name);
    if (clear_if_exception(env, "NewStringUTF class_name") || !cls_name_str)
        return nullptr;

    jobject cls = env->CallObjectMethod(dex_loader, load_class_mid, cls_name_str);
    if (clear_if_exception(env, "loadClass call") || !cls) {
        LOGE("failed to load %s from in-memory DEX", class_name);
        return nullptr;
    }

    return static_cast<jclass>(env->NewGlobalRef(cls));
}

jobject get_foreground_activity(JNIEnv *env) {
    if (!env || !init_activity_cache(env))
        return nullptr;

    JniLocalFrame frame(env, 32);
    if (!frame.ok())
        return nullptr;

    jobject at_obj = env->CallStaticObjectMethod(s_act_cache.at_cls, s_act_cache.cur_at_mid);
    if (clear_if_exception(env, "currentActivityThread") || !at_obj)
        return nullptr;

    jobject m_act_map = env->GetObjectField(at_obj, s_act_cache.m_activities_fid);
    if (clear_if_exception(env, "mActivities") || !m_act_map)
        return nullptr;

    jobject col = env->CallObjectMethod(m_act_map, s_act_cache.map_values_mid);
    if (clear_if_exception(env, "ArrayMap.values") || !col)
        return nullptr;

    jobjectArray records = static_cast<jobjectArray>(env->CallObjectMethod(col, s_act_cache.col_to_array_mid));
    if (clear_if_exception(env, "Collection.toArray") || !records)
        return nullptr;

    jsize len = env->GetArrayLength(records);
    jobject fallback_act = nullptr;

    for (jsize i = 0; i < len; ++i) {
        jobject rec = env->GetObjectArrayElement(records, i);
        if (!rec)
            continue;

        jfieldID paused_fid = nullptr;
        jfieldID act_fid = nullptr;
        {
            std::lock_guard<std::mutex> lock(s_cache_mutex);
            if (!s_act_cache.rec_paused_fid || !s_act_cache.rec_activity_fid) {
                jclass rec_cls = env->GetObjectClass(rec);
                if (rec_cls) {
                    s_act_cache.rec_paused_fid = env->GetFieldID(rec_cls, "paused", "Z");
                    clear_if_exception(env, "ActivityClientRecord.paused");
                    s_act_cache.rec_activity_fid = env->GetFieldID(rec_cls, "activity", "Landroid/app/Activity;");
                    clear_if_exception(env, "ActivityClientRecord.activity");
                    env->DeleteLocalRef(rec_cls);
                }
            }
            paused_fid = s_act_cache.rec_paused_fid;
            act_fid = s_act_cache.rec_activity_fid;
        }

        jboolean paused = paused_fid ? env->GetBooleanField(rec, paused_fid) : JNI_TRUE;
        jobject act = act_fid ? env->GetObjectField(rec, act_fid) : nullptr;
        env->DeleteLocalRef(rec);
        if (clear_if_exception(env, "read ActivityClientRecord fields")) {
            if (act)
                env->DeleteLocalRef(act);
            continue;
        }

        if (act) {
            if (!paused) {
                return frame.pop_with(act);
            }
            if (!fallback_act) {
                fallback_act = act;
            } else {
                env->DeleteLocalRef(act);
            }
        }
    }

    return frame.pop_with(fallback_act);
}

cJSON *read_app_cache_json(const std::string &package_name) {
    const std::string base_pkg = base_package_name(package_name.c_str());
    if (base_pkg.empty())
        return nullptr;

    uint32_t user_id = static_cast<uint32_t>(getuid()) / 100000U;
    std::string cache_path = "/data/user/" + std::to_string(user_id) + "/" + base_pkg + "/cache/throttler_overlay.json";
    std::ifstream ifs(cache_path);
    if (!ifs.is_open()) {
        cache_path = "/data/data/" + base_pkg + "/cache/throttler_overlay.json";
        ifs.open(cache_path);
    }
    if (!ifs.is_open())
        return nullptr;

    std::stringstream buffer;
    buffer << ifs.rdbuf();
    std::string json_str = buffer.str();
    return cJSON_Parse(json_str.c_str());
}

} // namespace throttler::jni_utils
