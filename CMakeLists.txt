cmake_minimum_required(VERSION 3.16)
set(IDF_TARGET esp32s3)
set(PROJECT_VER "2.5.4")
set(SDK_COMPONENTS "${CMAKE_CURRENT_LIST_DIR}/third_party/cubee-sdk/components")
if(NOT EXISTS "${SDK_COMPONENTS}/cubee_session/CMakeLists.txt")
    message(FATAL_ERROR "Missing Cubee ESP SDK. Run git submodule update --init --recursive")
endif()
list(APPEND EXTRA_COMPONENT_DIRS "${SDK_COMPONENTS}/cubee_device" "${SDK_COMPONENTS}/cubee_session"
     "${SDK_COMPONENTS}/cubee_identity" "${SDK_COMPONENTS}/cubee_provisioning"
     "${SDK_COMPONENTS}/cubee_version" "${SDK_COMPONENTS}/cubee_ota" "${SDK_COMPONENTS}/cubee_log")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(cubee_ai_cores3)
