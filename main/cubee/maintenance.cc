#include "maintenance.h"
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <psa/crypto.h>
#include <sys/time.h>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include "audio_service.h"
#include "command_envelope.h"
#include "cubee_identity.h"
#include "cubee_ota.h"
#include "device_bootstrap.h"
#include "diagnostics.h"
#include "version_telemetry.h"

extern const char signing_key[] asm("_binary_ota_signing_public_pem_start");

namespace cubee::maintenance {
namespace {
constexpr char tag[] = "CoreMaintenance";
std::string device, prefix;
bool ready = false;
std::atomic<uint32_t> generation{0};
uint32_t serial = 0;
std::mutex lifetime;
esp_mqtt_client_handle_t client = nullptr;

// 普通操作可并发；独占状态从接单一直保持到 SDK 结束或重启。
std::atomic<int> users{0};
std::atomic<uint32_t> submitted{0}, drained{0};

bool Acquire(void*) {
    int idle = 0;
    if (!users.compare_exchange_strong(idle, -1))
        return false;
    if (!generation || submitted.load() != drained.load() || !CubeeCanUpdate()) {
        users.store(0);
        return false;
    }
    return true;
}

// 票据发布在 MQTT 任务分配报文 ID，避免 PUBACK 先于映射建立。
// 只有 MQTT 任务读写 packet；回收发生在确认、删除或旧客户端销毁以后。
struct Pending {
    std::atomic<bool> used{false};
    uint32_t epoch, ticket;
    int packet = 0;
    std::string topic, body;
};
std::array<Pending, 8> pending;

bool Publish(void*, uint64_t session, cubee_ota_kind_t kind, const char* body, uint32_t ticket) {
    const char* topic = kind == CUBEE_OTA_ACK     ? "cmd/ack"
                        : kind == CUBEE_OTA_EVENT ? "event"
                                                  : "telemetry";
    if (!ticket)
        return Send(session, topic, body, 1);
    std::lock_guard lock(lifetime);
    if (!client || !session || session != generation.load())
        return false;
    for (auto& p : pending) {
        if (p.used.exchange(true))
            continue;
        p.epoch = session;
        p.ticket = ticket;
        p.topic = prefix + topic;
        p.body = body;
        esp_mqtt_event_t event{};
        event.client = client;
        event.data = reinterpret_cast<char*>(&p);
        if (esp_mqtt_dispatch_custom_event(client, &event) == ESP_OK)
            return true;
        p.used.store(false);
        return false;
    }
    return false;
}

bool InitOta(AudioService& audio) {
    if (!*signing_key || psa_crypto_init() != PSA_SUCCESS)
        return false;
    cubee_ota_config_t config{};
    config.device_id = device.c_str();
    config.product_key = "CUAIJHKHGYTH";
    config.hardware_model = "CB-VRB-001";
    config.chip_model = "ESP32-S3";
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
}  // namespace

void Start(AudioService& audio) {
    cubee_identity_t identity{};
    if (cubee_identity_load("CUAIJHKHGYTH", &identity) == ESP_OK) {
        device = identity.device_id;
        prefix = "cubee/" + device + "/";
    }
    cubee_identity_clear(&identity);
    ready = !device.empty() && InitOta(audio);
    if (!ready) {
        ESP_LOGW(tag, "OTA disabled: check identity, signing key and ota_state");
        esp_ota_img_states_t state;
        if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
            state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_ERROR_CHECK(esp_ota_mark_app_invalid_rollback_and_reboot());
            abort();
        }
    }
    if (!device.empty())
        StartDiagnostics(device.c_str(),
                         ready ? cubee_ota_version()->boot_id : VersionTelemetry::BootId());
}

bool Ready() { return ready; }
uint32_t Session() { return generation.load(); }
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
Activity::~Activity() { Release(); }
void Activity::Release() {
    if (active_) {
        --users;
        active_ = false;
    }
}
void Submitted() { ++submitted; }
uint32_t Snapshot() { return submitted.load(); }
void Drained(uint32_t snapshot) { drained.store(snapshot); }

// 生命周期锁只供后台发布和停机使用。任何 MQTT 回调都不能等待该锁。
void Attach(esp_mqtt_client_handle_t handle) {
    std::lock_guard lock(lifetime);
    client = handle;
    if (!++serial)
        ++serial;
    generation.store(serial);
}
void Offline() { generation.store(0); }
void Detach() {
    std::lock_guard lock(lifetime);
    Offline();
    client = nullptr;
}
void Stopped() {
    for (auto& p : pending) {
        p.packet = 0;
        p.used.store(false);
    }
}

bool Send(uint32_t epoch, const char* topic, const char* json, int qos) {
    std::lock_guard lock(lifetime);
    if (!client || !epoch || epoch != Session())
        return false;
    const auto path = prefix + topic;
    // 日志不进可靠发件箱；控制和升级消息优先。
    if (!qos)
        return esp_mqtt_client_get_outbox_size(client) == 0 &&
               esp_mqtt_client_publish(client, path.c_str(), json, 0, 0, 0) == 0 &&
               epoch == Session();
    return esp_mqtt_client_enqueue(client, path.c_str(), json, 0, qos, 0, true) >= 0 &&
           epoch == Session();
}

void Dispatch(esp_mqtt_event_t* event) {
    for (auto& p : pending) {
        if (event->data != reinterpret_cast<char*>(&p) || !p.used.load())
            continue;
        if (p.epoch == Session())
            p.packet = esp_mqtt_client_enqueue(event->client, p.topic.c_str(), p.body.c_str(), 0, 1,
                                               0, true);
        if (p.packet <= 0) {
            p.packet = 0;
            p.used.store(false);
        }
        return;
    }
}

void Published(int packet, bool deleted) {
    if (packet <= 0)
        return;
    for (auto& p : pending) {
        if (p.packet != packet)
            continue;
        if (!deleted && p.epoch == Session())
            cubee_ota_puback(p.epoch, p.ticket);
        p.packet = 0;
        p.used.store(false);
        return;
    }
}

// 回调中的拒绝直接用当前客户端。后台回执必须核对接单连接代次。
void Reply(esp_mqtt_client_handle_t source, uint32_t epoch, const char* req, const char* code) {
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    char body[1024];
    if (!root || !cJSON_AddNumberToObject(root.get(), "schemaVersion", 1) ||
        !cJSON_AddStringToObject(root.get(), "reqId", req) ||
        !cJSON_AddBoolToObject(root.get(), "ok",
                               (!strcmp(code, "DONE") || !strcmp(code, "ACCEPTED"))) ||
        !cJSON_AddStringToObject(root.get(), "code", code) ||
        !cJSON_AddNumberToObject(root.get(), "ts", UtcMs() / 1000) ||
        !cJSON_PrintPreallocated(root.get(), body, sizeof(body), false))
        return;
    const bool ok = source ? esp_mqtt_client_enqueue(source, (prefix + "cmd/ack").c_str(), body, 0,
                                                     1, 0, true) >= 0
                           : Send(epoch, "cmd/ack", body, 1);
    if (!ok)
        ESP_LOGW(tag, "command acknowledgement unavailable");
}

// 只解析信封用于分流。签名、合同内长整数和设备范围由 SDK 基于原始字节校验。
bool Route(const std::string& wire, esp_mqtt_client_handle_t source, Activity& guard) {
    if (wire.find('\0') != std::string::npos || wire.find("\\u0000") != std::string::npos ||
        !WithinNestingBudget(wire, 16))
        return true;
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(
        cJSON_ParseWithLengthOpts(wire.c_str(), wire.size() + 1, nullptr, true), cJSON_Delete);
    std::string req;
    if (!UniqueObject(root.get()) || !ReadRequestId(root.get(), req))
        return true;
    const auto* type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root.get(), "type"));
    if (!type)
        return !guard;
    const char* failure = "BUSY";
    if (!strcmp(type, "ota.switch")) {
        guard.Release();
        if (!ready)
            failure = "SAFETY_LIMIT";
        else if (Session() && cubee_ota_submit(wire.data(), wire.size()))
            return true;
    } else if (guard) {
        const auto* payload = cJSON_GetObjectItemCaseSensitive(root.get(), "payload");
        const auto* id =
            cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(payload, "identifier"));
        if (strcmp(type, "writeProperty") || !id || strcmp(id, "diagnosticLogging"))
            return false;
        if (!UniqueObject(payload) ||
            !UniqueObject(cJSON_GetObjectItemCaseSensitive(payload, "value")) ||
            cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(root.get(), "schemaVersion")) !=
                1)
            failure = "BAD_PAYLOAD";
        else
            failure = QueueDiagnostics(root.get(), req.c_str());
        if (!failure)
            return true;
    }
    Reply(source, 0, req.c_str(), failure);
    return true;
}
}  // namespace cubee::maintenance
