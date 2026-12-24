#include "deskpet_face.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace cubee {
namespace {

constexpr int kWidth = 128;
constexpr int kHeight = 64;
constexpr uint32_t kStepMs = 20;
constexpr uint32_t kMaxSteps = 5;
constexpr uint32_t kPauseResetMs = 1000;
constexpr float kPi = 3.14159265358979323846F;
using Pixels = std::array<uint8_t, 1024>;
// 沿用 deskpetv1 的 bmp_zzz，16×16、逐行 MSB-first；无需加载图片或字体。
constexpr uint8_t kSleepZzz[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3c, 0x00, 0x0c, 0x00,
                                 0x18, 0x00, 0x30, 0x00, 0x7e, 0x00, 0x00, 0x3c, 0x00, 0x0c, 0x00,
                                 0x18, 0x00, 0x30, 0x00, 0x7c, 0x00, 0x00, 0x00, 0x00, 0x00};

// 写入行优先、MSB-first 位图；所有绘图原语最终经过同一边界检查。
void Pixel(Pixels& pixels, int x, int y, bool white) {
    if (x < 0 || x >= kWidth || y < 0 || y >= kHeight) {
        return;
    }
    const auto index = static_cast<std::size_t>(y * (kWidth / 8) + x / 8);
    const auto mask = static_cast<uint8_t>(0x80U >> (x & 7));
    if (white) {
        pixels[index] |= mask;
    } else {
        pixels[index] &= static_cast<uint8_t>(~mask);
    }
}

// 填充经过画布裁剪的矩形，空尺寸不产生绘制。
void Rect(Pixels& pixels, int x, int y, int w, int h, bool white) {
    for (int py = std::max(0, y); py < std::min(kHeight, y + h); ++py) {
        for (int px = std::max(0, x); px < std::min(kWidth, x + w); ++px) {
            Pixel(pixels, px, py, white);
        }
    }
}

// 复用旧 OLED 驱动的整数圆角判定，避免引入字体、图片或抗锯齿依赖。
void RoundRect(Pixels& pixels, int x, int y, int w, int h, int radius, bool white) {
    if (w <= 0 || h <= 0) {
        return;
    }
    radius = std::clamp(radius, 0, std::min(w, h) / 2);
    const int left = x + radius;
    const int right = x + w - radius - 1;
    const int top = y + radius;
    const int bottom = y + h - radius - 1;
    for (int py = std::max(0, y); py < std::min(kHeight, y + h); ++py) {
        for (int px = std::max(0, x); px < std::min(kWidth, x + w); ++px) {
            int cx = px < left ? left : right;
            int cy = py < top ? top : bottom;
            if (px >= left && px <= right) {
                cx = px;
            }
            if (py >= top && py <= bottom) {
                cy = py;
            }
            if (radius == 0 || (px >= left && px <= right) || (py >= top && py <= bottom) ||
                (px - cx) * (px - cx) + (py - cy) * (py - cy) <= radius * radius) {
                Pixel(pixels, px, py, white);
            }
        }
    }
}

// 复现白色高光与开心眼睑使用的实心圆，循环范围限制在画布内。
void Circle(Pixels& pixels, int cx, int cy, int radius, bool white) {
    for (int y = std::max(0, cy - radius); y <= std::min(kHeight - 1, cy + radius); ++y) {
        for (int x = std::max(0, cx - radius); x <= std::min(kWidth - 1, cx + radius); ++x) {
            if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= radius * radius) {
                Pixel(pixels, x, y, white);
            }
        }
    }
}

// 使用旧固件的加速度、阻尼和速度递推；调用方保证固定物理步长。
void Spring(float& current, float target, float& velocity, float stiffness, float damping) {
    velocity = (velocity + (target - current) * stiffness) * damping;
    current += velocity;
}

// 相位始终限制在单周期内，避免长时间运行后 float 大数失去动画精度。
void Phase(float& phase, float delta) {
    phase += delta;
    if (phase >= 2.0F * kPi) {
        phase -= 2.0F * kPi;
    }
}

}  // namespace

DeskpetFace::DeskpetFace(uint32_t seed) : random_state_(seed == 0 ? 0x6D2B79F5U : seed) {
    ResetAnimation();
}

void DeskpetFace::Eye::Reset(float center_x, float width, float height, float pupil_offset_y) {
    *this = Eye{};
    x = target_x = center_x - width / 2.0F;
    y = target_y = 32.0F - height / 2.0F;
    w = target_w = width;
    h = target_h = height;
    pupil_y = target_pupil_y = pupil_offset_y;
}

void DeskpetFace::Eye::Step() {
    Spring(x, target_x, vel_x, 0.12F, 0.60F);
    Spring(y, target_y, vel_y, 0.12F, 0.60F);
    Spring(w, target_w, vel_w, 0.12F, 0.60F);
    Spring(h, target_h, vel_h, 0.12F, 0.60F);
    Spring(pupil_x, target_pupil_x, pupil_vel_x, 0.08F, 0.50F);
    Spring(pupil_y, target_pupil_y, pupil_vel_y, 0.08F, 0.50F);
}

void DeskpetFace::SetState(FaceState state) {
    if (state == state_) {
        return;
    }
    state_ = state;
    ResetAnimation();
}

void DeskpetFace::ResetAnimation() {
    const bool listening = state_ == FaceState::Listening;
    const bool speaking = state_ == FaceState::Speaking;
    const float width = listening ? 30.0F : speaking ? 40.0F : 38.0F;
    const float height = listening ? 45.0F : speaking ? 32.0F : 30.0F;
    left_eye_.Reset(36.0F, width, height, listening ? -2.0F : 0.0F);
    right_eye_.Reset(92.0F, width, height, listening ? -2.0F : 0.0F);
    clock_ready_ = false;
    blinking_ = false;
    gaze_x_ = gaze_y_ = 0.0F;
    breathing_phase_ = 0.0F;
    waking_progress_ = 0.0F;
    // 说话态初帧张口，便于尚未推进动画时辨认三态；后续为本地模拟节奏。
    speaking_phase_ = speaking ? kPi / 2.0F : 0.0F;
    gaze_interval_ms_ = 3000;
}

uint32_t DeskpetFace::Random(uint32_t minimum, uint32_t maximum) {
    random_state_ ^= random_state_ << 13;
    random_state_ ^= random_state_ >> 17;
    random_state_ ^= random_state_ << 5;
    return minimum + random_state_ % (maximum - minimum);
}

void DeskpetFace::Advance(uint32_t now_ms) {
    if (!clock_ready_) {
        clock_ready_ = true;
        last_step_ms_ = blink_started_ms_ = last_gaze_ms_ = now_ms;
        blink_interval_ms_ = Random(1000, 4000);
        return;
    }
    const uint32_t elapsed = now_ms - last_step_ms_;
    const uint32_t available_steps = elapsed / kStepMs;
    if (available_steps == 0) {
        return;
    }
    const uint32_t steps = std::min(available_steps, kMaxSteps);
    last_step_ms_ = now_ms - elapsed % kStepMs;
    if (elapsed >= kPauseResetMs) {
        // 只对真正的长停顿重排；100ms 刷屏稍有抖动时也重排，会让眨眼永远等不到。
        blinking_ = false;
        blink_started_ms_ = last_gaze_ms_ = last_step_ms_ - (steps - 1) * kStepMs;
        blink_interval_ms_ = Random(2000, 6000);
    }
    for (uint32_t i = steps; i > 0; --i) {
        SimulateStep(last_step_ms_ - (i - 1) * kStepMs);
    }
}

void DeskpetFace::SimulateStep(uint32_t step_ms) {
    const bool speaking = state_ == FaceState::Speaking;
    const bool waking = state_ == FaceState::Waking;
    // 沿用原工程 sin(now/800) 的呼吸节奏；局部相位避免长期运行后浮点精度下降。
    Phase(breathing_phase_, static_cast<float>(kStepMs) / 800.0F);
    if (waking) {
        // 只推进醒来造型；连接尚未就绪时保持半睁眼，不由动画时长宣告可以说话。
        waking_progress_ = std::min(1.0F, waking_progress_ + static_cast<float>(kStepMs) / 1200.0F);
    }
    if (!blinking_ && step_ms - blink_started_ms_ >= blink_interval_ms_) {
        blinking_ = true;
        blink_started_ms_ = step_ms;
        blink_interval_ms_ = Random(2000, 6000);
    } else if (blinking_ && step_ms - blink_started_ms_ >= 120) {
        blinking_ = false;
    }
    if (speaking) {
        Phase(speaking_phase_, 2.0F * kPi * 2.1F * static_cast<float>(kStepMs) / 1000.0F);
    }
    // 原工程在各个情绪下均保留扫视；聆听态缩小幅度，仍能看出在关注周围。
    if (!blinking_ && step_ms - last_gaze_ms_ >= gaze_interval_ms_) {
        last_gaze_ms_ = step_ms;
        gaze_interval_ms_ = Random(500, 3000);
        const uint32_t direction = Random(0, 10);
        gaze_x_ = gaze_y_ = 0.0F;
        if (direction >= 4 && direction <= 7) {
            gaze_x_ = (direction == 4 || direction == 6) ? -6.0F : 6.0F;
            gaze_y_ = direction <= 5 ? -4.0F : 4.0F;
        } else if (direction >= 8) {
            gaze_x_ = direction == 8 ? 8.0F : -8.0F;
        }
    }

    const float breath = std::sin(breathing_phase_) * 1.5F;
    const float gaze_scale = waking ? 0.3F : state_ == FaceState::Listening ? 0.6F : 1.0F;
    const float gaze_x = gaze_x_ * gaze_scale;
    const float gaze_y = gaze_y_ * gaze_scale;
    float width = 38.0F;
    float height = 30.0F + breath;
    float pupil_y = gaze_y;
    float bob = breath * 0.6F;
    if (waking) {
        width = 38.0F - 4.0F * waking_progress_;
        height = 30.0F + 8.0F * waking_progress_ + breath;
        pupil_y = gaze_y - 2.0F * waking_progress_;
    } else if (state_ == FaceState::Listening) {
        width = 30.0F;
        height = 45.0F + breath;
        pupil_y = gaze_y - 2.0F;
    } else if (speaking) {
        const float rhythm = std::sin(speaking_phase_);
        width = 40.0F + rhythm * 1.5F;
        height = 32.0F + rhythm * 1.5F + breath;
        bob += rhythm;
    }
    if (blinking_) {
        height = 2.0F;
    }
    // 以原双眼中心缩放，避免纵向睁眼和开心眼切换时挤占小嘴区域。
    Eye* eyes[] = {&left_eye_, &right_eye_};
    const float centers[] = {36.0F, 92.0F};
    for (int i = 0; i < 2; ++i) {
        Eye& eye = *eyes[i];
        eye.target_x = centers[i] - width / 2.0F + gaze_x * 0.3F;
        eye.target_y = 32.0F - height / 2.0F + gaze_y * 0.3F + bob;
        eye.target_w = width;
        eye.target_h = height;
        eye.target_pupil_x = gaze_x;
        eye.target_pupil_y = pupil_y;
        eye.Step();
    }
}

void DeskpetFace::Render(std::array<uint8_t, 1024>& pixels) const {
    pixels.fill(0);
    const Eye* eyes[] = {&left_eye_, &right_eye_};
    for (const Eye* eye : eyes) {
        const int x = static_cast<int>(eye->x);
        const int y = static_cast<int>(eye->y);
        const int w = std::max(2, static_cast<int>(eye->w));
        const int h = std::max(2, static_cast<int>(eye->h));
        const int radius = w < 20 ? 3 : 8;
        RoundRect(pixels, x, y, w, h, radius, true);
        const int pw = std::min(w, std::max(4, static_cast<int>(w / 2.2F)));
        const int ph = std::min(h, std::max(4, static_cast<int>(h / 2.2F)));
        const int px =
            std::clamp(x + w / 2 + static_cast<int>(eye->pupil_x) - pw / 2, x, x + w - pw);
        const int py =
            std::clamp(y + h / 2 + static_cast<int>(eye->pupil_y) - ph / 2, y, y + h - ph);
        RoundRect(pixels, px, py, pw, ph, radius / 2, false);
        if (w > 15 && h > 15) {
            Circle(pixels, px + pw - 4, py + 4, 2, true);
        }
        if (state_ == FaceState::Speaking) {
            Rect(pixels, x, y + h - 12, w, 14, false);
            Circle(pixels, x + w / 2, y + h + 6, static_cast<int>(w / 1.3F), false);
        } else if (state_ == FaceState::Sleeping) {
            // 与 deskpetv1 的 MOOD_SLEEPY 一致：遮住上半眼，保留沉重的下眼睑。
            Rect(pixels, x, y, w, h / 2 + 2, false);
        } else if (state_ == FaceState::Waking) {
            // 眼睑从困倦缓慢抬起，等待期间仍有遮挡；媒体就绪后才切为完全睁眼的聆听。
            const int lid = static_cast<int>(h * (0.5F - 0.25F * waking_progress_)) + 2;
            Rect(pixels, x, y, w, lid, false);
        }
    }

    // 小嘴最后绘制，避免开心眼睛的大圆遮罩擦掉中央下方的口型。
    if (state_ == FaceState::Sleeping) {
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                if ((kSleepZzz[y * 2 + x / 8] & (0x80U >> (x & 7))) != 0) {
                    Pixel(pixels, 110 + x, y, true);
                }
            }
        }
    } else if (state_ == FaceState::Listening) {
        RoundRect(pixels, 60, 57, 9, 2, 1, true);
    } else if (state_ == FaceState::Speaking) {
        const float amplitude = std::max(0.0F, std::sin(speaking_phase_));
        const int width = 8 + static_cast<int>(std::lround(2.0F * amplitude));
        const int height = 2 + static_cast<int>(std::lround(4.0F * amplitude));
        const int x = 64 - width / 2;
        const int y = 58 - height / 2;
        RoundRect(pixels, x, y, width, height, std::min(3, height / 2), true);
        if (height >= 4) {
            RoundRect(pixels, x + 1, y + 1, width - 2, height - 2, std::max(1, height / 2 - 1),
                      false);
        }
    }
}

}  // namespace cubee
