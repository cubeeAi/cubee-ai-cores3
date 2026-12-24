#include "diagnostics.h"
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <cstdio>
#include <cstring>
#include <memory>
#include "cubee_log_store.h"
#include "device_bootstrap.h"
#include "maintenance.h"
#include "transport.h"

namespace cubee::maintenance {
namespace {
constexpr char tag[] = "CoreDiagnostics";
struct Command {
    uint64_t handle;
    cubee_log_config_t config;
    char req[129];
};
QueueHandle_t queue;
const char* boot_id;
cubee_log_store_t store;
cubee_log_t logs;
uint64_t reported = 0;
int64_t replay_after = 0, retry_after = 0;
char packet[CUBEE_LOG_BYTES + 1];

// 只允许模板化的系统、连接及音频状态进入日志，禁止拼入命令、语音或会话凭据。
void Record(unsigned category, const char* name, const char* message,
            cubee_log_level_t level = CUBEE_LOG_INFO) {
    cubee_log_write(&logs, esp_timer_get_time() / 1000, UtcMs() / 1000, category, level, name,
                    message);
}

void Complete(const Command& cmd, cubee_result_t result) {
    auto rc = cubee_device_complete(Device(), cmd.handle, result);
    if (rc != CUBEE_OK && rc != CUBEE_SEND_FAILED)
        ESP_LOGE(tag, "diagnostic completion failed: %d", rc);
}

void Apply(const Command& cmd) {
    auto result = cubee_log_apply(&store, &cmd.config, cmd.req);
    if (result == CUBEE_LOG_APPLIED) {
        cubee_log_restore(&store, &logs);
        retry_after = replay_after = 0;
    }
    reported = 0;
    Complete(cmd, result == CUBEE_LOG_INVALID    ? CUBEE_BAD_PAYLOAD
                  : result == CUBEE_LOG_IO_ERROR ? CUBEE_INTERNAL_ERROR
                                                 : CUBEE_DONE);
}

void Report(uint64_t epoch) {
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    if (root && cJSON_AddNumberToObject(root.get(), "schemaVersion", 1) &&
        cJSON_AddNumberToObject(root.get(), "ts", UtcMs() / 1000) &&
        cubee_log_report(&logs, root.get(), kCategories) &&
        cJSON_PrintPreallocated(root.get(), packet, sizeof(packet), false) &&
        Send(epoch, CUBEE_CHANNEL_TELEMETRY, packet) == CUBEE_OK)
        reported = epoch;
}

// 一个任务串行处理配置、离线环形分区和发送游标。补报与实时包共享 SDK 限速。
bool Drain(uint64_t epoch, int64_t now) {
    if (auto* line = cubee_log_pin_offline(&logs)) {
        const int lost = cubee_log_archive(&store, boot_id, line, logs.dropped);
        cubee_log_finish(&logs, lost >= 0);
        if (lost >= 0)
            logs.dropped += lost;
        return lost >= 0;
    }
    if (!epoch || now < logs.next_send_ms)
        return true;
    if (store.state.first != store.state.end && now >= replay_after) {
        replay_after = now + 1000;
        int count = cubee_log_replay(&store, logs.dropped, packet);
        if (count == -2 && cubee_log_skip_corrupt(&store, logs.dropped)) {
            ++logs.dropped;
            return true;
        }
        if (count < 0)
            return false;
        if (count > 0) {
            logs.next_send_ms = now + (strlen(packet) * 1000 + 4095) / 4096;
            return Send(epoch, CUBEE_CHANNEL_LOG, packet, 0) != CUBEE_OK ||
                   cubee_log_advance(&store, logs.dropped);
        }
    }
    if (cubee_log_peek(&logs, boot_id, now, packet)) {
        const bool sent = Send(epoch, CUBEE_CHANNEL_LOG, packet, 0) == CUBEE_OK;
        if (!sent && epoch != Session())
            cubee_log_offline(&logs);
        cubee_log_finish(&logs, sent);
    }
    return true;
}

// 未开启时只等待配置和重连。开启后按半秒采样状态变化，不接管音频实时线程。
void Worker(void*) {
    uint64_t previous = 0;
    int64_t sample_after = 0;
    CubeeVoiceState last = CubeeVoiceState::kStarting;
    bool first = true;
    for (;;) {
        Command cmd{};
        const bool received =
            xQueueReceive(queue, &cmd, pdMS_TO_TICKS(logs.offline ? 50 : 500)) == pdTRUE;
        Activity guard;
        if (!guard) {
            if (received)
                Complete(cmd, CUBEE_BUSY);
            continue;
        }
        if (received) {
            Apply(cmd);
            first = true;
        }
        const auto epoch = Session();
        if (epoch && epoch != reported)
            Report(epoch);
        if (!logs.config.enabled)
            continue;
        const auto now = esp_timer_get_time() / 1000;
        if (first || previous != epoch) {
            Record(CUBEE_LOG_NETWORK, "mqtt", epoch ? "connected" : "offline",
                   epoch ? CUBEE_LOG_INFO : CUBEE_LOG_WARN);
            previous = epoch;
        }
        const auto state = GetCubeeVoiceState();
        if (first || state != last) {
            const char* status = "starting";
            switch (state) {
                case CubeeVoiceState::kIdle:
                    status = "idle";
                    break;
                case CubeeVoiceState::kConnecting:
                    status = "joining";
                    break;
                case CubeeVoiceState::kStreaming:
                    status = "listening";
                    break;
                case CubeeVoiceState::kSpeaking:
                    status = "speaking";
                    break;
                case CubeeVoiceState::kDisconnecting:
                    status = "leaving";
                    break;
                case CubeeVoiceState::kReconnecting:
                    status = "reconnecting";
                    break;
                case CubeeVoiceState::kWakeUnavailable:
                    status = "wake unavailable";
                    break;
                case CubeeVoiceState::kFailed:
                    status = "failed";
                    break;
                default:
                    break;
            }
            Record(CUBEE_LOG_AUDIO, "voice", status);
            last = state;
        }
        if (first || now >= sample_after) {
            char msg[80];
            snprintf(msg, sizeof(msg), "uptime=%llds free_heap=%lu",
                     static_cast<long long>(now / 1000),
                     static_cast<unsigned long>(esp_get_free_heap_size()));
            Record(CUBEE_LOG_SYSTEM, "system", msg);
            sample_after = now + 30000;
        }
        first = false;
        if (!epoch)
            cubee_log_offline(&logs);
        if (now >= retry_after && !Drain(epoch, now)) {
            ESP_LOGW(tag, "log storage unavailable");
            retry_after = now + 5000;
        }
    }
}
}  // namespace

void StartDiagnostics(const char* device, const char* boot) {
    boot_id = boot;
    if (cubee_log_store_open(&store, device, 0x40000)) {
        cubee_log_restore(&store, &logs);
        queue = xQueueCreate(4, sizeof(Command));
        if (queue && xTaskCreate(Worker, "diagnostics", 6144, nullptr, 2, nullptr) == pdPASS)
            return;
        if (queue)
            vQueueDelete(queue);
        queue = nullptr;
    }
    ESP_LOGE(tag, "diagnostics disabled: check diag_log and memory");
}

cubee_result_t QueueDiagnostics(uint64_t handle, const char* req,
                                const cubee_log_config_t& config) {
    if (!queue)
        return CUBEE_INTERNAL_ERROR;
    Command cmd{handle, config, {}};
    if (strlen(req) >= sizeof(cmd.req))
        return CUBEE_BAD_PAYLOAD;
    strcpy(cmd.req, req);
    return xQueueSend(queue, &cmd, 0) == pdTRUE ? CUBEE_DEFERRED : CUBEE_BUSY;
}
}  // namespace cubee::maintenance
