#include "hidden_api.hpp"
#include "jni_utils.hpp"
#include <android/log.h>
#include <atomic>

#define TAG "ZygiskThrottlerHiddenApi"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

namespace throttler {

bool exempt_hidden_apis(JNIEnv *env) {
    static std::atomic<bool> s_exempted { false };
    if (s_exempted.load(std::memory_order_acquire))
        return true;
    if (!env)
        return false;

    JniLocalFrame frame(env, 32);
    if (!frame.ok())
        return false;

    // meta-reflection: invoke Class.forName and getDeclaredMethod using reflection from BootClassLoader
    jclass class_cls = env->FindClass("java/lang/Class");
    if (jni_utils::clear_if_exception(env, "FindClass Class") || !class_cls) {
        LOGW("failed to find java/lang/Class");
        return false;
    }

    jmethodID for_name_mid = env->GetStaticMethodID(
        class_cls, "forName", "(Ljava/lang/String;)Ljava/lang/Class;");
    jmethodID get_declared_method_mid = env->GetMethodID(
        class_cls, "getDeclaredMethod", "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;");
    if (jni_utils::clear_if_exception(env, "Class reflection primitives") || !for_name_mid || !get_declared_method_mid) {
        LOGW("failed to find reflection primitives");
        return false;
    }

    jclass method_cls = env->FindClass("java/lang/reflect/Method");
    if (jni_utils::clear_if_exception(env, "FindClass Method") || !method_cls)
        return false;
    jmethodID invoke_mid = env->GetMethodID(
        method_cls, "invoke", "(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;");
    if (jni_utils::clear_if_exception(env, "Method.invoke") || !invoke_mid) {
        LOGW("failed to find Method.invoke");
        return false;
    }

    // load dalvik.system.VMRuntime via Class.forName
    jstring vm_runtime_str = env->NewStringUTF("dalvik.system.VMRuntime");
    jobject vm_runtime_cls = env->CallStaticObjectMethod(class_cls, for_name_mid, vm_runtime_str);
    if (jni_utils::clear_if_exception(env, "Class.forName VMRuntime") || !vm_runtime_cls) {
        LOGW("failed to load dalvik.system.VMRuntime");
        return false;
    }

    // call VMRuntime.getRuntime()
    jstring get_runtime_str = env->NewStringUTF("getRuntime");
    jobjectArray empty_args = env->NewObjectArray(0, class_cls, nullptr);
    jobject get_runtime_method = env->CallObjectMethod(
        vm_runtime_cls, get_declared_method_mid, get_runtime_str, empty_args);
    if (jni_utils::clear_if_exception(env, "getDeclaredMethod getRuntime") || !get_runtime_method) {
        LOGW("failed to get VMRuntime.getRuntime method");
        return false;
    }

    jobject vm_runtime_obj = env->CallObjectMethod(
        get_runtime_method, invoke_mid, nullptr, empty_args);
    if (jni_utils::clear_if_exception(env, "invoke getRuntime") || !vm_runtime_obj) {
        LOGW("failed to invoke VMRuntime.getRuntime()");
        return false;
    }

    // get setHiddenApiExemptions(String[]) method
    jclass string_cls = env->FindClass("java/lang/String");
    jclass string_array_cls = env->FindClass("[Ljava/lang/String;");
    jclass object_cls = env->FindClass("java/lang/Object");
    if (jni_utils::clear_if_exception(env, "FindClass String/Object") || !string_cls || !string_array_cls || !object_cls)
        return false;

    jobjectArray param_types = env->NewObjectArray(1, class_cls, string_array_cls);
    jstring set_exemptions_str = env->NewStringUTF("setHiddenApiExemptions");
    jobject set_exemptions_method = env->CallObjectMethod(
        vm_runtime_cls, get_declared_method_mid, set_exemptions_str, param_types);
    if (jni_utils::clear_if_exception(env, "getDeclaredMethod setHiddenApiExemptions") || !set_exemptions_method) {
        LOGW("failed to get VMRuntime.setHiddenApiExemptions method");
        return false;
    }

    // invoke setHiddenApiExemptions(new String[]{"L"})
    jobjectArray exemptions = env->NewObjectArray(1, string_cls, nullptr);
    jstring exemption_l = env->NewStringUTF("L");
    env->SetObjectArrayElement(exemptions, 0, exemption_l);

    jobjectArray invoke_args = env->NewObjectArray(1, object_cls, exemptions);
    env->CallObjectMethod(set_exemptions_method, invoke_mid, vm_runtime_obj, invoke_args);
    if (jni_utils::clear_if_exception(env, "invoke setHiddenApiExemptions")) {
        LOGW("exception while setting hidden api exemptions");
        return false;
    }

    s_exempted.store(true, std::memory_order_release);
    LOGI("successfully applied ART hidden API exemptions for process");
    return true;
}

} // namespace throttler
