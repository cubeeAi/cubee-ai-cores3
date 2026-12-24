#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include "voice_connection.h"

class AudioService;

namespace cubee {

// 在建会后台任务持有 LiveKit 与 PCM 源；不接管 I2S，不持久化 token。
class LivekitUplink {
public:
    explicit LivekitUplink(AudioService& audio);
    ~LivekitUplink();
    // 入房时固定诊断选择；最多等待 30 秒确认连接，不以 PCM 数量判断入房。
    bool Start(const VoiceConnection& connection, bool trace_enabled,
               const std::function<void()>& on_failure, const std::function<bool()>& should_connect,
               const std::function<void()>& on_control_pending);
    // 建会后台收到事件后处理有界控制队列；只在本轮房间存活时调用。
    void Poll();
    // 仅会话后台调用；绑定当前原输出，先停止本地播放，再可靠通知 Agent。
    bool RequestInterrupt(bool touch);
    bool EndRequested() const;
    const std::string& EndRequestId() const;
    bool IsSpeaking();
    // 本地语音或实际可听播放的最近活动时刻；零表示本轮尚无对话，单位为单调微秒。
    int64_t LastDialogueActivityUs();
    // 真实房间连接事实，独立于麦克风开始发布或 AI 就绪。
    bool IsJoined() const;
    // 停止采集，释放本轮房间和捕获管线；允许重复调用。
    void Stop();

private:
    bool PublishInterrupt();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace cubee
