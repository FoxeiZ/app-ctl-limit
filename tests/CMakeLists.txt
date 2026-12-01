cmake_minimum_required(VERSION 3.22.1)
project(zygisk_throttler_host_tests C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(NATIVE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../native)

add_library(cjson_host STATIC ${NATIVE_DIR}/thirdparty/cJSON/cJSON.c)
target_include_directories(cjson_host PUBLIC ${NATIVE_DIR}/thirdparty/cJSON)

add_executable(test_core
    test_core.cpp
    ${NATIVE_DIR}/config.cpp
    ${NATIVE_DIR}/companion/cgroup_subsystem.cpp
    ${NATIVE_DIR}/companion/cpuset_subsystem.cpp
    ${NATIVE_DIR}/companion/helper_staging.cpp
    ${NATIVE_DIR}/app/template_formatter.cpp
    ${NATIVE_DIR}/cli/command.cpp
)
target_include_directories(test_core PRIVATE
    ${NATIVE_DIR}
    ${NATIVE_DIR}/thirdparty/cJSON
)
target_link_libraries(test_core PRIVATE cjson_host)

enable_testing()
add_test(NAME core_unit_tests COMMAND test_core)
