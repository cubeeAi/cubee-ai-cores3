"""验证 WakeNet 和通话交接，使用真实状态转换方法及可观察的采集替身。"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def method(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2]


class WakeLifecycleTest(unittest.TestCase):
    def test_repeat_exit_reconnect_and_failure(self):
        source = (ROOT / 'main/cubee/device_bootstrap.cc').read_text()
        harness = r'''
#include "device_bootstrap.h"
#include <atomic>
#include <initializer_list>
#include <cassert>
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
constexpr int kUserChanged=1;
int changes=0;
struct VoiceControl {
    std::atomic<bool> desired{false};
    std::atomic<CubeeVoiceState> state{CubeeVoiceState::kIdle};
    int events=1;
} control;
VoiceControl& Control(){return control;}
void xEventGroupSetBits(int,int bit){assert(bit==kUserChanged);++changes;}
class AudioService {
public:
    bool active=false, ready=true;
    bool EnableWakeWordDetection(bool enable){active=ready && enable;return ready;}
};
''' + method(source, 'void SetCubeeVoiceRoomDesired(') + '''
CubeeVoiceState GetCubeeVoiceState(){return control.state.load();}
''' + method(source, 'void HandleCubeeWake(') + method(source, 'static void UpdateVoiceState(') + r'''
int main(){
    AudioService audio;
    using State=CubeeVoiceState;
    UpdateVoiceState(audio,State::kIdle); assert(audio.active);
    HandleCubeeWake();HandleCubeeWake();assert(control.desired && changes==1);
    for(auto s:{State::kConnecting, State::kStreaming, State::kSpeaking,
                State::kReconnecting, State::kDisconnecting}){
        UpdateVoiceState(audio,s);HandleCubeeWake();
        assert(!audio.active && control.desired && changes==1);
    }
    SetCubeeVoiceRoomDesired(false);
    HandleCubeeWake();assert(!control.desired);
    for(auto s:{State::kIdle,State::kFailed,State::kReconnecting}){
        UpdateVoiceState(audio,s);assert(audio.active);
        HandleCubeeWake();assert(control.desired);
        SetCubeeVoiceRoomDesired(false);
    }
    audio.ready=false;
    UpdateVoiceState(audio,State::kIdle);
    assert(GetCubeeVoiceState()==State::kWakeUnavailable && !audio.active);
    HandleCubeeWake();assert(!control.desired);
}
'''
        with tempfile.TemporaryDirectory() as folder:
            binary = Path(folder) / 'wake'
            subprocess.run(['g++', '-std=c++20', '-I', str(ROOT / 'main/cubee'), '-x', 'c++',
                            '-', '-o', str(binary)], input=harness, text=True, check=True)
            subprocess.run([binary], timeout=5, check=True)
