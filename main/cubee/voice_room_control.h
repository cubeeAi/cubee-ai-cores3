#pragma once

#include <mqtt_client.h>
#include <array>
#include <functional>
#include <mutex>
#include <string>

namespace cubee {

// 非持久化房间属性：命令意图与实际入房分离，回执在本次运行内跨 MQTT 重连恢复。
class VoiceRoomControl {
public:
    // 请求回调只修改期望状态并发事件，不得执行网络、音频或重新进入本对象。
    void Initialize(const std::string& device_id, const std::function<void(bool)>& request);
    void Connect();
    void Disconnect();
    // 已由属性解析入口校验 reqId 和 bool；MQTT 回调只进行有界接单。
    bool Submit(const std::string& req_id, bool joined);
    // 实际入房状态独立于采集/播放；退出完成前不将正在退出当作 false。
    void Begin();
    void Observe(bool joined);
    void Finish(bool joined, bool failed);
    // 后台处理最新意图；发送调度使用零等待 MQTT 自定义事件。
    void Poll(esp_mqtt_client_handle_t client, bool desired);
    bool HasPendingCommand() const;
    uint32_t NextDelayMs() const;
    // 以下方法仅由原 MQTT 任务调用，避免 enqueue 与业务锁反转及早到 PUBACK。
    void Schedule(esp_mqtt_client_handle_t client);
    void Flush(esp_mqtt_client_handle_t client);
    void Published(int msg_id, bool deleted = false);

private:
    struct Report {
        std::string body;
        int packet_id = -1;  // -1 待发、0 已确认、正值为当前连接在途 ID。
        bool Complete() const { return body.empty() || packet_id == 0; }
    };
    struct Command {
        std::string req_id;
        bool target = false, dispatched = false, done = false;
        uint64_t order = 0;
        const char* code = nullptr;
        Report accepted, final;
    };
    struct History {
        std::string req_id;
        bool target = false;
        std::string final_body;
    };
    static std::string Ack(const std::string& req_id, const char* code);
    void Complete(Command& command, const char* code);
    bool HasUnsent() const;
    void ResetPackets();

    mutable std::mutex mutex_;
    std::array<Command, 4> commands_{};
    std::array<History, 8> history_{};
    Report rejection_;
    size_t next_history_ = 0;
    uint64_t order_ = 0;
    std::string ack_topic_;
    std::function<void(bool)> request_;
    bool connected_ = false, event_pending_ = false, joined_ = false, busy_ = false;
    int64_t retry_after_us_ = 0;
};

}  // namespace cubee
