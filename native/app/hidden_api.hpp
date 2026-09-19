#ifndef ZYGISK_THROTTLER_HIDDEN_API_HPP
#define ZYGISK_THROTTLER_HIDDEN_API_HPP

#include <jni.h>

namespace throttler {

// bypasses art hidden api restrictions using meta-reflection
bool exempt_hidden_apis(JNIEnv *env);

} // namespace throttler

#endif
