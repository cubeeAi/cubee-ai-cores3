# 会话只依赖普通协议核心，不拉入出厂分区、OTA、配网或版本组件。
idf_component_register(SRCS "src/session.cpp" INCLUDE_DIRS "include"
    REQUIRES cubee_device PRIV_REQUIRES espressif__mqtt mbedtls esp_timer esp_hw_support pthread)
target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_17)
if(NOT CONFIG_MQTT_TRANSPORT_SSL OR NOT CONFIG_MBEDTLS_CERTIFICATE_BUNDLE OR CONFIG_MQTT_DISABLE_API_LOCKS)
    message(FATAL_ERROR "cubee_session requires MQTT TLS, certificate bundle and ESP-MQTT API locks")
endif()
if(NOT CONFIG_MQTT_REPORT_DELETED_MESSAGES OR NOT CONFIG_MQTT_MSG_ID_INCREMENTAL)
    message(FATAL_ERROR "cubee_session needs MQTT_REPORT_DELETED_MESSAGES=y and MQTT_MSG_ID_INCREMENTAL=y")
endif()
