#include "device_bootstrap.h"
#include <optional>
#include "audio_service.h"
#include "board.h"
#include "cubee_identity.h"
#include "livekit_uplink.h"
#include "maintenance.h"
#include "network.h"
#include "rssi_telemetry.h"
#include "transport.h"
#include "version_telemetry.h"
#include "voice_connection.h"
#include "voice_room_control.h"
#include "voice_trace_control.h"

#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include <cJSON.h>
#include <sys/time.h>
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

namespace {
constexpr char kTag[] = "CubeeAuth";
constexpr EventBits_t kResponse = 4, kDisconnected = 8, kFatal = 16, kMediaFailed = 32,
                      kUserChanged = 64, kCommand = 128, kMediaControl = 256, kRemoteEnd = 512;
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

// 常驻语音后台持有业务状态。SDK 独占 MQTT 客户端，借用的身份和回调与应用同寿命。
class DeviceBootstrap {
public:
    void Run(AudioService& audio, const std::function<void(CubeeVoiceState)>& on_state) {
        events_ = Control().events;
        if (!session_) {
            if (cubee_identity_load("CUAIJHKHGYTH", &identity_) != ESP_OK) {
                ESP_LOGE(kTag, "Missing or invalid CoreS3 factory identity");
                on_state(CubeeVoiceState::kMissingIdentity);
                return;
            }
            if (!SyncTime()) {
                cubee_identity_clear(&identity_);
                ESP_LOGE(kTag, "TIME_SYNC_FAILED");
                return;
            }
            device_id_ = identity_.device_id;
            trace_.Load();
            ConfigureSpeakerVolumeControl();
            telemetry_.SetVoiceRoomJoined(false);
            if (!cubee::maintenance::Ready())
                versions_.Initialize();
            if (!StartSession()) {
                ESP_LOGE(kTag, "MQTT_INIT_FAILED");
                cubee_identity_clear(&identity_);
                return;
            }
        } else {
            xEventGroupClearBits(events_, kFatal);
            ResumeCubeeSession();
        }
        cubee::LivekitUplink uplink(audio);
        while (true) {
            // 事件先清后查，避免漏掉刚到达的双订阅确认。
            xEventGroupClearBits(events_, kCommand);
            if (xEventGroupGetBits(events_) & kFatal)
                return;
            epoch_ = cubee::Session();
            if (!epoch_) {
                xEventGroupWaitBits(events_, kCommand | kFatal, pdFALSE, pdFALSE, portMAX_DELAY);
                continue;
            }
            xEventGroupClearBits(events_, kDisconnected | kMediaFailed | kRemoteEnd | kResponse);
            telemetry_.Connect(epoch_);
            trace_.Connect();
            if (!cubee::maintenance::Ready())
                versions_.Connect();
            RunRoomLoop(uplink, on_state);
            media_ = nullptr;
            on_media_state_ = {};
            connection_ = {};
            versions_.Disconnect();
            trace_.Disconnect();
            telemetry_.Disconnect();
            if (xEventGroupGetBits(events_) & kFatal) {
                request_id_.clear();
                return;
            }
            on_state(CubeeVoiceState::kReconnecting);
        }
    }

private:
    bool StartSession() {
        cubee_session_config_t config{};
        config.device_id = identity_.device_id;
        config.secret = identity_.secret;
        config.host = identity_.mqtt_host[0] ? identity_.mqtt_host : "mqtt.cubee.chat";
        config.port = identity_.mqtt_port ? identity_.mqtt_port : 8883;
        config.ctx = this;
        config.clock_ms = [](void*) -> uint64_t { return cubee::maintenance::UtcMs(); };
        config.wake = [](void*) { xEventGroupSetBits(Control().events, kCommand); };
        config.published = cubee::maintenance::Published;
        config.on_response = [](void* ctx, const cubee_message_t* m) {
            return static_cast<DeviceBootstrap*>(ctx)->ReceiveResponse(*m);
        };
        // 不接受历史控制或降级订阅；永久拒绝时等待用户重新启动会话。
        const cubee_session_policy_t policy{
            .drop_retained = true, .require_qos1 = true, .report_rejection = true};
        if (cubee_session_create_with_policy(&config, &policy, &session_) != CUBEE_OK)
            return false;
        auto* device = cubee_session_device(session_);
        cubee_route_t ota{};
        ota.type = "ota.switch";
        ota.handoff = cubee::maintenance::OnOta;
        if (trace_.Register(device, room_) != CUBEE_OK ||
            cubee_device_register_command(device, &ota) != CUBEE_OK) {
            cubee_session_destroy(session_);
            session_ = nullptr;
            return false;
        }
        cubee::BindSession(session_);
        UseCubeeSession(session_, []() {
            ESP_LOGE(kTag, "AUTH_OR_PROTOCOL_REJECTED");
            xEventGroupSetBits(Control().events, kFatal);
        });
        return true;
    }

    // SDK 完成精确主题、分片和信封校验。只接收本次请求的响应，不在网络任务解析令牌。
    bool ReceiveResponse(const cubee_message_t& response) {
        if (strcmp(response.type, "startVoiceSession"))
            return false;
        std::lock_guard lock(message_mutex_);
        if (!awaiting_epoch_ || awaiting_epoch_ != cubee::Session() ||
            awaiting_id_ != response.req_id || !incoming_.empty())
            return false;
        incoming_.assign(response.wire, response.size);
        xEventGroupSetBits(events_, kResponse);
        return true;
    }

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
        const bool published = cJSON_PrintPreallocated(root.get(), body, sizeof(body), false) &&
                               cubee::Send(epoch_, CUBEE_CHANNEL_EVENT, body) == CUBEE_OK;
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
        xEventGroupClearBits(events_, kCommand);
        if (epoch_ != cubee::Session()) {
            xEventGroupSetBits(events_, kDisconnected);
            return;
        }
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
        if (cubee::maintenance::Activity guard; guard) {
            trace_.Poll(epoch_);
            room_.Poll(Control().desired.load());
        }
        if (!cubee::maintenance::Ready())
            versions_.Poll(epoch_);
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
            const auto delay_ms = std::min({telemetry_.NextDelayMs(), trace_.NextDelayMs(),
                                            versions_.NextDelayMs(), media_delay});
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
        const bool result = WaitForConnection(connection);
        std::lock_guard lock(message_mutex_);
        awaiting_epoch_ = 0;
        incoming_.clear();
        return result;
    }

    bool WaitForConnection(cubee::VoiceConnection& connection) {
        for (unsigned retry = 0; retry < 3; ++retry) {
            {
                std::lock_guard lock(message_mutex_);
                incoming_.clear();
                awaiting_id_ = request_id_;
                awaiting_epoch_ = epoch_;
                xEventGroupClearBits(events_, kResponse);
            }
            const auto sent = cubee::Send(epoch_, CUBEE_CHANNEL_REQUEST, request_.c_str());
            if (sent != CUBEE_OK) {
                if (epoch_ != cubee::Session()) {
                    xEventGroupSetBits(events_, kDisconnected);
                    return false;
                }
                // 诊断/遥测短暂占用发送配额时沿用本次请求，等待后有界重投。
                if (sent != CUBEE_FULL || !Control().desired.load())
                    return false;
                if (Wait(kUserChanged, 200) & (kDisconnected | kFatal | kUserChanged))
                    return false;
                continue;
            }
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

    EventGroupHandle_t events_ = nullptr;
    cubee_identity_t identity_{};
    cubee_session_t* session_ = nullptr;
    uint64_t epoch_ = 0;
    std::string device_id_, request_id_, request_;
    std::mutex message_mutex_;
    uint64_t awaiting_epoch_ = 0;
    std::string awaiting_id_, incoming_;
    cubee::VoiceConnection connection_;
    cubee::RssiTelemetry telemetry_;
    cubee::VoiceTraceControl trace_;
    cubee::VoiceRoomControl room_;
    cubee::VersionTelemetry versions_;
    bool session_trace_enabled_ = false;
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
    static DeviceBootstrap bootstrap;
    while (Control().events) {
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
    if (task)
        task();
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
