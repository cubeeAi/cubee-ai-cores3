"""编译生产 AEC 上行与输出取消片段，传输和硬件替身不代表声学验收。"""

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class CubeeFullDuplexTest(unittest.TestCase):
    """覆盖同一采集与播放资源中的全双工和取消边界。"""

    def test_interrupted_output_flushes_both_queues_and_preserves_uplink(self):
        """实际 Poll 分支只取消下行，下一输出意图恢复播放，失败不能误开旧队列。"""
        source = (ROOT / 'main/cubee/livekit_uplink.cc').read_text()
        start = source.index('        if (result.output_started) {', source.index('void LivekitUplink::Poll()'))
        end = source.index('        if (result.ack.empty())', start)
        body = source[start:end]
        helper_start = source.index('    bool StopDownlink() {')
        helper_end = source.index('\n    // 统计在会话后台', helper_start)
        helper = source[helper_start:helper_end]
        code = r"""
#include <atomic>
#include <cassert>
#include <string>
#define ESP_LOGE(...) ((void)0)
struct Result { bool output_interrupted=false,output_started=false; std::string output_id="new"; bool output_ended=false; };
struct Packet { std::string sender="agent:test"; };
static std::string operations;
static bool flush_ok=true,open_ok=true;
struct Audio {
    int queued=2, stops=0, starts=0;
    bool ok=true;
    bool StopPcmPlayback() { operations+='S'; ++stops; queued=0; return ok; }
    bool StartPcmPlayback(bool) { operations+='R'; ++starts; return ok; }
};
static int flushed;
int av_render_close_audio_input(void*) { operations+='C'; return 0; }
int av_render_flush_audio_timeout(void*,int budget) {
    assert(budget==1000); operations+='F'; ++flushed; return flush_ok ? 0 : -1;
}
int av_render_open_audio_input(void*) { operations+='O'; return open_ok ? 0 : -1; }
struct Link {
    Audio audio;
    struct Source { Audio& audio; bool active=true,trace_enabled=false; } source{audio};
    struct Sink { std::atomic<bool> active{true},failed{false}; } sink;
    void* renderer=this;
    int observed=0;
    struct Pending { std::string request, output; } interrupt;
    std::string latest_output, latest_sender;
    bool output_generating=false;
    void ObserveOutput(const Result& result,Packet) {
        if(result.output_started && !sink.failed) { assert(audio.starts==1); ++observed; }
    }
""" + helper + r"""
    void Apply(const Result& result) { auto& self=*this; const Packet packet{};
""" + body + r"""
    }
};
int main() {
    Link link;
    link.Apply({true,false});
    assert(!link.sink.active && link.audio.queued==0 && link.audio.stops==1 && flushed==1);
    assert(link.source.active && !link.sink.failed);
    assert(operations=="CSF");
    link.Apply({false,true});
    assert(link.sink.active && link.audio.starts==1 && link.source.active && link.observed==1);
    assert(operations=="CSFRO");
    link.interrupt={"old-request","old"};
    link.Apply({false,true,"newer"});
    assert(link.interrupt.request.empty() && link.latest_output=="newer" && link.output_generating);
    link.Apply({false,false,"newer",true});
    assert(!link.output_generating);
    Link failed;
    failed.audio.ok=false;
    failed.Apply({true,false});
    failed.Apply({false,true});
    assert(failed.sink.failed && !failed.sink.active && failed.audio.starts==0);
    Link timed;
    flush_ok=false; timed.Apply({true,false}); timed.Apply({false,true});
    assert(timed.sink.failed && !timed.sink.active && timed.audio.starts==0 && timed.source.active);
    flush_ok=true;
    Link reopen;
    reopen.Apply({true,false}); open_ok=false; reopen.Apply({false,true});
    assert(reopen.sink.failed && !reopen.sink.active && reopen.audio.stops==2 && reopen.source.active);
}
"""
        with tempfile.TemporaryDirectory() as directory:
            driver, program = Path(directory) / 'cancel.cc', Path(directory) / 'cancel'
            driver.write_text(code)
            subprocess.run(['g++', '-std=c++23', '-Wall', '-Wextra', '-Werror', str(driver),
                            '-o', str(program)], check=True, capture_output=True, text=True)
            subprocess.run([str(program)], check=True, timeout=3)


    def test_disable_waits_for_callback_without_holding_input_lock(self):
        """编译真实开关方法，防止旧输出跨会话及输出锁/输入锁形成锁环。"""
        source = (ROOT / 'main/audio/engines/afe_audio_engine.cc').read_text()
        start = source.index('void AfeAudioEngine::EnableVoiceProcessing(')
        end = source.index('\n}\n', start) + 3
        code = r"""
#include <atomic>
#include <cassert>
#include <chrono>
#include <future>
#include <mutex>
using namespace std::chrono_literals;
static unsigned bits=1;
unsigned xEventGroupSetBits(int,unsigned mask) { return bits|=mask; }
unsigned xEventGroupClearBits(int,unsigned mask) { return bits&=~mask; }
struct AfeAudioEngine {
    static constexpr unsigned kVoiceProcessingEnabled=1;
    int event_group_=0;
    bool is_speaking_=true;
    std::atomic<unsigned> control_generation_{0};
    std::mutex voice_output_mutex_,input_buffer_mutex_;
    std::promise<void> update_started;
    void UpdateActiveState() {
        update_started.set_value();
        std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    }
    void EnableVoiceProcessing(bool);
};
""" + source[start:end] + r"""
int main() {
    AfeAudioEngine engine;
    auto update=engine.update_started.get_future();
    std::unique_lock output(engine.voice_output_mutex_);
    std::unique_lock input(engine.input_buffer_mutex_);
    auto disabled=std::async(std::launch::async,[&] { engine.EnableVoiceProcessing(false); });
    assert(update.wait_for(40ms)==std::future_status::timeout);
    assert(engine.is_speaking_);
    output.unlock();
    assert(update.wait_for(1s)==std::future_status::ready);
    assert(engine.voice_output_mutex_.try_lock());
    engine.voice_output_mutex_.unlock();
    input.unlock();
    assert(disabled.wait_for(1s)==std::future_status::ready);
    disabled.get();
    assert(!engine.is_speaking_ && bits==0 && engine.control_generation_==1);
}
"""
        with tempfile.TemporaryDirectory() as directory:
            driver, program = Path(directory) / 'barrier.cc', Path(directory) / 'barrier'
            driver.write_text(code)
            subprocess.run(['g++', '-std=c++23', '-Wall', '-Wextra', '-Werror', '-pthread',
                            str(driver), '-o', str(program)],
                           check=True, capture_output=True, text=True)
            subprocess.run([str(program)], check=True, timeout=3)


if __name__ == '__main__':
    unittest.main()
