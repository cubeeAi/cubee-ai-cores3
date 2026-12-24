#include "network.h"
#include <mutex>
#include "board.h"
#include "cubee_ota.h"
#include "cubee_provisioning.h"

#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <cubee_low_latency.h>
#include <nvs.h>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace {
struct Credentials {
    char ssid[33];
    char password[65];
};

constexpr char kNamespace[] = "cores3";
constexpr char kKey[] = "wifi";
std::atomic<bool> online{false};

// 试连成功才替换完整记录，避免断电使 SSID 和密码错配。
bool SaveNetwork(void*, const char* ssid, const char* password) {
    Credentials record{};
    if (strlcpy(record.ssid, ssid, sizeof(record.ssid)) >= sizeof(record.ssid) ||
        strlcpy(record.password, password, sizeof(record.password)) >= sizeof(record.password))
        return false;
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READWRITE, &handle) != ESP_OK)
        return false;
    bool saved = nvs_set_blob(handle, kKey, &record, sizeof(record)) == ESP_OK &&
                 nvs_commit(handle) == ESP_OK;
    nvs_close(handle);
    return saved;
}

bool LoadNetwork(wifi_config_t& station) {
    nvs_handle_t handle;
    auto err = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND)
        return false;
    ESP_ERROR_CHECK(err);
    Credentials record{};
    size_t length = sizeof(record);
    err = nvs_get_blob(handle, kKey, &record, &length);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND)
        return false;
    ESP_ERROR_CHECK(err);
    if (length != sizeof(record) || !record.ssid[0])
        return false;
    memcpy(station.sta.ssid, record.ssid, sizeof(station.sta.ssid));
    memcpy(station.sta.password, record.password, sizeof(station.sta.password));
    return true;
}

// 热点只在首次启动或本机手势确认后开放。停掉普通 STA，让 SDK 独占试连。
[[noreturn]] void Provision(Board& board) {
    const auto random_pin = esp_random() % 100000000;
    ESP_ERROR_CHECK(esp_wifi_stop());
    if (!esp_netif_create_default_wifi_ap())
        abort();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    wifi_config_t ap{};
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_AP, mac));
    char name[20], pin[12];
    snprintf(name, sizeof(name), "Cubee-%02X%02X", mac[4], mac[5]);
    snprintf(pin, sizeof(pin), "%08lu", static_cast<unsigned long>(random_pin));
    memcpy(ap.ap.ssid, name, strlen(name));
    memcpy(ap.ap.password, pin, strlen(pin));
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.max_connection = 1;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    cubee_provisioning_config_t config{};
    config.save = SaveNetwork;
    ESP_ERROR_CHECK(cubee_provisioning_start(&config));
    const auto deadline = esp_timer_get_time() + 600000000;
    while (esp_timer_get_time() < deadline && cubee_provisioning_state() != CUBEE_WIFI_SAVED) {
        board.Show((esp_timer_get_time() / 3000000) % 2 ? std::string(name) + "  " + pin
                                                        : "http://192.168.4.1");
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    const bool saved = cubee_provisioning_state() == CUBEE_WIFI_SAVED;
    board.Show(saved ? "已保存，正在重启" : "配网超时，正在重启");
    vTaskDelay(pdMS_TO_TICKS(2500));
    esp_err_t result;
    do {
        result = cubee_provisioning_stop();
        if (result == ESP_ERR_INVALID_STATE)
            vTaskDelay(pdMS_TO_TICKS(100));
    } while (result == ESP_ERR_INVALID_STATE);
    ESP_ERROR_CHECK(result);
    esp_restart();
}

// 交接前只记录 STA 事实，交接后严格按事件顺序通知 SDK。
std::mutex wifi_mutex;
std::atomic<cubee_session_t*> active{nullptr};
bool started = false, associated = false;
std::atomic<bool> paused{false}, stopped{false};
void (*rejected)() = nullptr;
void NetworkEvent(void*, esp_event_base_t base, int32_t id, void*) {
    std::lock_guard lock(wifi_mutex);
    cubee_wifi_event_t event;
    if (base == WIFI_EVENT) {
        switch (id) {
            case WIFI_EVENT_STA_START:
                started = true;
                event = CUBEE_WIFI_STARTED;
                break;
            case WIFI_EVENT_STA_CONNECTED:
                associated = true;
                event = CUBEE_WIFI_ASSOCIATED;
                break;
            case WIFI_EVENT_STA_DISCONNECTED:
                associated = false;
                online = false;
                event = CUBEE_WIFI_DOWN;
                break;
            case WIFI_EVENT_STA_STOP:
                started = associated = false;
                online = false;
                event = CUBEE_WIFI_STOPPED;
                break;
            default:
                return;
        }
    } else if (id == IP_EVENT_STA_GOT_IP) {
        online = associated;
        event = CUBEE_WIFI_GOT_IP;
    } else if (id == IP_EVENT_STA_LOST_IP) {
        online = false;
        event = CUBEE_WIFI_LOST_IP;
    } else
        return;
    if (auto* session = active.load())
        cubee_device_wifi(cubee_session_device(session), event);
    if (event == CUBEE_WIFI_STOPPED)
        stopped = true;
}

// Wi-Fi 驱动由产品操作，关联、DHCP、MQTT 以及升级期间的恢复预算由 SDK 统一决策。
void MaintainNetwork(void*) {
    cubee_action_t pending = CUBEE_IDLE;
    int64_t retry_after = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(200));
        auto* session = active.load();
        if (!session) {
            // 仅首次 SNTP 同步之前沿用配网阶段的重试。
            if (!online && esp_timer_get_time() >= retry_after) {
                ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_connect());
                retry_after = esp_timer_get_time() + 5000000;
            }
            continue;
        }
        if (pending != CUBEE_IDLE) {
            if (!stopped.exchange(false))
                continue;
            if (pending == CUBEE_REBUILD_WIFI) {
                ESP_ERROR_CHECK(esp_wifi_deinit());
                wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
                ESP_ERROR_CHECK(esp_wifi_init(&init));
                ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
                ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
                ESP_ERROR_CHECK_WITHOUT_ABORT(cubee_low_latency_apply_sta());
                wifi_config_t station{};
                if (!LoadNetwork(station))
                    abort();
                ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &station));
            }
            ESP_ERROR_CHECK(esp_wifi_start());
            pending = CUBEE_IDLE;
        }
        if (paused)
            continue;
        cubee_action_t action = CUBEE_IDLE;
        const auto rc = cubee_session_service(session, cubee_ota_busy(), &action);
        if (rc == CUBEE_REJECTED) {
            paused = true;
            rejected();
            continue;
        }
        if (rc != CUBEE_OK && rc != CUBEE_AGAIN)
            ESP_LOGW("CubeeNetwork", "session service: %d", rc);
        if (action == CUBEE_CONNECT_WIFI && esp_wifi_connect() != ESP_OK)
            cubee_device_wifi(cubee_session_device(session), CUBEE_WIFI_DOWN);
        if (action == CUBEE_RESTART_WIFI || action == CUBEE_REBUILD_WIFI) {
            stopped = false;
            ESP_ERROR_CHECK(esp_wifi_stop());
            pending = action;
        }
    }
}
}  // namespace

void UseCubeeSession(cubee_session_t* session, void (*on_rejected)()) {
    std::lock_guard lock(wifi_mutex);
    auto* device = cubee_session_device(session);
    if (started)
        cubee_device_wifi(device, CUBEE_WIFI_STARTED);
    if (associated)
        cubee_device_wifi(device, CUBEE_WIFI_ASSOCIATED);
    if (online)
        cubee_device_wifi(device, CUBEE_WIFI_GOT_IP);
    rejected = on_rejected;
    active.store(session);
}
void ResumeCubeeSession() { paused = false; }

// 启动时允许轻触切换网络，已有网络连不上时保持重试，不自动暴露配置页。
void ConnectNetwork(Board& board) {
    if (!esp_netif_create_default_wifi_sta())
        abort();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, NetworkEvent, nullptr));
    ESP_ERROR_CHECK(
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, NetworkEvent, nullptr));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    // 只调整常供电 STA 的省电策略，驱动不支持时仍允许配网和连接。
    ESP_ERROR_CHECK_WITHOUT_ABORT(cubee_low_latency_apply_sta());
    wifi_config_t station{};
    const bool known = LoadNetwork(station);
    if (known)
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &station));
    ESP_ERROR_CHECK(esp_wifi_start());
    if (!known)
        Provision(board);
    board.Show("连接 Wi-Fi | 轻触配网");
    auto start = esp_timer_get_time();
    int64_t next_attempt = start;
    while (!online.load() || esp_timer_get_time() - start < 5500000) {
        if (board.PollTouch() == Board::Touch::Tap)
            Provision(board);
        if (!online.load() && esp_timer_get_time() >= next_attempt) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_connect());
            next_attempt = esp_timer_get_time() + 5000000;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (xTaskCreate(MaintainNetwork, "wifi", 6144, nullptr, 3, nullptr) != pdPASS)
        abort();
}
