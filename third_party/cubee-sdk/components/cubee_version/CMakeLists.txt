# 只读取当前运行分区，不初始化升级状态或网络。
idf_component_register(SRCS "src/version.c" INCLUDE_DIRS "include"
    REQUIRES espressif__cjson
    PRIV_REQUIRES app_update bootloader_support esp_hw_support esp_partition mbedtls)
