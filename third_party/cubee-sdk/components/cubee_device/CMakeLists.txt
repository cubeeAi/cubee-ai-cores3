# 仅暴露 C 头与 cJSON。MQTT、Wi-Fi、NVS 等资源继续由消费工程持有。
idf_component_register(
    SRCS "src/core/device.cpp" "src/core/protocol.cpp"
         "src/core/network_recovery.cpp" "src/core/session.cpp"
    INCLUDE_DIRS "include"
    REQUIRES espressif__cjson
    PRIV_REQUIRES pthread)
target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_17)

# 低延迟是消费工程明确启用的约束，不能偷偷覆盖电池设备的全局配置。
if(CONFIG_CUBEE_DEVICE_LOW_LATENCY)
    if(NOT CONFIG_MQTT_USE_CUSTOM_CONFIG OR NOT CONFIG_MQTT_POLL_READ_TIMEOUT_MS EQUAL 50)
        message(FATAL_ERROR "Cubee low latency needs MQTT_USE_CUSTOM_CONFIG=y and MQTT_POLL_READ_TIMEOUT_MS=50")
    endif()
endif()
