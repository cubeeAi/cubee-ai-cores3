#include "audio_service.h"
#include "board.h"
#include "cubee/device_bootstrap.h"
#include "network.h"
#include "cubee/maintenance.h"

#include <esp_event.h>
#include <esp_netif.h>
#include <livekit.h>
#include <nvs_flash.h>

namespace {
// MQTT 建连和媒体协商可能阻塞，独立任务处理，音量写入交给主任务。
void RunDevice(void* context) {
    RunCubeeDeviceBootstrap(*static_cast<AudioService*>(context));
    abort();
}
}  // namespace

extern "C" void app_main() {
    auto result = nvs_flash_init();
    if (result == ESP_ERR_NVS_NO_FREE_PAGES || result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // 只重置普通 NVS，独立的 factory_nvs 保留不变。
        ESP_ERROR_CHECK(nvs_flash_erase());
        result = nvs_flash_init();
    }
    ESP_ERROR_CHECK(result);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    auto& board = GetBoard();
    static AudioService audio;
    auto* codec = board.GetAudioCodec();
    codec->RestoreVolume();
    SetCubeeSpeakerVolumeActual(codec->output_volume());
    audio.Initialize(codec);
    cubee::maintenance::Start(audio);
    ConnectNetwork(board);
    ESP_ERROR_CHECK(livekit_system_init() == LIVEKIT_ERR_NONE ? ESP_OK : ESP_FAIL);
    audio.Start();
    board.Show("");
    if (xTaskCreate(RunDevice, "cubee", 16384, &audio, 4, nullptr) != pdPASS)
        abort();

    while (true) {
        {
            cubee::maintenance::Activity guard;
            if (audio.TakeWake() && guard)
                HandleCubeeWake();
            if (guard)
                ProcessVolumeCommand();
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
