#pragma once

#include <cstdint>

namespace cubee {
// 各段墙钟耗时包含抢占与等待；CPU 占用单独取 FreeRTOS 任务运行时间差。
enum class AudioWorkStage { kAfeFeed, kOpusEncode, kOpusDecode, kPcmRead, kPcmSink, kCount };

// 房间启动前安装一次透明编解码代理；计时由现有会话诊断开关控制。
bool InitializeAudioRuntimeTrace(bool enabled);
// 仅会话后台每五秒调用，不在媒体回调中分配内存、扫描任务或打印日志。
void PublishAudioRuntimeTrace();

// 固定标量计时，无逐帧日志；诊断关闭时不读取时钟。
class AudioWorkScope {
public:
    explicit AudioWorkScope(AudioWorkStage stage);
    ~AudioWorkScope();
    AudioWorkScope(const AudioWorkScope&) = delete;
    AudioWorkScope& operator=(const AudioWorkScope&) = delete;

private:
    AudioWorkStage stage_;
    int64_t started_us_;
};
}  // namespace cubee
