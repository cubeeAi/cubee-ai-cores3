# 日志分区由产品指定。组件不改变产品分区表，也不持有 MQTT 客户端。
idf_component_register(SRCS "src/cubee_log.c" "src/cubee_log_store.c"
                       INCLUDE_DIRS "include" REQUIRES espressif__cjson esp_partition PRIV_REQUIRES esp_hw_support)
