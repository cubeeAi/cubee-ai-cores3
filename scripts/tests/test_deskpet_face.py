"""编译生产表情核心，验证口型、时基和固定内存边界；不连接屏幕或媒体。"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FACE_DIR = ROOT / "main/boards/m5stack/core-s3"
DRIVER = r"""
#include "deskpet_face.h"
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

using cubee::DeskpetFace;
using cubee::FaceState;
using Pixels = std::array<uint8_t, 1024>;
static bool forbid_allocation = false;

// 所有场景均禁止通过 new/new[] 申请内存，生产核心若回归为动态存储会立即失败。
void* operator new(std::size_t size) {
    if (forbid_allocation) std::abort();
    void* pointer = std::malloc(size);
    if (!pointer) std::abort();
    return pointer;
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

struct Frame {
    uint32_t before = 0x12345678;
    Pixels pixels{};
    uint32_t after = 0xABCDEF01;
};

// 从公开字节格式读单像素，同时用哨兵检测输出缓冲前后的越界写。
void Render(const DeskpetFace& face, Frame& frame) {
    face.Render(frame.pixels);
    assert(frame.before == 0x12345678 && frame.after == 0xABCDEF01);
}
bool White(const Frame& frame, int x, int y) {
    return (frame.pixels[y * 16 + x / 8] & (0x80U >> (x & 7))) != 0;
}

int main(int argc, char** argv) {
    assert(argc == 2);
    forbid_allocation = true;
    Frame a, b, c;
    if (std::strcmp(argv[1], "mouths") == 0) {
        DeskpetFace face(0), zero_seed_repeat(0);
        assert(face.GetState() == FaceState::Sleeping);
        Render(face, a); Render(zero_seed_repeat, b);
        assert(a.pixels == b.pixels);
        assert(!White(a, 64, 58));
        assert(!White(a, 18, 32) && White(a, 18, 35) && !White(a, 0, 0));
        // 与 deskpetv1 一致的半垂眼睑和右上 Zzz；唤醒后两者消失。
        assert(White(a, 120, 3));
        Render(face, b); assert(a.pixels == b.pixels);
        face.SetState(FaceState::Listening);
        assert(face.GetState() == FaceState::Listening);
        Render(face, a);
        assert(White(a, 21, 20) && !White(a, 120, 3));
        assert(White(a, 64, 57) && White(a, 64, 58) && !White(a, 64, 56));
        face.SetState(FaceState::Speaking); Render(face, a);
        assert(White(a, 64, 55) && White(a, 64, 60) && !White(a, 64, 58));
    } else if (std::strcmp(argv[1], "waking") == 0) {
        DeskpetFace face(42);
        face.SetState(FaceState::Waking);
        Render(face, a);
        assert(!White(a, 120, 3) && !White(a, 64, 58));
        bool changed = false;
        for (uint32_t ms = 0; ms <= 15000; ms += 120) {
            face.Advance(ms); Render(face, b);
            changed |= a.pixels != b.pixels;
            // 即使建连很慢，动画不能自行宣告收音已就绪，也不能出现聆听的小嘴。
            assert(face.GetState() == FaceState::Waking);
            for (int y = 55; y <= 61; ++y)
                for (int x = 60; x <= 68; ++x) assert(!White(b, x, y));
        }
        assert(changed);
        // 实际就绪立即完全睁眼，不等待固定动画时长；失败则恢复困倦。
        face.SetState(FaceState::Listening); Render(face, b);
        assert(White(b, 21, 20) && White(b, 64, 57));
        face.SetState(FaceState::Sleeping); Render(face, c);
        assert(White(c, 120, 3) && !White(c, 64, 58));
    } else if (std::strcmp(argv[1], "deterministic") == 0) {
        DeskpetFace first(42), same(42), other(43);
        Render(first, a); const Pixels initial = a.pixels;
        bool changed = false, seed_changed = false;
        for (uint32_t ms = 0; ms <= 12000; ms += 40) {
            first.Advance(ms); same.Advance(ms); other.Advance(ms);
            Render(first, a); Render(same, b); Render(other, c);
            assert(a.pixels == b.pixels);
            changed |= a.pixels != initial;
            seed_changed |= a.pixels != c.pixels;
        }
        assert(changed && seed_changed);
    } else if (std::strcmp(argv[1], "fixed_step") == 0) {
        DeskpetFace fine(7), display(7);
        for (uint32_t ms = 0; ms <= 10000; ms += 20) {
            fine.Advance(ms);
            if (ms % 40 == 0) {
                display.Advance(ms);
                Render(fine, a); Render(display, b);
                assert(a.pixels == b.pixels);
            }
        }
    } else if (std::strcmp(argv[1], "jitter") == 0) {
        // SPI 刷屏下 100ms 回调可能延迟到 120ms；不能不断重置眨眼和扫视时钟。
        for (auto state : {FaceState::Sleeping, FaceState::Listening}) {
            DeskpetFace face(42);
            face.SetState(state);
            int changed_frames = 0, minimum_span = 64;
            int minimum_center = 128, maximum_center = 0;
            for (uint32_t ms = 0; ms <= 15000; ms += 120) {
                face.Advance(ms); Render(face, a);
                if (ms > 0 && a.pixels != b.pixels) ++changed_frames;
                b.pixels = a.pixels;
                int top = 64, bottom = -1, left = 128, right = -1;
                for (int y = 0; y < 55; ++y) {
                    for (int x = 5; x < 59; ++x) {
                        if (!White(a, x, y)) continue;
                        if (y < top) top = y;
                        if (y > bottom) bottom = y;
                        if (x < left) left = x;
                        if (x > right) right = x;
                    }
                }
                if (bottom >= top) {
                    const int span = bottom - top + 1;
                    if (span < minimum_span) minimum_span = span;
                    const int center = left + right;
                    if (center < minimum_center) minimum_center = center;
                    if (center > maximum_center) maximum_center = center;
                }
            }
            assert(changed_frames >= 10);
            if (state == FaceState::Listening) {
                assert(minimum_span < 30); // 实际眨眼，不能仅靠呼吸变化通过。
                assert(maximum_center - minimum_center >= 4); // 聆听态也会轻微扫视。
            }
        }
    } else if (std::strcmp(argv[1], "wrap") == 0) {
        DeskpetFace wrapped(19), linear(19);
        for (uint32_t ms = 0; ms <= 10000; ms += 40) {
            wrapped.Advance(0xFFFFFF00U + ms); linear.Advance(ms);
            Render(wrapped, a); Render(linear, b);
            assert(a.pixels == b.pixels);
        }
    } else if (std::strcmp(argv[1], "pause") == 0) {
        DeskpetFace paused(9), five_steps(9);
        paused.Advance(0); five_steps.Advance(0);
        paused.Advance(1000000); five_steps.Advance(100);
        Render(paused, a); Render(five_steps, b);
        assert(a.pixels == b.pixels);
        // 连续停顿仍只推进有界物理步，不补播过期眨眼或扫视。
        for (uint32_t ms = 2000000; ms <= 10000000; ms += 1000000) {
            paused.Advance(ms); Render(paused, a);
        }
    } else if (std::strcmp(argv[1], "reset") == 0) {
        DeskpetFace face(42), fresh(999);
        for (uint32_t ms = 0; ms <= 7000; ms += 20) face.Advance(ms);
        Render(face, a);
        face.SetState(FaceState::Sleeping); Render(face, b);
        assert(a.pixels == b.pixels);
        face.SetState(FaceState::Listening); fresh.SetState(FaceState::Listening);
        Render(face, a); Render(fresh, b);
        assert(a.pixels == b.pixels);
        face.SetState(FaceState::Speaking);
        for (uint32_t ms = 0; ms <= 4000; ms += 40) {
            face.Advance(ms); Render(face, a);
            // 口型始终保留白边，不能被开心眼睑的黑色遮罩擦掉。
            bool mouth_visible = false;
            for (int y = 55; y <= 61; ++y)
                for (int x = 58; x <= 69; ++x) mouth_visible |= White(a, x, y);
            assert(mouth_visible);
        }
    } else {
        return 2;
    }
    return 0;
}
"""


class DeskpetFaceTest(unittest.TestCase):
    """通过公开接口执行生产 C++，避免为测试另写动画实现。"""

    @classmethod
    def setUpClass(cls):
        """主机只编译一次；依赖已有 C++ 编译器，不需要 ESP-IDF 或 LVGL。"""
        compiler = shutil.which("g++") or shutil.which("clang++")
        if compiler is None:
            raise unittest.SkipTest("需要本机已有 g++ 或 clang++")
        cls.temp = tempfile.TemporaryDirectory(prefix="cubee-deskpet-host-")
        cls.addClassCleanup(cls.temp.cleanup)
        path = Path(cls.temp.name)
        driver = path / "driver.cc"
        driver.write_text(DRIVER, encoding="utf-8")
        cls.program = path / "face-test"
        result = subprocess.run(
            [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fno-exceptions",
             "-fno-rtti", "-I", str(FACE_DIR), str(driver), str(FACE_DIR / "deskpet_face.cc"),
             "-o", str(cls.program)],
            capture_output=True, text=True, timeout=60,
        )
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_case(self, name):
        """每个场景都启用 C++ 分配拦截，超时同时限制无界追赶的回归。"""
        result = subprocess.run(
            [str(self.program), name], capture_output=True, text=True, timeout=15,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sleepy_mask_zzz_and_awake_mouths(self):
        self.run_case("mouths")

    def test_seed_determinism_and_animation_changes(self):
        self.run_case("deterministic")

    def test_waking_animation_waits_for_real_readiness(self):
        """醒来持续动态，动画结束不冒充就绪，真实就绪时也不人为等满动画。"""
        self.run_case("waking")

    def test_40ms_refresh_preserves_20ms_physics(self):
        self.run_case("fixed_step")

    def test_uint32_clock_wrap(self):
        self.run_case("wrap")

    def test_spi_frame_jitter_does_not_freeze_blinks_or_gaze(self):
        """以真实低帧率加调度抖动复现静止问题，检查眨眼和扫视均持续发生。"""
        self.run_case("jitter")

    def test_long_pause_discards_catchup(self):
        self.run_case("pause")

    def test_state_reset_and_mouth_survives_masks(self):
        self.run_case("reset")


if __name__ == "__main__":
    unittest.main()
