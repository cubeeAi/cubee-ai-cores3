"""编译生产 PCM 入队和停止方法，覆盖背压与跨会话取消；不模拟物理播放通过。"""
import subprocess
import re
import tempfile
import unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]


class PcmPlaybackTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp=tempfile.TemporaryDirectory()
        path=Path(cls.temp.name)
        (path/'esp_system.h').write_text('#pragma once'+chr(10)+'#include <cstdlib>'+chr(10)+'[[noreturn]] inline void esp_system_abort(const char*) { std::abort(); }'+chr(10))
        source=(ROOT/'main/audio/audio_service.cc').read_text()
        start=re.search(r'bool\s+AudioService::StartPcmPlayback\(', source).start()
        end=re.search(r'void\s+AudioService::RunPcmUplink\(', source).start()
        (path/'driver.cc').write_text(r"""
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>
#include "fixed_queue.h"
#include "pcm_playback_metrics.h"
static int64_t now_us=0;
int64_t esp_timer_get_time() { return now_us; }
constexpr int kAudioTaskTypeDecodeToPlaybackQueue=1;
struct AudioTask {
    int type; std::vector<int16_t> pcm; bool pcm_audible=false;
    uint32_t pcm_observation_token=0;
    int64_t pcm_ready_us=0;
};
struct Codec {
    int rate=24000,channels=1;
    int output_sample_rate() { return rate; }
    int output_channels() { return channels; }
};
struct AudioService {
    Codec codec;
    Codec* codec_=&codec;

    std::mutex audio_queue_mutex_;
    std::condition_variable audio_queue_cv_;
    FixedQueue<AudioTask,2> audio_playback_queue_;
    bool output_in_flight_=false,pcm_playback_enabled_=false,playback_drained_notified_=true;
    uint32_t playback_generation_=0,pcm_playback_samples_=0,pcm_audible_blocks_=0;
    int64_t pcm_playback_until_us_=0;
    PcmPlaybackMetrics pcm_playback_metrics_;
    bool IsPlaybackDrainedLocked() const { return audio_playback_queue_.empty() && !output_in_flight_; }
    bool StartPcmPlayback(bool trace_enabled=false);
    bool PushPcmPlayback(const int16_t*,size_t,int64_t ready_us=0);
    bool StopPcmPlayback();
    bool IsPcmPlaybackActive();
    uint32_t BeginPcmPlaybackObservation(int64_t);
    void EndPcmPlaybackObservation(uint32_t);
    bool TakePcmPlaybackMetric(PcmPlaybackMetric&);
};
"""+source[start:end]+r"""
int main(int argc,char** argv) {
    assert(argc==2);
    const std::string mode=argv[1];
    AudioService audio;
    int16_t pcm[2881];
    std::fill_n(pcm,2881,1234);
    if(mode=="format") {
        audio.codec.rate=16000; assert(!audio.StartPcmPlayback());
        audio.codec.rate=24000; audio.codec.channels=2; assert(!audio.StartPcmPlayback());
        audio.codec.channels=1; audio.codec_=nullptr; assert(!audio.StartPcmPlayback());
        audio.codec_=&audio.codec; assert(audio.StartPcmPlayback());
        assert(!audio.PushPcmPlayback(nullptr,1));
        assert(!audio.PushPcmPlayback(pcm,0));
        assert(!audio.PushPcmPlayback(pcm,2881));
    } else if(mode=="tail") {
        assert(audio.StartPcmPlayback());
        assert(!audio.IsPcmPlaybackActive());
        assert(audio.PushPcmPlayback(pcm,480));
        assert(audio.IsPcmPlaybackActive());
        assert(!audio.StartPcmPlayback());
        assert(audio.audio_playback_queue_.front().pcm.size()==480);
        assert(audio.audio_playback_queue_.front().pcm[479]==1234);
        audio.audio_playback_queue_.clear();
        audio.pcm_audible_blocks_=0;
        now_us=199999; assert(audio.IsPcmPlaybackActive());
        now_us=200001; assert(!audio.IsPcmPlaybackActive());
    } else if(mode=="silence") {
        assert(audio.StartPcmPlayback());
        std::fill_n(pcm,480,1);
        assert(audio.PushPcmPlayback(pcm,480));
        assert(!audio.IsPcmPlaybackActive());
        assert(!audio.audio_playback_queue_.front().pcm_audible);
        audio.audio_playback_queue_.clear();
        std::fill_n(pcm,480,1000);
        assert(audio.PushPcmPlayback(pcm,480));
        assert(audio.IsPcmPlaybackActive());
        assert(audio.audio_playback_queue_.front().pcm_audible);
    } else if(mode=="cancel") {
        assert(audio.StartPcmPlayback());
        auto producer=std::async(std::launch::async,[&] { return audio.PushPcmPlayback(pcm,2880); });
        {
            std::unique_lock lock(audio.audio_queue_mutex_);
            assert(audio.audio_queue_cv_.wait_for(lock,std::chrono::seconds(1),[&] {
                return audio.audio_playback_queue_.full();
            }));
        }
        assert(audio.StopPcmPlayback());
        assert(audio.StartPcmPlayback());
        assert(!producer.get());
        assert(audio.audio_playback_queue_.empty());
        assert(!audio.IsPcmPlaybackActive());
        assert(audio.PushPcmPlayback(pcm,480));
        assert(audio.audio_playback_queue_.size()==1);
    } else if(mode=="backpressure") {
        assert(audio.StartPcmPlayback());
        auto producer=std::async(std::launch::async,[&] { return audio.PushPcmPlayback(pcm,2880); });
        {
            std::unique_lock lock(audio.audio_queue_mutex_);
            assert(audio.audio_queue_cv_.wait_for(lock,std::chrono::seconds(1),[&] {
                return audio.audio_playback_queue_.full();
            }));
        }
        // 播放启动慢于旧 100 ms 预算时，解码线程等待且队列保持有界。
        assert(producer.wait_for(std::chrono::milliseconds(150))==std::future_status::timeout);
        size_t received=0;
        while(received<2880) {
            std::unique_lock lock(audio.audio_queue_mutex_);
            assert(audio.audio_queue_cv_.wait_for(lock,std::chrono::seconds(1),[&] {
                return !audio.audio_playback_queue_.empty();
            }));
            received+=audio.audio_playback_queue_.front().pcm.size();
            audio.audio_playback_queue_.pop_front();
            audio.audio_queue_cv_.notify_all();
        }
        assert(producer.get());
        assert(audio.audio_playback_queue_.empty());
        assert(audio.StopPcmPlayback());
        assert(!audio.PushPcmPlayback(pcm,480));
        assert(audio.audio_playback_queue_.empty());
    } else if(mode=="inflight") {
        assert(audio.StartPcmPlayback());
        audio.output_in_flight_=true;
        auto output=std::async(std::launch::async,[&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            std::lock_guard lock(audio.audio_queue_mutex_);
            audio.output_in_flight_=false;
            audio.audio_queue_cv_.notify_all();
        });
        assert(audio.StopPcmPlayback());
        output.get();
        assert(audio.StartPcmPlayback());
    } else return 2;
    std::cout << "ok";
}
""",encoding='utf-8')
        cls.binary=path/'playback'
        result=subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror','-pthread',
                               '-I',str(path),'-I',str(ROOT/'main/audio'),str(path/'driver.cc'),'-o',str(cls.binary)],
                              text=True,capture_output=True)
        if result.returncode: raise AssertionError(result.stderr)

    @classmethod
    def tearDownClass(cls): cls.temp.cleanup()

    def test_production_playback_boundaries(self):
        for mode in ('format','tail','silence','cancel','backpressure','inflight'):
            with self.subTest(mode=mode):
                result=subprocess.run([str(self.binary),mode],capture_output=True,text=True,timeout=3)
                self.assertEqual(result.returncode,0,result.stderr)
                self.assertEqual(result.stdout,'ok')

if __name__=='__main__': unittest.main()
