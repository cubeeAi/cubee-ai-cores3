#pragma once

class AudioService;

// Cubee 房间与媒体状态快照，屏幕任务只读。
enum class CubeeVoiceState {
    kStarting,
    kConnecting,
    kReconnecting,
    kStreaming,
    kSpeaking,
    kDisconnecting,
    kIdle,
    kWakeUnavailable,
    kMissingIdentity,
    kFailed
};

// 常驻后台维护 MQTT；唤醒后重新建会，退房后恢复本地检测。
void RunCubeeDeviceBootstrap(AudioService& audio);

// 主任务负责持久化音量，后台通过原子快照上报实际值。
void ProcessVolumeCommand();
void SetCubeeSpeakerVolumeActual(int volume);
int GetCubeeSpeakerVolumeActual();

// 本地唤醒事件只允许发起连接。
void HandleCubeeWake();
bool CubeeCanUpdate();

// 属性命令设置目标值，重复写相同值不触发新操作，不持久化。
void SetCubeeVoiceRoomDesired(bool joined);

// 供显示适配器读取状态快照，不包含连接凭据。
CubeeVoiceState GetCubeeVoiceState();

// 仅投递来源，实际媒体取消由常驻会话后台执行。
enum class CubeeInterruptSource { kButton = 1, kTouch = 2 };
bool RequestCubeeVoiceInterrupt(CubeeInterruptSource source);
