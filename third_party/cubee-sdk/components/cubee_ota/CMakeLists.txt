# OTA 是独立功能。只选版本报告不需要回滚选项、HTTP 客户端或状态分区。
idf_component_register(SRCS "src/cubee_ota.c" "src/cubee_ota_protocol.c" "src/cubee_ota_verify.c"
    INCLUDE_DIRS "include" PRIV_INCLUDE_DIRS "src"
    REQUIRES cubee_version
    PRIV_REQUIRES app_update bootloader_support esp_http_client esp_partition esp_timer efuse mbedtls nvs_flash)
if(NOT CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE OR NOT CONFIG_MBEDTLS_CERTIFICATE_BUNDLE)
    message(FATAL_ERROR "cubee_ota requires bootloader rollback and the TLS certificate bundle")
endif()
