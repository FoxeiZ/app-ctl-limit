#include "hidden_api.hpp"
#include <android/log.h>

#define TAG "ZygiskThrottlerHiddenApi"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

namespace throttler {

bool exempt_hidden_apis(JNIEnv *env) {
    if (!env)
        return false;

    // meta-reflection: invoke Class.forName and getDeclaredMethod using reflection from BootClassLoader
    jclass class_cls = env->FindClass("java/lang/Class");
    if (!class_cls) {
        LOGW("failed to find java/lang/Class");
        env->ExceptionClear();
        return false;
    }

    jmethodID for_name_mid = env->GetStaticMethodID(
        class_cls, "forName", "(Ljava/lang/String;)Ljava/lang/Class;");
    jmethodID get_declared_method_mid = env->GetMethodID(
        class_cls, "getDeclaredMethod", "(Ljava/lang/String;[Ljava/lang/Class;)Ljava/lang/reflect/Method;");
    if (!for_name_mid || !get_declared_method_mid) {
        LOGW("failed to find reflection primitives");
        env->ExceptionClear();
        return false;
    }

    jclass method_cls = env->FindClass("java/lang/reflect/Method");
    jmethodID invoke_mid = env->GetMethodID(
        method_cls, "invoke", "(Ljava/lang/Object;[Ljava/lang/Object;)Ljava/lang/Object;");
    if (!invoke_mid) {
        LOGW("failed to find Method.invoke");
        env->ExceptionClear();
        return false;
    }

    // load dalvik.system.VMRuntime via Class.forName
    jstring vm_runtime_str = env->NewStringUTF("dalvik.system.VMRuntime");
    jobject vm_runtime_cls = env->CallStaticObjectMethod(class_cls, for_name_mid, vm_runtime_str);
    env->DeleteLocalRef(vm_runtime_str);
    if (!vm_runtime_cls) {
        LOGW("failed to load dalvik.system.VMRuntime");
        env->ExceptionClear();
        return false;
    }

    // call VMRuntime.getRuntime()
    jstring get_runtime_str = env->NewStringUTF("getRuntime");
    jobjectArray empty_args = env->NewObjectArray(0, class_cls, nullptr);
    jobject get_runtime_method = env->CallObjectMethod(
        vm_runtime_cls, get_declared_method_mid, get_runtime_str, empty_args);
    env->DeleteLocalRef(get_runtime_str);
    if (!get_runtime_method) {
        LOGW("failed to get VMRuntime.getRuntime method");
        env->ExceptionClear();
        return false;
    }

    jobject vm_runtime_obj = env->CallObjectMethod(
        get_runtime_method, invoke_mid, nullptr, empty_args);
    env->DeleteLocalRef(empty_args);
    env->DeleteLocalRef(get_runtime_method);
    if (!vm_runtime_obj) {
        LOGW("failed to invoke VMRuntime.getRuntime()");
        env->ExceptionClear();
        return false;
    }

    // get setHiddenApiExemptions(String[]) method
    jclass string_cls = env->FindClass("java/lang/String");
    jclass string_array_cls = env->FindClass("[Ljava/lang/String;");
    jobjectArray param_types = env->NewObjectArray(1, class_cls, string_array_cls);
    jstring set_exemptions_str = env->NewStringUTF("setHiddenApiExemptions");
    jobject set_exemptions_method = env->CallObjectMethod(
        vm_runtime_cls, get_declared_method_mid, set_exemptions_str, param_types);
    env->DeleteLocalRef(set_exemptions_str);
    env->DeleteLocalRef(param_types);
    if (!set_exemptions_method) {
        LOGW("failed to get VMRuntime.setHiddenApiExemptions method");
        env->ExceptionClear();
        return false;
    }

    // invoke setHiddenApiExemptions(new String[]{"L"})
    jobjectArray exemptions = env->NewObjectArray(1, string_cls, nullptr);
    jstring exemption_l = env->NewStringUTF("L");
    env->SetObjectArrayElement(exemptions, 0, exemption_l);
    env->DeleteLocalRef(exemption_l);

    jobjectArray invoke_args = env->NewObjectArray(1, env->FindClass("java/lang/Object"), exemptions);
    env->CallObjectMethod(set_exemptions_method, invoke_mid, vm_runtime_obj, invoke_args);
    env->DeleteLocalRef(invoke_args);
    env->DeleteLocalRef(exemptions);
    env->DeleteLocalRef(set_exemptions_method);
    env->DeleteLocalRef(vm_runtime_obj);
    env->DeleteLocalRef(vm_runtime_cls);

    if (env->ExceptionCheck()) {
        LOGW("exception while setting hidden api exemptions");
        env->ExceptionClear();
        return false;
    }

    LOGI("successfully applied ART hidden API exemptions for process");
    return true;
}

} // namespace throttler
