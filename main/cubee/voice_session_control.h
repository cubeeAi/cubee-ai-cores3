#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace cubee {
inline constexpr char kVoiceControlTopic[] = "cubee.voice.control.v1";

// 纯协议结果；ACK 发布成功后，会话后台才执行 end_session。
struct VoiceControlResult {
    std::string ack;
    bool end_session = false;
    std::string request_id;
    std::string output_id{};
    bool output_started = false, output_ended = false;
    bool output_interrupted = false;
};

// 每轮房间独占，最多缓存八条结果；不访问网络、硬件或持久化凭据。
class VoiceSessionControl {
public:
    void Start(const std::string& session_id, const std::string& device_id);
    void Stop();
    // 返回 0 表示无关，1 表示接受，-1 表示拒绝；可选 ack_code 仅输出受限诊断枚举。
    int InterruptAck(std::string_view sender, std::string_view body,
                     std::string_view expected_sender, std::string_view request,
                     std::string_view output, std::string* ack_code = nullptr) const;
    // now 保留 Unix 秒小数；mono_ms 只用于缓存期限，避免校时改变幂等窗口。
    VoiceControlResult Handle(std::string_view topic, std::string_view sender,
                              std::string_view body, double now, int64_t mono_ms);

private:
    struct Result {
        std::string sender, request_id, body, ack;
        int64_t saved_ms = 0;
        bool end_session = false;
    };
    std::string session_id_, device_id_;
    std::string active_output_id_, active_output_sender_;
    std::array<Result, 8> results_{};
    size_t next_ = 0;
    uint64_t seq_ = 0;
    bool has_seq_ = false;
    uint64_t output_seq_ = 0;
    bool has_output_seq_ = false;
    bool ending_ = false;
    uint32_t ack_number_ = 0;
};
}  // namespace cubee
