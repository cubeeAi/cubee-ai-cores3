"""编译生产 PCM 采集方法，用硬件替身验证诊断关闭时仍持续交付 AFE 处理后的音频。"""
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class CubeePcmTraceTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        source = (ROOT / 'main/audio/audio_service.cc').read_text()
        start = source.index('void AudioService::RunPcmUplink() {')
        end = source.index('\nvoid AudioService::AudioOutputTask()', start)
        driver = path / 'pcm.cc'
        driver.write_text(r'''
#include <algorithm>
#include <cassert>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>
#include "cubee/audio_runtime_trace.h"
// 诊断代理单独编译验证，此夹具只替换计时外设，保留实际采集和入队方法。
namespace cubee {
AudioWorkScope::AudioWorkScope(AudioWorkStage stage) : stage_(stage), started_us_(0) {}
AudioWorkScope::~AudioWorkScope() = default;
}
using EventBits_t=unsigned;
constexpr unsigned AS_EVENT_AUDIO_TESTING_RUNNING=1, AS_EVENT_WAKE_WORD_RUNNING=2,
 AS_EVENT_AUDIO_PROCESSOR_RUNNING=4, AS_EVENT_PCM_VALIDATION_RUNNING=8,
 AS_EVENT_PCM_UPLINK_RUNNING=16, AS_EVENT_PCM_UPLINK_STOPPED=32;
constexpr int pdTRUE=1;
static int frames, timer_reads, queue_reads, windows, errors;
static bool change_setting, received_processed=true;
static unsigned event_bits=AS_EVENT_PCM_UPLINK_RUNNING;
int64_t esp_timer_get_time() { ++timer_reads; return frames*20000; }
unsigned xEventGroupGetBits(int) { return event_bits; }
void xEventGroupClearBits(int,unsigned mask) { event_bits &= ~mask; }
void xEventGroupSetBits(int,unsigned mask) { event_bits |= mask; }
unsigned uxQueueMessagesWaiting(int) { ++queue_reads; return 0; }
template<class... Args> void log_info(const char* format, Args... args) {
    char buffer[512];
    if constexpr(sizeof...(args)==0) snprintf(buffer,sizeof(buffer),"%s",format);
    else snprintf(buffer,sizeof(buffer),format,args...);
    if(strstr(buffer,"UPLINK_PCM_WINDOW")) ++windows;
}
#define ESP_LOGI(tag,...) log_info(__VA_ARGS__)
#define ESP_LOGE(tag,...) (++errors)
#define TAG "AudioService"
struct Codec {
    size_t input_channels() { return 2; }
    bool input_enabled() { return true; }
    void EnableInput(bool) {}
};
static int feeds, disabled;
struct Engine { void Feed(std::vector<int16_t>&&); void EnableVoiceProcessing(bool enabled) { assert(!enabled); ++disabled; } };
struct AudioService {
    struct PcmUplinkFrame { int16_t samples[320]; };
    std::atomic<bool> pcm_uplink_enabled_{true};
    std::atomic<bool> pcm_uplink_trace_enabled_{false};
    Engine audio_engine_;
    std::atomic<uint32_t> pcm_uplink_dropped_{0};
    void QueuePcmUplink(const std::vector<int16_t>&);
    bool pcm_uplink_full_duplex_=true,playback_busy=false;
    bool IsPcmPlaybackActive() { return playback_busy; }
    Codec codec;
    Codec* codec_=&codec;
    int event_group_=1,pcm_uplink_queue_=1;
    bool ReadAudioData(std::vector<int16_t>& data,int rate,int size) {
        if(rate!=16000 || size!=320) return false;
        data.assign(640,4321); for(size_t i=0;i<640;i+=2) data[i]=1234;
        if(change_setting) pcm_uplink_trace_enabled_.store(!pcm_uplink_trace_enabled_.load());
        return true;
    }
    void RunPcmUplink();
};
static AudioService* service;
void Engine::Feed(std::vector<int16_t>&& data) {
    assert(data.size()==640 && data[0]==1234 && data[1]==4321);
    if(++feeds%3==0) service->QueuePcmUplink(std::vector<int16_t>(960,777));
}

int xQueueSend(int,const AudioService::PcmUplinkFrame* frame,int wait) {
    received_processed=received_processed && wait==0;
    for(int sample:frame->samples) received_processed=received_processed && sample==(service->pcm_uplink_full_duplex_?777:(service->playback_busy?0:1234));
    if(++frames==100) service->pcm_uplink_enabled_.store(false);
    return pdTRUE;
}
''' + source[start:end] + r'''
int main(int argc,char** argv) {
    if(argc<3) return 2;
    AudioService audio;
    service=&audio;
    audio.pcm_uplink_trace_enabled_.store(argv[1][0]=='1');
    change_setting=argv[2][0]=='1';
    if(argc>3) audio.pcm_uplink_full_duplex_=false;
    if(argc>4) audio.playback_busy=true;
    audio.RunPcmUplink(); assert(audio.pcm_uplink_full_duplex_ ? (feeds==102 && disabled==1) : (feeds==0 && disabled==0));
    std::cout<<"{\"frames\":"<<frames<<",\"timerReads\":"<<timer_reads
             <<",\"queueReads\":"<<queue_reads<<",\"windows\":"<<windows
             <<",\"errors\":"<<errors<<",\"processed\":"<<received_processed
             <<",\"stopped\":"<<((event_bits & AS_EVENT_PCM_UPLINK_STOPPED)!=0)<<"}";
}
''')
        cls.program = path / 'pcm'
        build = subprocess.run(['g++', '-std=c++23', '-Wall', '-Wextra', '-Werror',
                                '-I', str(ROOT/'main'), str(driver), '-o', str(cls.program)],
                               capture_output=True, text=True)
        if build.returncode:
            raise AssertionError(build.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_diagnostics_off_keeps_audio_and_skips_diagnostic_clock_and_queue_reads(self):
        for change in (0, 1):
            with self.subTest(change=change):
                run = subprocess.run([str(self.program), '0', str(change)], check=True,
                                     capture_output=True, text=True)
                result = json.loads(run.stdout)
                self.assertEqual(result, dict(frames=100, timerReads=0, queueReads=0,
                                               windows=0, errors=0, processed=1, stopped=1))

    def test_diagnostics_on_finishes_processed_capture_choice(self):
        for change in (0, 1):
            with self.subTest(change=change):
                run = subprocess.run([str(self.program), '1', str(change)], check=True,
                                     capture_output=True, text=True)
                result = json.loads(run.stdout)
                self.assertEqual(result, dict(frames=100, timerReads=3, queueReads=2,
                                               windows=2, errors=0, processed=1, stopped=1))


    def test_explicit_half_duplex_uses_mic_and_local_playback_gate(self):
        """明确半双工不调用 AFE，播放期间只送静音，关闭诊断不改变零等待入队。"""
        for busy in (False, True):
            args=[str(self.program), '0', '0', 'half'] + (['playing'] if busy else [])
            result=subprocess.run(args,check=True,capture_output=True,text=True)
            self.assertEqual(json.loads(result.stdout),dict(frames=100,timerReads=0,queueReads=0,
                windows=0,errors=0,processed=1,stopped=1))

if __name__ == '__main__':
    unittest.main()
