"""用真实 SDK 命令句柄验证异步房间业务，MQTT 发件箱由会话测试覆盖。"""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class VoiceRoomControlTest(unittest.TestCase):
    def test_asynchronous_results(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            (path/'esp_log.h').write_text('#define ESP_LOGE(...) ((void)0)')
            (path/'check.cc').write_text(r"""
#include "voice_room_control.h"
#include "transport.h"
#include <cassert>
#include <map>
std::map<uint64_t,cubee_result_t> results;
bool desired=false;
void SetCubeeVoiceRoomDesired(bool value){desired=value;}
cubee_device_t* cubee::Device(){return nullptr;}
cubee_status_t cubee_device_complete(cubee_device_t*,uint64_t handle,cubee_result_t result) {
    assert(results.emplace(handle,result).second);
    return CUBEE_SEND_FAILED; // 即使传输失败也不重复执行，补报由协议核心负责。
}
int main(){
    cubee::VoiceRoomControl room;
    assert(room.Request(1,false)==CUBEE_DONE);
    assert(room.Request(2,true)==CUBEE_DEFERRED && desired);
    room.Begin();
    assert(room.Request(3,false)==CUBEE_DEFERRED && !desired);
    assert(results.at(2)==CUBEE_CANCELLED && !results.count(3));
    room.Observe(false);room.Poll(false);assert(!results.count(3));
    room.Finish(false,false);assert(results.at(3)==CUBEE_DONE);
    assert(room.Request(4,true)==CUBEE_DEFERRED);
    assert(room.Request(5,true)==CUBEE_DEFERRED);
    room.Begin();room.Observe(true);
    assert(results.at(4)==CUBEE_DONE && results.at(5)==CUBEE_DONE);
    room.Finish(true,false);
    assert(room.Request(6,true)==CUBEE_DONE);
    assert(room.Request(7,false)==CUBEE_DEFERRED);
    room.Begin();room.Finish(false,false);assert(results.at(7)==CUBEE_DONE);
    assert(room.Request(8,true)==CUBEE_DEFERRED);
    room.Begin();room.Finish(false,true);assert(results.at(8)==CUBEE_INTERNAL_ERROR);
    assert(room.Request(9,true)==CUBEE_DEFERRED);
    room.Poll(false);assert(results.at(9)==CUBEE_CANCELLED);
}
""")
            sdk = ROOT/'third_party/cubee-sdk/components'
            subprocess.run(['g++','-std=c++17','-I',path,'-I',ROOT/'main/cubee',
                            '-I',sdk/'cubee_device/include','-I',sdk/'cubee_session/include',
                            '-I',ROOT/'managed_components/espressif__cjson/cJSON',
                            path/'check.cc',ROOT/'main/cubee/voice_room_control.cc',
                            '-o',path/'check'],check=True)
            subprocess.run([path/'check'],check=True,timeout=10)
