#pragma once

#include <array>
#include <functional>
#include <optional>
#include "transport.h"
#include "voice_room_control.h"

namespace cubee {
// 产品属性只保留硬件执行、跨重启的跟踪配置和实际值上报。
class VoiceTraceControl {
public:
    void Load();
    cubee_status_t Register(cubee_device_t* device, VoiceRoomControl& room);
    void Connect();
    void Disconnect();
    // 读取线程安全快照；apply 首次安排主任务，未完成返回空，失败返回负数。
    void SetSpeakerVolumeHandlers(const std::function<int()>& read,
                                  const std::function<std::optional<int>(int)>& apply);
    void Poll(uint64_t epoch);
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
    static uint64_t Intent(const cubee_message_t* message);
    static cubee_result_t Validate(void*, const cubee_message_t* message);
    static cubee_result_t Execute(void* ctx, uint64_t handle, const cubee_message_t* message);
    cubee_result_t Apply(const char* req, bool enabled);
    void CheckVolume();
    VoiceRoomControl* room_ = nullptr;
    std::function<int()> read_volume_;
    std::function<std::optional<int>(int)> apply_volume_;
    uint64_t volume_handle_ = 0;
    int target_volume_ = 0;
    int reported_volume_ = -1;
    bool volume_actual_pending_ = false;
    bool connected_ = false, actual_pending_ = false;
    int64_t retry_after_us_ = 0;
};

}  // namespace cubee
