#pragma once

#include <mqtt_client.h>
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace cubee {

// 设备诊断属性的命令闭环；复用 MQTT 和建会后台任务，不创建网络连接或工作线程。
class VoiceTraceControl {
public:
    static constexpr size_t kMaxCommandBytes = 1024;

    // 开机恢复实际值及最近八个成功命令；缺少配置或读取失败时关闭诊断。
    void Load(const std::string& device_id);
    // 两个 SUBACK 成功后补报保存值；传输断开时暂停工作，保留已受理结果。
    void Connect();
    void Disconnect();
    // 复用现有属性报文校验，将合法房间属性转交独立的非持久化控制器。
    void SetRoomHandler(const std::function<bool(const std::string&, bool)>& handler) {
        room_handler_ = handler;
    }
    // 读取线程安全快照；apply 首次安排主任务，未完成返回空，失败返回负数。
    void SetSpeakerVolumeHandlers(const std::function<int()>& read,
                                  const std::function<std::optional<int>(int)>& apply);
    // MQTT 回调仅做有界解析、入队，队列满时非阻塞返回 BUSY；不在回调写 NVS。
    bool Submit(const std::string& json, esp_mqtt_client_handle_t client);
    // 原后台任务处理一个命令及当前值补报；失败后最多每秒重试一次入队。
    void Poll(esp_mqtt_client_handle_t client);
    bool HasPendingCommand() const;
    uint32_t NextDelayMs() const;
    // 新采集操作在入口复制此值，既有采集按原选择收尾。
    bool enabled() const { return state_.enabled != 0; }

private:
    struct Entry {
        char req_id[129]{};
        uint8_t enabled = 0;
    };
    // 单 blob 原子提交实际值和去重记录，避免重启后旧命令重新打开已关闭的诊断。
    struct State {
        uint32_t version = 1;
        uint8_t enabled = 0, next = 0;
        uint8_t reserved[2]{};
        std::array<Entry, 8> entries{};
    } state_;
    struct Command {
        std::string req_id;
        bool enabled = false, room = false;
        bool speaker_volume = false, started = false;
        int volume = 0;
        const char* result = nullptr;
    };
    struct VolumeEntry {
        char req_id[129]{};
        uint8_t volume = 0;
    };

    static std::optional<Command> Parse(const std::string& json);
    bool PublishAck(esp_mqtt_client_handle_t client, const Command& command,
                    const char* code) const;
    const char* Apply(const Command& command);
    // 音量沿用原设备设置保存；八条 RAM 成功记录只负责本次运行跨 MQTT 重连去重。
    void RememberSpeakerVolume(const Command& command);

    std::string ack_topic_, telemetry_topic_;
    std::function<bool(const std::string&, bool)> room_handler_;
    std::function<int()> read_volume_;
    std::function<std::optional<int>(int)> apply_volume_;
    std::array<VolumeEntry, 8> volume_history_{};
    size_t next_volume_history_ = 0;
    int reported_volume_ = -1;
    bool volume_actual_pending_ = false;
    mutable std::mutex mutex_;
    std::deque<Command> pending_;
    std::optional<Command> active_;
    bool connected_ = false, actual_pending_ = false;
    int64_t retry_after_us_ = 0;
};

}  // namespace cubee
