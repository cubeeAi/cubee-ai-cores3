"""编译固件生产方法，验证连接、空队列等待与本地二十分钟空闲边界。"""

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def run_driver(code):
    """用硬件和时钟替身运行生产方法，不等待真实二十分钟。"""
    with tempfile.TemporaryDirectory() as directory:
        source, program = Path(directory) / "driver.cc", Path(directory) / "driver"
        source.write_text(code)
        subprocess.run(
            [
                "g++",
                "-std=c++23",
                "-Wall",
                "-Wextra",
                "-Werror",
                str(source),
                "-o",
                str(program),
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        subprocess.run([str(program)], check=True, timeout=3)


class RoomFlowTest(unittest.TestCase):
    """直接覆盖已有资源所有者的方法，保持真实停止和重入行为。"""

    def test_pcm_waits_through_silence_and_long_gaps_until_data_or_stop(self):
        """首帧与运行中空队列都可超过一秒，停止或输入结束才返回失败。"""
        source = (ROOT / "main/audio/audio_service.cc").read_text()
        begin = source.index("bool AudioService::ReadPcmUplink(")
        end = source.index("\n// 只接受原扬声器格式", begin)
        run_driver(
            r"""
#include <atomic>
#include <cassert>
#include <cstdint>
#include <algorithm>
constexpr int pdTRUE=1;
int pdMS_TO_TICKS(int ms) { return ms; }
static int calls,deliver_after,stop_after,now_ms;
static std::atomic<bool>* enabled;
struct Frame { int16_t samples[320]; };
int xQueueReceive(int,Frame* frame,int wait) {
    assert(wait==100); now_ms+=wait; ++calls;
    if(calls==stop_after) *enabled=false;
    if(calls==deliver_after) { std::fill_n(frame->samples,320,0); return pdTRUE; }
    return 0;
}
int64_t esp_timer_get_time() { return now_ms*1000LL; }
struct AudioService {
    using PcmUplinkFrame=Frame;
    int pcm_uplink_queue_=1;
    std::atomic<bool> pcm_uplink_enabled_{true},voice_detected_{false};
    std::atomic<int64_t> pcm_last_speech_us_{0};
    bool ReadPcmUplink(PcmUplinkFrame&);
    int64_t PcmSpeechActivityUs() const;
};
"""
            + source[begin:end]
            + r"""
int main() {
    AudioService service; enabled=&service.pcm_uplink_enabled_;
    Frame frame{};
    for(int attempt=0;attempt<2;++attempt) {
        calls=now_ms=0; deliver_after=26; stop_after=-1;
        assert(service.ReadPcmUplink(frame) && now_ms==2600);
        for(int sample:frame.samples) assert(sample==0);
    }
    calls=now_ms=0; deliver_after=-1; stop_after=1;
    assert(!service.ReadPcmUplink(frame) && now_ms==100);
    service.pcm_uplink_enabled_=true;
    calls=0; service.pcm_uplink_queue_=0;

    assert(!service.ReadPcmUplink(frame));
    service.pcm_last_speech_us_=123; service.voice_detected_=false;
    assert(service.PcmSpeechActivityUs()==123);
    service.voice_detected_=true; now_ms=3000;
    assert(service.PcmSpeechActivityUs()==3000000);
}
"""
        )

    def test_connected_room_does_not_wait_for_microphone_pcm(self):
        """连接成功直接完成入房，真实连接失败或超时仍停止资源。"""
        source = (ROOT / "main/cubee/livekit_uplink.cc").read_text()
        begin = source.index("    const int64_t deadline = esp_timer_get_time() + 30000000;")
        end = source.index("\n}\n\n// 先关采集", begin)
        run_driver(
            r"""
#include <atomic>
#include <cassert>
#include <cstdint>
static int64_t now_us;
int64_t esp_timer_get_time() { return now_us; }
int pdMS_TO_TICKS(int n) { return n; }
void vTaskDelay(int ms) { now_us+=ms*1000LL; }
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
constexpr int LIVEKIT_CONNECTION_STATE_CONNECTED=1,LIVEKIT_CONNECTION_STATE_FAILED=2;
struct Link {
    std::atomic<int> state{LIVEKIT_CONNECTION_STATE_CONNECTED};
    struct { std::atomic<bool> failed{false}; } source,sink;
    bool end_requested=false,desired=true; int stops=0;
    bool should_connect() { return desired; }
    void Stop() { ++stops; }
    bool Start() { auto& self=*this;
"""
            + source[begin:end]
            + r"""
    }
};
int main() {
    Link connected; assert(connected.Start() && now_us==0 && connected.stops==0);
    Link failed; failed.state=LIVEKIT_CONNECTION_STATE_FAILED;
    assert(!failed.Start() && failed.stops==1);
    Link timed; timed.state=0; now_us=0;
    assert(!timed.Start() && now_us==30000000 && timed.stops==1);
}
"""
        )

    def test_idle_exit_is_local_nonblocking_and_resets_after_dialogue(self):
        """二十分钟前不退出，对话延长期限，静音到期只发一次正常退房意图。"""
        source = (ROOT / "main/cubee/device_bootstrap.cc").read_text()
        begin = source.index("    void CheckRoomIdle() {")
        end = source.index("\n    // 属性命令和遥测", begin)
        constant = next(
            line for line in source.splitlines() if "constexpr int64_t kRoomIdleTimeoutUs" in line
        )
        run_driver(
            r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
enum class CubeeVoiceState { kConnecting,kStreaming,kSpeaking,kIdle };
static int64_t now_us;
static int requests;
int64_t esp_timer_get_time() { return now_us; }
constexpr int kUserChanged=64;
void xEventGroupSetBits(int,int bits) { assert(bits==kUserChanged); ++requests; }
#define ESP_LOGI(...) ((void)0)
struct ControlState { std::atomic<bool> desired{true}; std::atomic<CubeeVoiceState> state{CubeeVoiceState::kStreaming}; } control;
ControlState& Control() { return control; }
struct Media { bool joined=true; int64_t activity=0; bool IsJoined() { return joined; } int64_t LastDialogueActivityUs() { return activity; } };
"""
            + constant
            + r"""
struct Device {
    Media media; Media* media_=&media;
    int events_=1; int64_t last_dialogue_us_=0; bool room_idle_expired_=false;
"""
            + source[begin:end]
            + r"""
};
int main() {
    Device idle;
    now_us=1200000000LL-1; idle.CheckRoomIdle(); assert(control.desired && requests==0);
    now_us=1200000000LL; idle.CheckRoomIdle(); assert(!control.desired && idle.room_idle_expired_ && requests==1);
    idle.CheckRoomIdle(); assert(requests==1);
    control.desired=true; Device active;
    now_us=1100000000; active.media.activity=now_us; active.CheckRoomIdle();
    now_us=2299999999LL; active.CheckRoomIdle(); assert(control.desired);
    now_us=2300000000LL; active.CheckRoomIdle(); assert(!control.desired && requests==2);
    control.desired=true; control.state=CubeeVoiceState::kConnecting;
    Device connecting; now_us=5000000000LL; connecting.CheckRoomIdle(); assert(control.desired);
    control.state=CubeeVoiceState::kStreaming; connecting.media.joined=false;
    connecting.CheckRoomIdle(); assert(control.desired);
}
"""
        )


if __name__ == "__main__":
    unittest.main()
