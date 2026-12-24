#include "maintenance.h"
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <cubee_identity.h>
#include <psa/crypto.h>
#include <sys/time.h>
#include <atomic>
#include <memory>
#include "audio_service.h"
#include "cubee_ota.h"
#include "device_bootstrap.h"
#include "diagnostics.h"
#include "product.h"
#include "transport.h"
#include "version_telemetry.h"

extern const char signing_key[] asm("_binary_ota_signing_public_pem_start");

namespace cubee::maintenance {
namespace {
constexpr char tag[] = "CoreMaintenance";
cubee_identity_t identity{};
bool ready = false;
// 普通操作可并发；独占状态从接单一直保持到 SDK 结束或重启。
std::atomic<int> users{0};
bool Acquire(void*) {
    int idle = 0;
    if (!users.compare_exchange_strong(idle, -1))
        return false;
    if (!Session() || cubee_device_pending(Device()) || !CubeeCanUpdate()) {
        users.store(0);
        return false;
    }
    return true;
}

// SDK 会话关联非零发布票据；OTA 只接收同一代次的交付确认。
bool Publish(void*, uint64_t epoch, cubee_ota_kind_t kind, const char* body, uint32_t ticket) {
    const auto channel = kind == CUBEE_OTA_ACK     ? CUBEE_CHANNEL_ACK
                         : kind == CUBEE_OTA_EVENT ? CUBEE_CHANNEL_EVENT
                                                   : CUBEE_CHANNEL_TELEMETRY;
    return Send(epoch, channel, body, 1, ticket) == CUBEE_OK;
}

bool InitOta(AudioService& audio) {
    if (!*signing_key || psa_crypto_init() != PSA_SUCCESS)
        return false;
    cubee_ota_config_t config{};
    config.device_id = identity.device_id;
    config.product_key = kProductKey;
    config.hardware_model = kHardwareModel;
    config.chip_model = kChipModel;
    config.public_key_pem = signing_key;
    config.slot_limit = 0x3f0000;
    config.ctx = &audio;
    config.session = [](void*) -> uint64_t { return Session(); };
    config.utc_ms = [](void*) { return UtcMs(); };
    config.publish = Publish;
    config.acquire = Acquire;
    config.release = [](void*) { users.store(0); };
    config.self_test = [](void* ctx) { return static_cast<AudioService*>(ctx)->SelfTest(); };
    return cubee_ota_init(&config);
}
const cubee_identity_t* Identity() {
    // 上电自检和首次启动 MQTT 依次调用。仅首次未读到身份时允许后续重试。
    if (!identity.device_id[0] && cubee_identity_load(kProductKey, &identity) != ESP_OK) {
        cubee_identity_clear(&identity);
        return nullptr;
    }
    return &identity;
}

}  // namespace

bool ConfigureSession(cubee_session_config_t& config) {
    const auto* id = Identity();
    if (!id)
        return false;
    config.device_id = id->device_id;
    config.secret = id->secret;
    config.host = id->mqtt_host[0] ? id->mqtt_host : "mqtt.cubee.chat";
    config.port = id->mqtt_port ? id->mqtt_port : 8883;
    return true;
}

void Start(AudioService& audio) {
    const auto* id = Identity();
    ready = id && InitOta(audio);
    if (!ready) {
        ESP_LOGW(tag, "OTA disabled: check identity, signing key and ota_state");
        esp_ota_img_states_t state;
        if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
            state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_ERROR_CHECK(esp_ota_mark_app_invalid_rollback_and_reboot());
            abort();
        }
    }
    if (id)
        StartDiagnostics(id->device_id,
                         ready ? cubee_ota_version()->boot_id : VersionTelemetry::BootId());
}

bool Ready() { return ready; }
int64_t UtcMs() {
    timeval now{};
    gettimeofday(&now, nullptr);
    return now.tv_sec > 1700000000 ? int64_t(now.tv_sec) * 1000 + now.tv_usec / 1000 : 0;
}

Activity::Activity() : active_(false) {
    if (ready && cubee_ota_busy())
        return;
    int n = users.load();
    while (n >= 0) {
        if (users.compare_exchange_weak(n, n + 1)) {
            active_ = true;
            return;
        }
    }
}
Activity::~Activity() {
    if (active_)
        --users;
}

void Published(void*, uint64_t epoch, uint64_t ticket) {
    if (ready && ticket && ticket <= UINT32_MAX)
        cubee_ota_puback(epoch, ticket);
}

// 专项路由只交接原始命令，保留大整数和签名清单文本。SDK 拒绝接单时立即应答。
bool OnOta(void*, const cubee_message_t* message) {
    const auto epoch = Session();
    if (!epoch)
        return false;
    if (ready && cubee_ota_submit(message->wire, message->size))
        return true;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    char body[512];
    return root && cJSON_AddNumberToObject(root.get(), "schemaVersion", 1) &&
           cJSON_AddStringToObject(root.get(), "reqId", message->req_id) &&
           cJSON_AddBoolToObject(root.get(), "ok", false) &&
           cJSON_AddStringToObject(root.get(), "code", ready ? "BUSY" : "SAFETY_LIMIT") &&
           cJSON_AddNumberToObject(root.get(), "ts", UtcMs() / 1000) &&
           cJSON_PrintPreallocated(root.get(), body, sizeof(body), false) &&
           Send(epoch, CUBEE_CHANNEL_ACK, body) == CUBEE_OK;
}
}  // namespace cubee::maintenance
