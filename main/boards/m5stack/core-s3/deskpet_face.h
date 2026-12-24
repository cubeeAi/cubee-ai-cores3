#pragma once

#include <array>
#include <cstdint>

namespace cubee {

// 由真实业务状态映射的睡觉、醒来、聆听与说话表情，不直接控制媒体会话。
enum class FaceState { Sleeping, Waking, Listening, Speaking };

// 以固定内存维护 DeskPet 双眼动画，输出可供 LVGL I1 使用的 128×64 单色像素。
// Eye 弹簧与双眼绘图移植自deskpetv1；原 Arduino 参考注明
// EDISON SCIENCE CORNER / ESCLABS。小嘴和交互状态映射由 Cubee 实现。
// 本类不访问设备、ESP 或 LVGL；调用方须在同一任务内串行调用。
class DeskpetFace {
public:
    // seed 决定本地随机序列；零种子使用固定非零替代值，不申请动态内存。
    explicit DeskpetFace(uint32_t seed);

    // 切换本地表情并清除上个状态的眨眼、视线和速度；相同状态不重置动画。
    void SetState(FaceState state);

    // 返回当前表情；不能用它判断设备是否正在采集或播放音频。
    FaceState GetState() const { return state_; }

    // now_ms 为单调毫秒计数，允许 uint32_t 回绕；首次调用建立时基。
    // 每次最多执行五个 20ms 物理步；普通刷屏抖动不重排动作，一秒以上停顿丢弃旧进度。
    void Advance(uint32_t now_ms);

    // 覆写 pixels 全部内容：每行 16 字节，按行 MSB-first，1 为白色、0 为黑色。
    // 输出只有 1024 字节像素，不含 LVGL 调色板；此方法不推进动画。
    void Render(std::array<uint8_t, 1024>& pixels) const;

private:
    // 单只眼睛的几何和瞳孔使用独立弹簧；字段始终保存在对象内。
    struct Eye {
        float x = 0.0F;
        float y = 0.0F;
        float w = 0.0F;
        float h = 0.0F;
        float target_x = 0.0F;
        float target_y = 0.0F;
        float target_w = 0.0F;
        float target_h = 0.0F;
        float pupil_x = 0.0F;
        float pupil_y = 0.0F;
        float target_pupil_x = 0.0F;
        float target_pupil_y = 0.0F;
        float vel_x = 0.0F;
        float vel_y = 0.0F;
        float vel_w = 0.0F;
        float vel_h = 0.0F;
        float pupil_vel_x = 0.0F;
        float pupil_vel_y = 0.0F;

        // 将当前值与目标值一起初始化，清除切换前的速度和瞳孔偏移。
        void Reset(float center_x, float width, float height, float pupil_offset_y);
        // 执行一个 20ms 步长的旧固件弹簧/阻尼公式，不分配内存。
        void Step();
    };

    // 重置当前状态的几何、局部相位与计时，保留 PRNG 的连续性。
    void ResetAnimation();
    // 执行单个物理步；step_ms 只用于有界眨眼和扫视计时。
    void SimulateStep(uint32_t step_ms);
    // 返回 [minimum, maximum) 的确定性随机数；内部只使用 xorshift32 状态。
    uint32_t Random(uint32_t minimum, uint32_t maximum);

    FaceState state_ = FaceState::Sleeping;
    Eye left_eye_;
    Eye right_eye_;
    uint32_t random_state_;
    bool clock_ready_ = false;
    bool blinking_ = false;
    uint32_t last_step_ms_ = 0;
    uint32_t blink_started_ms_ = 0;
    uint32_t blink_interval_ms_ = 0;
    uint32_t last_gaze_ms_ = 0;
    uint32_t gaze_interval_ms_ = 3000;
    float gaze_x_ = 0.0F;
    float gaze_y_ = 0.0F;
    float breathing_phase_ = 0.0F;
    float waking_progress_ = 0.0F;
    float speaking_phase_ = 0.0F;
};

}  // namespace cubee
