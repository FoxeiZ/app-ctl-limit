cmake_minimum_required(VERSION 3.22.1)
project(zygisk_throttler C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

macro(strip_and_move NAME)
    add_custom_command(TARGET ${NAME} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory ${DEBUG_SYMBOLS_PATH}
            COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${NAME}> ${DEBUG_SYMBOLS_PATH}/$<TARGET_FILE_NAME:${NAME}>
            COMMAND ${CMAKE_STRIP} --strip-all $<TARGET_FILE:${NAME}>
    )
endmacro()

set(CXX_FLAGS "${CXX_FLAGS} -fno-exceptions -fno-rtti -fvisibility=hidden -fvisibility-inlines-hidden")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${CXX_FLAGS}")

# cJSON static library from official submodule
add_library(cjson_static STATIC thirdparty/cJSON/cJSON.c)
target_include_directories(cjson_static PUBLIC thirdparty/cJSON)

# official ByteDance ShadowHook static library
set(SH_DIR ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/shadowhook/shadowhook/src/main/cpp)
if(ANDROID_ABI STREQUAL "arm64-v8a")
    set(SH_ARCH_DIR ${SH_DIR}/arch/arm64)
elseif(ANDROID_ABI STREQUAL "armeabi-v7a")
    set(SH_ARCH_DIR ${SH_DIR}/arch/arm)
else()
    message(FATAL_ERROR "Unsupported ANDROID_ABI for ShadowHook: ${ANDROID_ABI}")
endif()

file(GLOB SH_SRC
    ${SH_DIR}/*.c
    ${SH_ARCH_DIR}/*.c
    ${SH_ARCH_DIR}/*.S
    ${SH_DIR}/common/*.c
    ${SH_DIR}/third_party/*/*.c
)

add_library(shadowhook_static STATIC ${SH_SRC})
target_compile_features(shadowhook_static PRIVATE c_std_11)
target_include_directories(shadowhook_static PUBLIC
    ${SH_DIR}/include
)
target_include_directories(shadowhook_static PRIVATE
    ${SH_DIR}
    ${SH_ARCH_DIR}
    ${SH_DIR}/common
    ${SH_DIR}/third_party/xdl
    ${SH_DIR}/third_party/bsd
    ${SH_DIR}/third_party/lss
)
target_link_libraries(shadowhook_static PRIVATE log)

include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/cJSON
    ${SH_DIR}/include
)

# zygisk module shared library
add_library(${MODULE_NAME} SHARED
    main.cpp
    config.cpp
    companion/cgroup_subsystem.cpp
    companion/cpuset_subsystem.cpp
    companion/companion_manager.cpp
    app/affinity_controller.cpp
    app/fps_limiter_controller.cpp
    app/graphics_hooks.cpp
    app/app_manager.cpp
    app/hidden_api.cpp
    app/jni_utils.cpp
    app/hook_registry.cpp
    app/dlopen_wrap.c
    app/template_formatter.cpp
    app/fps_overlay_controller.cpp
    app/gpu_spoof_controller.cpp
    app/resolution_controller.cpp
    app/texture_controller.cpp
)
target_compile_definitions(${MODULE_NAME} PRIVATE ZYGISK_THROTTLER_DEBUG=$<IF:$<CONFIG:Debug>,1,0>)
target_link_libraries(${MODULE_NAME} PRIVATE shadowhook_static cjson_static log dl)
# temporary-root builds: stage the ShadowHook helper through the app's
# code_cache when the module's system/lib64 was never mounted (late load)
target_link_options(${MODULE_NAME} PRIVATE -Wl,--wrap=dlopen)
strip_and_move(${MODULE_NAME})

# standalone zctl cli utility
add_executable(zctl
    cli/main.cpp
    cli/command.cpp
    cli/live_sync.cpp
    config.cpp
    companion/cgroup_subsystem.cpp
    companion/cpuset_subsystem.cpp
)
target_link_libraries(zctl PRIVATE cjson_static log)
strip_and_move(zctl)

# shadowhook nothing helper library for linker structure scanning
add_library(shadowhook_nothing SHARED
    thirdparty/shadowhook/shadowhook/src/main/cpp/nothing/sh_nothing.c
)
target_compile_options(shadowhook_nothing PRIVATE -Oz -fno-ident -fno-unwind-tables -fno-asynchronous-unwind-tables)
target_link_options(shadowhook_nothing PRIVATE -Wl,-z,max-page-size=16384 -Wl,--strip-all -Wl,--as-needed -Wl,--hash-style=sysv -Wl,--build-id=none -Wl,-nostdlib -nostartfiles -nodefaultlibs)
strip_and_move(shadowhook_nothing)

