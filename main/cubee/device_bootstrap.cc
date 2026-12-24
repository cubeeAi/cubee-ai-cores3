#include "audio_service.h"
#include "board.h"
#include <optional>
#include "device_bootstrap.h"
#include "livekit_uplink.h"
#include "mqtt_reconnect_policy.h"
#include "maintenance.h"
#include "rssi_telemetry.h"
#include "cubee_identity.h"
#include "version_telemetry.h"
#include "voice_connection.h"
#include "voice_room_control.h"
#include "voice_trace_control.h"

#include <esp_crt_bundle.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <mqtt_client.h>

#include <cJSON.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/time.h>

namespace {
constexpr char kTag[] = "CubeeAuth";
constexpr EventBits_t kConnected = 1, kSubscribed = 2, kResponse = 4, kDisconnected = 8,
                      kFatal = 16, kMediaFailed = 32, kUserChanged = 64, kCommand = 128,
                      kMediaControl = 256, kRemoteEnd = 512;
constexpr size_t kMaxMessageBytes = 8192;
constexpr int64_t kRoomIdleTimeoutUs = 20LL * 60 * 1000000;

// 生命周期覆盖整个应用，唤醒入口不持有后台对象或可失效的任务指针。
struct VoiceControl {
    EventGroupHandle_t events = xEventGroupCreate();
    std::atomic<int> speaker_volume{-1};
    std::atomic<bool> desired{false};
    std::atomic<unsigned> interrupt_source{0};
    std::atomic<CubeeVoiceState> state{CubeeVoiceState::kStarting};
};

// 同一设备仅一个激活任务使用此控制器，退出房间不退出 MQTT。
VoiceControl& Control() {
    static VoiceControl control;
    return control;
}

// 物模型逐条串行执行。主任务只持有一个待执行操作，NVS 写入不占用网络线程。
std::mutex volume_mutex;
std::function<void()> volume_task;
void ScheduleVolume(std::function<void()> task) {
    std::lock_guard lock(volume_mutex);
    volume_task = std::move(task);
}

// 独占 MQTT 连接与内存会话，网络回调只接收有界数据并通知后台任务。
class DeviceBootstrap {
public:
    ~DeviceBootstrap() { StopClient(); }

    // MQTT 故障恢复复用本轮请求；手动退出后的下一次入房生成全新的请求 ID。
    void Run(AudioService& audio, const std::function<void(CubeeVoiceState)>& on_state) {
        cubee::LivekitUplink uplink(audio);
        events_ = Control().events;
        // 只从只读出厂分区取本产品凭据，普通配网和擦除用户设置不改变设备身份。
        cubee_identity_t identity{};
        if (cubee_identity_load("CUAIJHKHGYTH", &identity) != ESP_OK) {
            ESP_LOGE(kTag, "Missing or invalid CoreS3 factory identity");
            on_state(CubeeVoiceState::kMissingIdentity);
            return;
        }
        device_id_ = identity.device_id;
        secret_ = identity.secret;
        host_ = identity.mqtt_host[0] ? identity.mqtt_host : "mqtt.cubee.chat";
        int port = identity.mqtt_port ? identity.mqtt_port : 8883;
        cubee_identity_clear(&identity);
        if (!events_ || !SafeName(device_id_, 128, false) || secret_.empty() ||
            secret_.size() > 512 || !SafeName(host_, 253, true) || port < 1 || port > 65535) {
            ESP_LOGE(kTag, "CONFIG_REQUIRED: check factory_nvs credentials");
            return;
        }
        trace_.Load(device_id_);
        ConfigureSpeakerVolumeControl();
        room_.Initialize(device_id_, [](bool joined) { SetCubeeVoiceRoomDesired(joined); });
        trace_.SetRoomHandler([this](const std::string& req_id, bool joined) {
            return room_.Submit(req_id, joined);
        });
        telemetry_.SetVoiceRoomJoined(false);
        if (!SyncTime()) {
            ESP_LOGE(kTag, "TIME_SYNC_FAILED");
            return;
        }
        if (!cubee::maintenance::Ready())
            versions_.Initialize(device_id_);
        response_topic_ = "cubee/" + device_id_ + "/resp";
        request_topic_ = "cubee/" + device_id_ + "/req";
        command_topic_ = "cubee/" + device_id_ + "/cmd";

        cubee::MqttReconnectPolicy reconnect;
        // Wi-Fi 与必要校时就绪后首次立即连接；只有故障恢复才使用随机退避。
        uint32_t delay_ms = 0;
        ESP_LOGI(kTag, "MQTT_INITIAL_DELAY delay_ms=%lu", static_cast<unsigned long>(delay_ms));
        while (true) {
            // 只阻塞建会后台任务；长按意图由原事件保存，不启动并行连接流程。
            if (delay_ms)
                vTaskDelay(pdMS_TO_TICKS(delay_ms));
            connected_us_.store(-1);
            disconnected_us_.store(-1);
            xEventGroupClearBits(events_, 0x3f);
            cmd_id_ = resp_id_ = -1;
            {
                std::lock_guard lock(message_mutex_);
                incoming_.clear();
                assembling_.clear();
                expected_bytes_ = 0;
            }
            esp_mqtt_client_config_t config{};
            config.broker.address.hostname = host_.c_str();
            config.broker.address.port = port;
            config.broker.address.transport = MQTT_TRANSPORT_OVER_SSL;
            config.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
            config.credentials.client_id = device_id_.c_str();
            config.credentials.username = device_id_.c_str();
            config.credentials.authentication.password = secret_.c_str();
            config.session.keepalive = 40;
            config.network.disable_auto_reconnect = true;
            config.network.timeout_ms = 10000;
            config.buffer.size = 2048;
            config.buffer.out_size = 1024;
            config.outbox.limit = 16384;
            config.task.stack_size = 8192;
            client_ = esp_mqtt_client_init(&config);
            if (!client_ ||
                esp_mqtt_client_register_event(client_, MQTT_EVENT_ANY, &DeviceBootstrap::OnEvent,
                                               this) != ESP_OK ||
                esp_mqtt_client_start(client_) != ESP_OK) {
                ESP_LOGE(kTag, "MQTT_INIT_FAILED");
                StopClient();
                return;
            }
            auto bits = Wait(kConnected, 20000);
            if ((bits & (kConnected | kDisconnected | kFatal)) == kConnected) {
                ESP_LOGI(kTag, "AUTHENTICATED tls=verified");
                bits = Wait(kSubscribed, 10000);
                if (resp_id_ > 0 && cmd_id_ > 0 &&
                    (bits & (kSubscribed | kDisconnected | kFatal)) == kSubscribed) {
                    ESP_LOGI(kTag, "SUBSCRIPTIONS_CONFIRMED cmd=1 resp=1");
                    telemetry_.Connect(client_, device_id_);
                    trace_.Connect();
                    room_.Connect();
                    if (!cubee::maintenance::Ready())
                        versions_.Connect();
                    cubee::maintenance::Attach(client_);
                    if (xEventGroupGetBits(events_) & (kDisconnected | kFatal))
                        cubee::maintenance::Offline();
                    RunRoomLoop(uplink, on_state);
                }
            }
            bits = xEventGroupGetBits(events_);
            StopClient();
            if (bits & kFatal) {
                ESP_LOGE(kTag, "AUTH_OR_PROTOCOL_REJECTED");
                return;
            }
            const auto connected = connected_us_.load();
            const auto disconnected = disconnected_us_.load();
            const int64_t online_ms =
                connected >= 0 && disconnected >= connected ? (disconnected - connected) / 1000 : 0;
            reconnect.ConnectionClosed(online_ms);
            delay_ms = reconnect.NextDelayMs(esp_random());
            on_state(CubeeVoiceState::kReconnecting);
            ESP_LOGW(kTag, "MQTT_RECONNECT delay_ms=%lu online_ms=%lld stable_reset=%d",
                     static_cast<unsigned long>(delay_ms), static_cast<long long>(online_ms),
                     online_ms >= 120000);
        }
    }

private:
    // 设置动作只安排一次主任务；共享完成槽独立存活，避免断线销毁后台对象后悬空。
    void ConfigureSpeakerVolumeControl() {
        telemetry_.SetSpeakerVolume(GetCubeeSpeakerVolumeActual());
        struct Pending {
            bool requested = false;       // 只由本后台任务访问。
            std::atomic<int> result{-1};  // -1 未完成，-2 失败，0～100 为已应用实际值。
        };
        auto pending = std::make_shared<Pending>();
        trace_.SetSpeakerVolumeHandlers(
            GetCubeeSpeakerVolumeActual, [pending](int volume) -> std::optional<int> {
                if (!pending->requested) {
                    pending->requested = true;
                    ScheduleVolume([pending, volume]() {
                        auto* codec = GetBoard().GetAudioCodec();
                        const bool applied = codec && codec->TrySetOutputVolume(volume);
                        if (codec)
                            SetCubeeSpeakerVolumeActual(codec->output_volume());
                        pending->result.store(applied ? codec->output_volume() : -2);
                        xEventGroupSetBits(Control().events, kCommand);
                    });
                }
                const int result = pending->result.exchange(-1);
                if (result == -1)
                    return std::nullopt;
                pending->requested = false;
                return result;
            });
    }

    // 新会话生成新标识，同次重投复用原请求。
    void PrepareRequest() {
        session_trace_enabled_ = trace_.enabled();
        std::array<uint32_t, 4> random{};
        esp_fill_random(random.data(), sizeof(random));
        char req[80];
        snprintf(req, sizeof(req), "cores3-%08lx%08lx%08lx%08lx",
                 static_cast<unsigned long>(random[0]), static_cast<unsigned long>(random[1]),
                 static_cast<unsigned long>(random[2]), static_cast<unsigned long>(random[3]));
        request_id_ = req;
        request_ = "{\"schemaVersion\":1,\"reqId\":\"" + request_id_ +
                   "\",\"type\":\"startVoiceSession\",\"ts\":" + std::to_string(time(nullptr)) +
                   ",\"payload\":{}}";
    }

    // MQTT 是观测通道：正常离房完成后才报告结束；发布失败不反转本地退出。
    void PublishRoomEvent(const char* type, const char* code, const std::string& control_req = {}) {
        if (connection_.session_id.empty()) {
            return;
        }
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
        if (!root) {
            return;
        }
        cJSON_AddNumberToObject(root.get(), "schemaVersion", 1);
        cJSON_AddStringToObject(root.get(), "type", type);
        cJSON_AddNumberToObject(root.get(), "ts", static_cast<double>(time(nullptr)) * 1000);
        auto* payload = cJSON_AddObjectToObject(root.get(), "payload");
        if (!payload) {
            return;
        }
        cJSON_AddStringToObject(payload, "sessionId", connection_.session_id.c_str());
        cJSON_AddStringToObject(payload, "room", connection_.room.c_str());
        cJSON_AddStringToObject(payload, "code", code);
        if (!control_req.empty())
            cJSON_AddStringToObject(payload, "reqId", control_req.c_str());
        char body[1024];
        const std::string topic = "cubee/" + device_id_ + "/event";
        const bool published =
            cJSON_PrintPreallocated(root.get(), body, sizeof(body), false) &&
            esp_mqtt_client_enqueue(client_, topic.c_str(), body, 0, 1, 0, true) >= 0;
        ESP_LOGI(kTag, "ROOM_EVENT type=%s code=%s queued=%d", type, code, published);
    }

    // 空闲只等待操作或传输事件，不轮询；离房完成后旧 token 不再被应用复用。
    void RunRoomLoop(cubee::LivekitUplink& uplink,
                     const std::function<void(CubeeVoiceState)>& on_state) {
        media_ = &uplink;
        on_media_state_ = on_state;
        bool needs_new_request = false;
        auto idle_state = CubeeVoiceState::kIdle;
        while (!(xEventGroupGetBits(events_) & (kDisconnected | kFatal))) {
            if (!Control().desired.load()) {
                on_state(idle_state);
                const auto bits = WaitTicks(kUserChanged, portMAX_DELAY);
                xEventGroupClearBits(events_, kUserChanged);
                if (bits & (kDisconnected | kFatal)) {
                    return;
                }
                needs_new_request = true;
                continue;
            }
            if (needs_new_request || request_id_.empty()) {
                PrepareRequest();
                needs_new_request = false;
            }
            xEventGroupClearBits(events_, kUserChanged | kMediaFailed | kMediaControl | kRemoteEnd);
            room_.Begin();
            room_idle_expired_ = false;
            last_dialogue_us_ = 0;
            on_state(CubeeVoiceState::kConnecting);
            cubee::VoiceConnection connection;
            bool ready = RequestConnection(connection);
            if (ready) {
                connection_ = std::move(connection);
                ESP_LOGI(kTag, "SESSION_VERIFIED");
                ready = uplink.Start(
                    connection_, session_trace_enabled_,
                    [this]() { xEventGroupSetBits(events_, kMediaFailed); },
                    [this]() {
                        // SDK 入房等待也在此后台任务内，继续推进普通遥测。
                        if (!(xEventGroupGetBits(events_) & (kDisconnected | kFatal))) {
                            PollBackground();
                        }
                        return Control().desired.load() && !media_->EndRequested() &&
                               !(xEventGroupGetBits(events_) &
                                 (kDisconnected | kFatal | kMediaFailed));
                    },
                    [this]() { xEventGroupSetBits(events_, kMediaControl); });
            }
            if (!ready) {
                on_state(CubeeVoiceState::kDisconnecting);
                const bool remote_exit = uplink.EndRequested();
                const auto end_request = uplink.EndRequestId();
                uplink.Stop();
                UpdateRoomActual();
                const auto failure_bits = xEventGroupGetBits(events_);
                room_.Finish(false, !remote_exit && Control().desired.load() &&
                                        !(failure_bits & (kDisconnected | kFatal)));
                telemetry_.Poll();
                room_.Schedule(client_);
                if (remote_exit || !Control().desired.load()) {
                    PublishRoomEvent("voiceSessionEnded",
                                     remote_exit ? "SESSION_END" : "USER_CANCEL", end_request);
                }
                connection_ = {};
                const auto bits = xEventGroupGetBits(events_);
                if (bits & (kDisconnected | kFatal)) {
                    return;
                }
                const bool cancelled = remote_exit || !Control().desired.load();
                Control().desired.store(false);
                needs_new_request = true;
                idle_state = cancelled ? CubeeVoiceState::kIdle : CubeeVoiceState::kFailed;
                xEventGroupClearBits(events_, kUserChanged);
                on_state(idle_state);
                // 取消或失败后进入明确空闲，下一次操作必须重新建会。
                continue;
            }
            UpdateRoomActual();
            room_.Finish(uplink.IsJoined(), false);
            PollBackground();
            last_dialogue_us_ = esp_timer_get_time();
            on_state(CubeeVoiceState::kStreaming);
            PublishRoomEvent("livekitConnected", "CONNECTED");
            EventBits_t bits = 0;
            while (Control().desired.load() && !uplink.EndRequested() &&
                   time(nullptr) + 5 < connection_.expires_epoch) {
                const auto remaining =
                    std::min<int64_t>(connection_.expires_epoch - time(nullptr) - 5, 60);
                bits = Wait(kDisconnected | kMediaFailed | kUserChanged | kRemoteEnd,
                            static_cast<uint32_t>(remaining * 1000));
                if ((bits & kUserChanged) && Control().desired.load())
                    xEventGroupClearBits(events_, kUserChanged);
                if ((bits & (kDisconnected | kFatal | kMediaFailed | kRemoteEnd)) ||
                    !Control().desired.load()) {
                    break;
                }
            }
            const bool remote_exit = uplink.EndRequested();
            const auto end_request = uplink.EndRequestId();
            const bool user_exit = remote_exit || !Control().desired.load();
            if (remote_exit)
                Control().desired.store(false);
            // 由后台会话任务关闭采集和 SDK，触摸回调永远不等待此过程。
            room_.Begin();
            on_state(CubeeVoiceState::kDisconnecting);
            uplink.Stop();
            UpdateRoomActual();
            room_.Finish(false, !user_exit && !(bits & (kDisconnected | kFatal)));
            telemetry_.Poll();
            room_.Schedule(client_);
            PublishRoomEvent(user_exit ? "voiceSessionEnded" : "livekitDisconnected",
                             room_idle_expired_ ? "IDLE_TIMEOUT"
                             : remote_exit      ? "SESSION_END"
                             : user_exit        ? "USER_CANCEL"
                                                : "DISCONNECTED",
                             end_request);
            connection_ = {};
            if (bits & (kDisconnected | kFatal)) {
                return;
            }
            if (!user_exit) {
                Control().desired.store(false);
            }
            needs_new_request = true;
            idle_state = user_exit ? CubeeVoiceState::kIdle : CubeeVoiceState::kFailed;
            xEventGroupClearBits(events_, kUserChanged | kMediaFailed | kMediaControl | kRemoteEnd);
            on_state(idle_state);
        }
    }

    // 设备 ID 不能注入 Topic；Broker 只允许主机名，不允许携带 URI 凭据或路径。
    static bool SafeName(const std::string& value, size_t max, bool hostname) {
        if (value.empty() || value.size() > max)
            return false;
        for (unsigned char ch : value) {
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '-' || (!hostname && ch == '_') ||
                  (hostname && ch == '.')))
                return false;
        }
        return true;
    }

    // 启动鉴权前重新同步，RTC 年份有效仍可能保留秒级偏差；复用原 30 秒预算与客户端生命周期。
    static bool SyncTime() {
        timeval before{};
        gettimeofday(&before, nullptr);
        constexpr std::array<const char*, 3> kServers = {"pool.ntp.org", "ntp.tencent.com",
                                                         "ntp.aliyun.com"};
        const int64_t started = esp_timer_get_time();
        for (const char* server : kServers) {
            esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(server);
            const esp_err_t init_result = esp_netif_sntp_init(&config);
            if (init_result != ESP_OK) {
                ESP_LOGE(kTag, "TIME_SYNC_INIT_FAILED result=%s", esp_err_to_name(init_result));
                return false;
            }
            const esp_err_t result = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000));
            esp_netif_sntp_deinit();
            if (result == ESP_OK && time(nullptr) >= 1704067200) {
                timeval after{};
                gettimeofday(&after, nullptr);
                const int64_t elapsed_ms = (esp_timer_get_time() - started) / 1000;
                const int64_t utc_ms =
                    static_cast<int64_t>(after.tv_sec) * 1000 + after.tv_usec / 1000;
                const int64_t previous_ms =
                    static_cast<int64_t>(before.tv_sec) * 1000 + before.tv_usec / 1000;
                ESP_LOGI(
                    kTag,
                    "TIME_SYNC_OK server=%s elapsed_ms=%lld utc_epoch_ms=%lld correction_ms=%lld",
                    server, static_cast<long long>(elapsed_ms), static_cast<long long>(utc_ms),
                    static_cast<long long>(utc_ms - previous_ms - elapsed_ms));
                return true;
            }
            ESP_LOGW(kTag, "TIME_SYNC_ATTEMPT_FAILED server=%s result=%s", server,
                     esp_err_to_name(result));
        }
        return false;
    }

    // 由原后台读取 SDK 的连接事实，三种控制入口共享变化上报，不推断采集状态。
    void UpdateRoomActual() {
        const bool joined = media_ && media_->IsJoined();
        room_.Observe(joined);
        telemetry_.SetVoiceRoomJoined(joined);
    }

    // 复用会话后台调度与单调时钟，不新增线程、计时任务或等待；达到二十分钟只投递退房意图。
    void CheckRoomIdle() {
        const auto state = Control().state.load();
        if (!media_ || !Control().desired.load() || !media_->IsJoined() ||
            (state != CubeeVoiceState::kStreaming && state != CubeeVoiceState::kSpeaking))
            return;
        last_dialogue_us_ = std::max(last_dialogue_us_, media_->LastDialogueActivityUs());
        if (esp_timer_get_time() - last_dialogue_us_ < kRoomIdleTimeoutUs)
            return;
        room_idle_expired_ = true;
        Control().desired.store(false);
        xEventGroupSetBits(events_, kUserChanged);
        ESP_LOGI(kTag, "ROOM_IDLE_TIMEOUT idle_ms=1200000");
    }

    // 属性命令和遥测共用后台调度；NVS 和 MQTT 入队均不占用音频采集任务。
    // 媒体存活期间复用后台等待，100 ms 内观察真实播放与处理退出，不增加任务。
    void PollBackground() {
        xEventGroupClearBits(events_, kMediaControl);
        if (media_) {
            const auto interrupt_source = Control().interrupt_source.exchange(0);
            if (interrupt_source)
                media_->RequestInterrupt(interrupt_source == 2);
            media_->Poll();
            CheckRoomIdle();
            if (media_->EndRequested()) {
                Control().desired.store(false);
                xEventGroupSetBits(events_, kRemoteEnd);
            }
            const auto state = Control().state.load();
            if (state == CubeeVoiceState::kStreaming || state == CubeeVoiceState::kSpeaking) {
                const auto next =
                    media_->IsSpeaking() ? CubeeVoiceState::kSpeaking : CubeeVoiceState::kStreaming;
                if (next != state)
                    on_media_state_(next);
            }
        }
        UpdateRoomActual();
        xEventGroupClearBits(events_, kCommand);
        // 只确认本轮开始前已接收的命令，避免并发入队被误判为空闲。
        if (cubee::maintenance::Activity guard; guard) {
            const auto snapshot = cubee::maintenance::Snapshot();
            room_.Poll(client_, Control().desired.load());
            trace_.Poll(client_);
            if (!trace_.HasPendingCommand() && !room_.HasPendingCommand())
                cubee::maintenance::Drained(snapshot);
        }
        if (!cubee::maintenance::Ready())
            versions_.Poll(client_);
        telemetry_.SetVoiceTraceEnabled(trace_.enabled());
        telemetry_.SetSpeakerVolume(GetCubeeSpeakerVolumeActual());
        telemetry_.Poll();
    }

    // 保留原事件与总超时，借用等待间隙处理命令和采样，不新增任务。
    EventBits_t WaitTicks(EventBits_t expected, TickType_t timeout) {
        const auto mask = expected | kDisconnected | kFatal;
        const TickType_t start = xTaskGetTickCount();
        while (true) {
            auto bits = xEventGroupGetBits(events_);
            if (bits & (kDisconnected | kFatal))
                return bits;
            PollBackground();
            bits = xEventGroupGetBits(events_);
            const TickType_t elapsed = xTaskGetTickCount() - start;
            if ((bits & mask) || (timeout != portMAX_DELAY && elapsed >= timeout)) {
                return bits;
            }
            const auto state = Control().state.load();
            const uint32_t media_delay =
                state == CubeeVoiceState::kStreaming || state == CubeeVoiceState::kSpeaking
                    ? 100U
                    : UINT32_MAX;
            const auto delay_ms =
                std::min({telemetry_.NextDelayMs(), trace_.NextDelayMs(), versions_.NextDelayMs(),
                          room_.NextDelayMs(), media_delay});
            TickType_t delay = std::max<TickType_t>(1, pdMS_TO_TICKS(delay_ms));
            if (timeout != portMAX_DELAY) {
                const TickType_t spent = xTaskGetTickCount() - start;
                if (spent >= timeout) {
                    return xEventGroupGetBits(events_);
                }
                delay = std::min(delay, timeout - spent);
            }
            xEventGroupWaitBits(events_, mask | kCommand | kMediaControl, pdFALSE, pdFALSE, delay);
        }
    }

    // 毫秒入口保持原调用契约；超时包含中间的采样和入队时间。
    EventBits_t Wait(EventBits_t expected, uint32_t timeout_ms) {
        return WaitTicks(expected, pdMS_TO_TICKS(timeout_ms));
    }

    // 有界重发原请求，只接受匹配的非 retained 响应，不输出原始报文或 token。
    bool RequestConnection(cubee::VoiceConnection& connection) {
        for (unsigned retry = 0; retry < 3; ++retry) {
            xEventGroupClearBits(events_, kResponse);
            if (esp_mqtt_client_publish(client_, request_topic_.c_str(), request_.data(),
                                        request_.size(), 1, 0) < 0)
                return false;
            ESP_LOGI(kTag, "SESSION_REQUEST retry=%u", retry);
            TickType_t start = xTaskGetTickCount();
            while (xTaskGetTickCount() - start < pdMS_TO_TICKS(10000)) {
                auto remaining = pdMS_TO_TICKS(10000) - (xTaskGetTickCount() - start);
                auto bits = WaitTicks(kResponse | kUserChanged, remaining);
                if ((bits & (kDisconnected | kFatal)) || !Control().desired.load()) {
                    return false;
                }
                xEventGroupClearBits(events_, kUserChanged);
                if (!(bits & kResponse))
                    break;
                std::string message;
                {
                    std::lock_guard lock(message_mutex_);
                    message.swap(incoming_);
                    xEventGroupClearBits(events_, kResponse);
                }
                auto result = cubee::ParseVoiceConnection(message, device_id_, request_id_,
                                                          time(nullptr), connection);
                if (result == cubee::ResponseResult::kValid)
                    return true;
                if (result != cubee::ResponseResult::kUnrelated) {
                    ESP_LOGE(kTag, "SESSION_RESPONSE_REJECTED result=%d", static_cast<int>(result));
                    xEventGroupSetBits(events_, kFatal);
                    return false;
                }
            }
        }
        return false;
    }

    // MQTT 回调只记录传输事实；SUBACK 或认证拒绝停止快速重试。
    static void OnEvent(void* context, esp_event_base_t, int32_t id, void* data) {
        auto* self = static_cast<DeviceBootstrap*>(context);
        auto* event = static_cast<esp_mqtt_event_t*>(data);
        if (id == MQTT_EVENT_CONNECTED) {
            self->connected_us_.store(esp_timer_get_time());
            // 在同一 MQTT 任务内分配订阅 ID，SUBACK 只能在回调返回后处理。
            // 不跨任务持锁调用 MQTT API，避免与客户端内部锁产生锁顺序反转。
            self->resp_id_ =
                esp_mqtt_client_subscribe_single(event->client, self->response_topic_.c_str(), 1);
            self->cmd_id_ =
                esp_mqtt_client_subscribe_single(event->client, self->command_topic_.c_str(), 1);
            if (self->resp_id_ <= 0 || self->cmd_id_ <= 0) {
                xEventGroupSetBits(self->events_, kFatal);
            }
            xEventGroupSetBits(self->events_, kConnected);
        } else if (id == MQTT_EVENT_DISCONNECTED || id == MQTT_EVENT_ERROR) {
            cubee::maintenance::Offline();
            // ERROR 常先于 DISCONNECTED；只保存首次故障时刻，排除媒体清理耗时。
            int64_t unset = -1;
            self->disconnected_us_.compare_exchange_strong(unset, esp_timer_get_time());
            if (id == MQTT_EVENT_ERROR && event->error_handle &&
                event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                const auto code = event->error_handle->connect_return_code;
                // 服务端暂不可用属于可恢复故障；身份、凭据和协议拒绝等待人工处理。
                if (code != MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE)
                    xEventGroupSetBits(self->events_, kFatal);
                ESP_LOGW(kTag, "MQTT_CONNECT_REFUSED code=%d retryable=%d", static_cast<int>(code),
                         code == MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE);
            }
            xEventGroupSetBits(self->events_, kDisconnected);
        } else if (id == MQTT_EVENT_SUBSCRIBED) {
            if (event->msg_id != self->cmd_id_ && event->msg_id != self->resp_id_)
                return;
            if (event->data_len != 1 || !event->data ||
                static_cast<unsigned char>(event->data[0]) != 1) {
                xEventGroupSetBits(self->events_, kFatal);
                return;
            }
            if (event->msg_id == self->cmd_id_)
                self->cmd_ack_ = true;
            if (event->msg_id == self->resp_id_)
                self->resp_ack_ = true;
            if (self->cmd_ack_ && self->resp_ack_)
                xEventGroupSetBits(self->events_, kSubscribed);
        } else if (id == MQTT_EVENT_DATA) {
            self->Receive(*event);
        } else if (id == MQTT_USER_EVENT && event->data == reinterpret_cast<char*>(&self->room_)) {
            self->room_.Flush(event->client);
        } else if (id == MQTT_USER_EVENT) {
            cubee::maintenance::Dispatch(event);
        } else if (id == MQTT_EVENT_PUBLISHED || id == MQTT_EVENT_DELETED) {
            cubee::maintenance::Published(event->msg_id, id == MQTT_EVENT_DELETED);
            self->room_.Published(event->msg_id, id == MQTT_EVENT_DELETED);
            xEventGroupSetBits(self->events_, kCommand);
        }
    }

    // 单个组装区复用响应与命令；OTA 与响应最多 8 KiB，普通语音属性仍限制为 1 KiB。
    void Receive(const esp_mqtt_event_t& event) {
        std::string command;
        {
            std::lock_guard lock(message_mutex_);
            if (event.current_data_offset == 0) {
                assembling_.clear();
                expected_bytes_ = 0;
                if (event.retain || !event.topic || event.topic_len < 0 ||
                    event.total_data_len <= 0)
                    return;
                const std::string_view topic(event.topic, event.topic_len);
                assembling_command_ = topic == command_topic_;
                if (!assembling_command_ && topic != response_topic_)
                    return;
                if (static_cast<size_t>(event.total_data_len) > kMaxMessageBytes)
                    return;
                expected_bytes_ = event.total_data_len;
            }
            if (event.retain || !expected_bytes_ || event.total_data_len < 0 ||
                static_cast<size_t>(event.total_data_len) != expected_bytes_ ||
                event.data_len < 0 || event.current_data_offset < 0 ||
                static_cast<size_t>(event.current_data_offset) != assembling_.size() ||
                static_cast<size_t>(event.data_len) > expected_bytes_ - assembling_.size() ||
                (!event.data && event.data_len)) {
                assembling_.clear();
                expected_bytes_ = 0;
                return;
            }
            if (event.data_len)
                assembling_.append(event.data, event.data_len);
            if (assembling_.size() == expected_bytes_) {
                if (assembling_command_) {
                    command.swap(assembling_);
                } else if (incoming_.empty()) {
                    incoming_.swap(assembling_);
                    xEventGroupSetBits(events_, kResponse);
                }
                assembling_.clear();
                expected_bytes_ = 0;
            }
        }
        // 释放组装锁后才可能进入 MQTT 入队，避免与客户端锁顺序反转。
        if (command.empty())
            return;
        cubee::maintenance::Activity guard;
        if (cubee::maintenance::Route(command, client_, guard))
            return;
        if (trace_.Submit(command, client_)) {
            cubee::maintenance::Submitted();
            room_.Schedule(client_);
            xEventGroupSetBits(events_, kCommand);
        }
    }

    // 必须在非 MQTT 回调任务停止并销毁客户端，之后才清理共享接收状态。
    void StopClient() {
        cubee::maintenance::Detach();
        versions_.Disconnect();
        trace_.Disconnect();
        room_.Disconnect();
        telemetry_.Disconnect();
        if (client_) {
            esp_mqtt_client_stop(client_);
            esp_mqtt_client_destroy(client_);
            cubee::maintenance::Stopped();
            client_ = nullptr;
        }
        cmd_ack_ = resp_ack_ = false;
        connection_ = {};
    }

    EventGroupHandle_t events_ = nullptr;
    esp_mqtt_client_handle_t client_ = nullptr;
    std::string device_id_, secret_, host_, request_id_, request_;
    std::string request_topic_, response_topic_, command_topic_;
    std::mutex message_mutex_;
    std::string incoming_, assembling_;
    size_t expected_bytes_ = 0;
    std::atomic<int> cmd_id_{-1}, resp_id_{-1};
    std::atomic<int64_t> connected_us_{-1}, disconnected_us_{-1};
    bool cmd_ack_ = false, resp_ack_ = false;
    cubee::VoiceConnection connection_;
    cubee::RssiTelemetry telemetry_;
    cubee::VoiceTraceControl trace_;
    cubee::VoiceRoomControl room_;
    cubee::VersionTelemetry versions_;
    bool assembling_command_ = false, session_trace_enabled_ = false;
    cubee::LivekitUplink* media_ = nullptr;  // Run 的局部对象活到所有等待退出。
    std::function<void(CubeeVoiceState)> on_media_state_;
    int64_t last_dialogue_us_ = 0;
    bool room_idle_expired_ = false;
};
}  // namespace

// 在升级互斥已持有时读取，覆盖唤醒已投递但尚未切换到建会状态的间隙。
bool CubeeCanUpdate() {
    const auto state = GetCubeeVoiceState();
    return (state == CubeeVoiceState::kIdle || state == CubeeVoiceState::kFailed) &&
           !Control().desired.load();
}

// 本地唤醒只提交进入意图。重复命中不会把已开始的对话反向关闭。
void HandleCubeeWake() {
    const auto state = GetCubeeVoiceState();
    if (state == CubeeVoiceState::kIdle || state == CubeeVoiceState::kFailed ||
        state == CubeeVoiceState::kReconnecting) {
        SetCubeeVoiceRoomDesired(true);
    }
}

// 先完成麦克风交接，再发布显示状态。断线重连已有对话时不启动待机检测。
static void UpdateVoiceState(AudioService& audio, CubeeVoiceState state) {
    const bool detect = state == CubeeVoiceState::kIdle || state == CubeeVoiceState::kFailed ||
                        (state == CubeeVoiceState::kReconnecting && !Control().desired.load());
    if (!audio.EnableWakeWordDetection(detect)) {
        ESP_LOGE(kTag, "WAKE_HANDOFF_FAILED");
        state = CubeeVoiceState::kWakeUnavailable;
    }
    Control().state.store(state);
}

// 后台工作者在故障后也保留显式重试入口，绝不无限重复失败的认证请求。
void RunCubeeDeviceBootstrap(AudioService& audio) {
    while (Control().events) {
        DeviceBootstrap bootstrap;
        bootstrap.Run(audio, [&audio](CubeeVoiceState state) { UpdateVoiceState(audio, state); });
        if (GetCubeeVoiceState() == CubeeVoiceState::kMissingIdentity) {
            vTaskSuspend(nullptr);
        }
        Control().desired.store(false);
        xEventGroupClearBits(Control().events, kUserChanged);
        UpdateVoiceState(audio, CubeeVoiceState::kFailed);
        xEventGroupWaitBits(Control().events, kUserChanged, pdTRUE, pdFALSE, portMAX_DELAY);
    }
}

// 主任务取走闭包后释放锁，功放与 NVS 操作都在锁外执行。
void ProcessVolumeCommand() {
    std::function<void()> task;
    {
        std::lock_guard lock(volume_mutex);
        task.swap(volume_task);
    }
    if (task) task();
}

// 重复属性写入已达到的目标不重新建会，主任务与 MQTT 都只投递最新意图。
void SetCubeeVoiceRoomDesired(bool joined) {
    auto& control = Control();
    if (!control.events || control.desired.exchange(joined) == joined)
        return;
    xEventGroupSetBits(control.events, kUserChanged);
    ESP_LOGI(kTag, "ROOM_PROPERTY_REQUEST desired=%s", joined ? "joined" : "idle");
}

// 显示任务只读取状态快照，不读取凭据或跨线程操作房间。
CubeeVoiceState GetCubeeVoiceState() { return Control().state.load(); }

void SetCubeeSpeakerVolumeActual(int volume) {
    if (volume >= 0 && volume <= 100 && Control().speaker_volume.exchange(volume) != volume) {
        xEventGroupSetBits(Control().events, kCommand);
    }
}

int GetCubeeSpeakerVolumeActual() { return Control().speaker_volume.load(); }

// 输入回调只唤醒原后台，不持有房间指针或执行 codec/网络 I/O。
bool RequestCubeeVoiceInterrupt(CubeeInterruptSource source) {
    auto& control = Control();
    if (!control.events || !control.desired.load())
        return false;
    control.interrupt_source.store(static_cast<unsigned>(source));
    xEventGroupSetBits(control.events, kMediaControl);
    return true;
}
