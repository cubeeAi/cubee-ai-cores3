# 身份读取单独可用，不引入 MQTT、Wi-Fi 或升级策略。
idf_component_register(SRCS "src/identity.c" INCLUDE_DIRS "include" PRIV_REQUIRES nvs_flash)
