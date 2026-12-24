"""编译真实音量应用、主任务交接与开机恢复代码，验证设置完成后才能回执。"""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def method(source, signature):
    """提取真实生产方法，不在测试中重写其业务规则。"""
    start = source.index(signature)
    return source[start:source.index('\n}', start) + 2]


class CubeeSpeakerVolumeTest(unittest.TestCase):
    def compile_run(self, source, *flags):
        """使用主机替身替代驱动及 NVS，真实方法仍由 C++ 编译执行。"""
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            driver, program = path / 'volume.cc', path / 'volume'
            driver.write_text(source)
            result = subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                                     *flags, str(driver), '-o', str(program)],
                                    capture_output=True, text=True, timeout=45)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(program)], capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_standby_apply_persistence_failure_and_driver_rollback(self):
        source = (ROOT / 'main/boards/m5stack/core-s3/cores3_audio_codec.cc').read_text()
        implementation = method(source, 'bool CoreS3AudioCodec::TrySetOutputVolume(')
        self.compile_run(r'''
#include <cassert>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
using nvs_handle_t=unsigned;
constexpr int ESP_OK=0,ESP_ERR_NVS_NOT_FOUND=1,NVS_READWRITE=1;
static std::optional<int> durable,staged;
static std::string fault;
static int hardware_volume=85,hardware_calls=0,commits=0;
static bool hardware_open=false;
static std::mutex* control_mutex=nullptr;
int nvs_open(const char* ns,int,nvs_handle_t* handle) {
    assert(std::string(ns)=="audio");*handle=1;return fault=="open"?2:0;
}
int nvs_get_i32(unsigned,const char* key,int32_t* value) {
    assert(std::string(key)=="output_volume");
    if(fault=="get")return 2;
    if(!durable)return ESP_ERR_NVS_NOT_FOUND;
    *value=*durable;return 0;
}
int nvs_set_i32(unsigned,const char*,int value) {
    if(fault=="set")return 2;
    staged=value;return 0;
}
int nvs_erase_key(unsigned,const char*) { staged.reset();return 0; }
int nvs_commit(unsigned) {
    // 写闪存不允许持有音频启停锁。
    assert(control_mutex->try_lock());control_mutex->unlock();++commits;
    if(fault=="commit")return 2;
    durable=staged;return 0;
}
void nvs_close(unsigned) { staged.reset(); }
int esp_codec_dev_set_out_vol(void*,int volume) {
    assert(hardware_open);++hardware_calls;
    if(fault=="driver")return 2;
    hardware_volume=volume;return 0;
}
struct CoreS3AudioCodec {
    int output_volume_=85;
    bool output_enabled_=false;
    void* output_dev_=this;
    std::mutex output_control_mutex_;
    bool TrySetOutputVolume(int);
};
''' + implementation + r'''
int main() {
    CoreS3AudioCodec codec;control_mutex=&codec.output_control_mutex_;
    assert(codec.TrySetOutputVolume(0));
    assert(codec.output_volume_==0 && durable==0 && hardware_calls==0);
    codec.output_enabled_=hardware_open=true;
    assert(codec.TrySetOutputVolume(85));
    assert(codec.output_volume_==85 && durable==85 && hardware_volume==85);
    const int previous_calls=hardware_calls,previous_commits=commits;
    assert(!codec.TrySetOutputVolume(-1) && !codec.TrySetOutputVolume(101));
    assert(hardware_calls==previous_calls && commits==previous_commits);
    for(const auto* stage:{"open","get","set","commit"}) {
        fault=stage;assert(!codec.TrySetOutputVolume(40));
        assert(codec.output_volume_==85 && durable==85 && hardware_volume==85);
    }
    fault="driver";assert(!codec.TrySetOutputVolume(40));
    assert(codec.output_volume_==85 && durable==85 && hardware_volume==85);
    durable.reset();assert(!codec.TrySetOutputVolume(40));
    assert(!durable && codec.output_volume_==85);
    fault.clear();assert(codec.TrySetOutputVolume(100));
    assert(durable==100 && hardware_volume==100);
}
''')

    def test_mute_boot_restore(self):
        source = (ROOT / 'main/audio/audio_codec.cc').read_text()
        implementation = method(source, 'void AudioCodec::RestoreVolume(')
        self.compile_run(r'''
#include <cassert>
#include <cstdint>
#include <optional>
#define ESP_LOGW(...) ((void)0)
using nvs_handle_t=unsigned;
constexpr int ESP_OK=0,ESP_ERR_NVS_NOT_FOUND=1,NVS_READONLY=2;
static std::optional<int> stored;
int nvs_open(const char*,int access,nvs_handle_t* handle){
    assert(access==NVS_READONLY);*handle=1;return ESP_OK;
}
int nvs_get_i32(nvs_handle_t,const char*,int32_t* value){
    if(!stored)return ESP_ERR_NVS_NOT_FOUND;
    *value=*stored;return ESP_OK;
}
void nvs_close(nvs_handle_t handle){assert(handle==1);}
struct AudioCodec { int output_volume_=85;void RestoreVolume(); };
''' + implementation + r'''
int main() {
    AudioCodec initial;initial.RestoreVolume();assert(initial.output_volume_==85);
    stored=0;AudioCodec mute;mute.RestoreVolume();assert(mute.output_volume_==0);
    stored=100;AudioCodec maximum;maximum.RestoreVolume();assert(maximum.output_volume_==100);
    stored=-1;AudioCodec invalid;invalid.RestoreVolume();assert(invalid.output_volume_==10);
}
''')

    def test_main_task_handoff_does_not_repeat_or_capture_destroyed_owner(self):
        source = (ROOT / 'main/cubee/device_bootstrap.cc').read_text()
        start = source.index('    void ConfigureSpeakerVolumeControl() {')
        end = source.index('\n    }\n', start) + len('\n    }\n')
        configure = source[start:end]
        snapshot = method(source, 'void SetCubeeSpeakerVolumeActual(')
        getter = source[source.index('int GetCubeeSpeakerVolumeActual()'):
                        source.index('\n', source.index('int GetCubeeSpeakerVolumeActual()'))]
        self.compile_run(r'''
#include <atomic>
#include <cassert>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
constexpr unsigned kCommand=128;
struct State { std::atomic<int> speaker_volume{-1};int events=1; } control;
State& Control() { return control; }
static int notifications=0;
void xEventGroupSetBits(int,unsigned bits) { assert(bits==kCommand);++notifications; }
void SetCubeeSpeakerVolumeActual(int);
int GetCubeeSpeakerVolumeActual();
struct Codec {
    int volume=85,writes=0;bool fail=false;
    int output_volume() { return volume; }
    bool TrySetOutputVolume(int target) { ++writes;if(fail)return false;volume=target;return true; }
} codec;
struct Board { Codec* GetAudioCodec() { return &codec; } };
Board& GetBoard() {static Board board;return board;}
#include <mutex>
std::mutex volume_mutex;
std::function<void()> volume_task;
''' + method(source, 'void ScheduleVolume(') + method(source, 'void ProcessVolumeCommand(') + r'''
struct Trace {
    std::function<int()> read;
    std::function<std::optional<int>(int)> apply;
    void SetSpeakerVolumeHandlers(std::function<int()> reader,
                                  std::function<std::optional<int>(int)> writer) {
        read=std::move(reader);apply=std::move(writer);
    }
};
struct Telemetry { int volume=-1;void SetSpeakerVolume(int value) { volume=value; } };
struct DeviceBootstrap { Trace trace_;Telemetry telemetry_;
''' + configure + '};\n' + snapshot + '\n' + getter + r'''
int main() {
    SetCubeeSpeakerVolumeActual(85);const int notices=notifications;
    SetCubeeSpeakerVolumeActual(85);assert(notifications==notices);
    DeviceBootstrap owner;owner.ConfigureSpeakerVolumeControl();
    assert(owner.telemetry_.volume==85 && owner.trace_.read()==85);
    assert(!owner.trace_.apply(0) && !owner.trace_.apply(0));
    assert(codec.writes==0 && volume_task);
    ProcessVolumeCommand();const auto mute=owner.trace_.apply(0);
    assert(mute && *mute==0 && codec.writes==1 && owner.trace_.read()==0);
    codec.fail=true;assert(!owner.trace_.apply(40));ProcessVolumeCommand();
    assert(owner.trace_.apply(40)==-2 && owner.trace_.read()==0);
    codec.fail=false;
    { DeviceBootstrap temporary;temporary.ConfigureSpeakerVolumeControl();
      assert(!temporary.trace_.apply(100)); }
    ProcessVolumeCommand();assert(codec.volume==100 && GetCubeeSpeakerVolumeActual()==100);
}
''')
