idf_component_register(
    SRCS
        audio/audio_codec.cc
        audio/audio_service.cc
        audio/engines/afe_audio_engine.cc
        boards/common/i2c_device.cc
        boards/m5stack/core-s3/cores3_audio_codec.cc
        boards/m5stack/core-s3/deskpet_display.cc
        boards/m5stack/core-s3/deskpet_face.cc
        boards/m5stack/core-s3/m5stack_core_s3.cc
        cubee/audio_runtime_trace.cc
        cubee/device_bootstrap.cc
        cubee/maintenance.cc
        cubee/transport.cc
        cubee/diagnostics.cc
        cubee/livekit_uplink.cc
        cubee/rssi_telemetry.cc
        cubee/version_telemetry.cc
        cubee/voice_connection.cc
        cubee/voice_room_control.cc
        cubee/voice_session_control.cc
        cubee/voice_trace_control.cc
        main.cc
        network.cc
    INCLUDE_DIRS "." "audio" "boards/common" "boards/m5stack/core-s3"
    PRIV_REQUIRES cubee_session cubee_ota cubee_version cubee_log cubee_identity cubee_provisioning app_update esp_app_format
        esp_system esp_netif esp_event esp_wifi esp_timer esp_partition nvs_flash
        esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_driver_spi esp_lcd
        esp_psram esp_hw_support mbedtls bootloader_support esp_pm
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)

# 签名信任根随应用构建，私钥只存在于签名环境。
target_add_binary_data(${COMPONENT_LIB} "${CMAKE_CURRENT_SOURCE_DIR}/ota_signing_public.pem" TEXT)
