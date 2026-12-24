"""验证 OTA 专项交接、升级互斥与 SDK 会话票据转交。"""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SDK = ROOT / 'third_party/cubee-sdk/components'


class MaintenanceTest(unittest.TestCase):
    def test_session_tickets_exclusion_and_routing(self):
        json = ROOT / 'managed_components/espressif__cjson/cJSON'
        if not (json / 'cJSON.c').exists():
            self.skipTest('请先构建以下载 cJSON')
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            headers = {
                'esp_log.h': '#define ESP_LOGW(...) ((void)0)\n#define ESP_ERROR_CHECK(x) ((void)(x))',
                'esp_ota_ops.h': '''enum {ESP_OK,ESP_OTA_IMG_PENDING_VERIFY};
using esp_ota_img_states_t=int;
int esp_ota_get_running_partition();
int esp_ota_get_state_partition(int,int*);
int esp_ota_mark_app_invalid_rollback_and_reboot();''',
                'psa/crypto.h': 'enum {PSA_SUCCESS}; int psa_crypto_init();',
                'audio_service.h': 'class AudioService {public: bool SelfTest();};',
                'cubee_identity.h': '''struct cubee_identity_t {char device_id[129],secret[257],mqtt_host[254]; uint16_t mqtt_port;};
int cubee_identity_load(const char*,cubee_identity_t*);
void cubee_identity_clear(cubee_identity_t*);''',
            }
            for name, text in headers.items():
                (path/name).parent.mkdir(exist_ok=True)
                (path/name).write_text(text)
            (path/'check.cc').write_text(r'''
#include <cassert>
#include <cstring>
#include "maintenance.cc"
#include "cubee_log.h"
int loads=0;
int cubee_identity_load(const char*,cubee_identity_t* id) {
    ++loads;
    if (loads==1) return -1;
    strcpy(id->device_id,"test");
    strcpy(id->secret,"fixture");
    return ESP_OK;
}
void cubee_identity_clear(cubee_identity_t* id) { *id={}; }
bool idle=true, pending=false, accept=true;
uint64_t epoch=0x100000001ULL, ack=0;
std::string submitted_wire, rejection;
bool CubeeCanUpdate(){ return idle; }
bool cubee_ota_busy(){ return false; }
bool cubee_device_pending(cubee_device_t*){ return pending; }
cubee_device_t* cubee::Device(){ return nullptr; }
uint64_t cubee::Session(){return epoch;}
void cubee_ota_puback(uint64_t gen,uint32_t ticket) {
    assert(gen==epoch); ack=ticket;
}
bool cubee_ota_submit(const char* wire,size_t size) {
    if (!accept) return false;
    submitted_wire.assign(wire,size); return true;
}
cubee_status_t cubee::Send(uint64_t gen,cubee_channel_t kind,const char* json,int qos,uint64_t t) {
    if (gen!=epoch) return CUBEE_STALE;
    assert(qos==1);
    if (t) {
        assert(kind==CUBEE_CHANNEL_EVENT && t==23);
        maintenance::Published(nullptr,gen,t);
    } else {
        assert(kind==CUBEE_CHANNEL_ACK);
        rejection=json;
    }
    return CUBEE_OK;
}
int main() {
    using namespace cubee::maintenance;
    cubee_session_config_t cfg{};
    assert(!ConfigureSession(cfg) && !cfg.secret);
    assert(ConfigureSession(cfg) && ConfigureSession(cfg) && loads==2);
    assert(!strcmp(cfg.device_id,"test") && !strcmp(cfg.host,"mqtt.cubee.chat") && cfg.port==8883);
    ready=true;
    assert(!Publish(nullptr,epoch-1,CUBEE_OTA_EVENT,"{}",23) && !ack);
    assert(Publish(nullptr,epoch,CUBEE_OTA_EVENT,"{}",23) && ack==23);
    idle=false; assert(!Acquire(nullptr)); idle=true;
    pending=true; assert(!Acquire(nullptr)); pending=false;
    {Activity guard;assert(guard && !Acquire(nullptr));}
    assert(Acquire(nullptr));
    {Activity guard;assert(!guard);}
    users.store(0);
    const std::string ota=R"({"reqId":"o1","type":"ota.switch","payload":{"taskId":987654321098765432,"data":")"
        +std::string(3000,'t')+R"("}})";
    cubee_message_t message{};
    message.req_id="o1";message.wire=ota.c_str();message.size=ota.size();
    assert(OnOta(nullptr,&message) && submitted_wire==ota);
    accept=false;
    assert(OnOta(nullptr,&message) && rejection.find("BUSY")!=std::string::npos);
    ready=false;
    assert(OnOta(nullptr,&message) && rejection.find("SAFETY_LIMIT")!=std::string::npos);
}
''')
            includes = ['-I'+str(d) for d in (path, ROOT/'main/cubee', json, SDK/'cubee_log/include',
                                              SDK/'cubee_device/include', SDK/'cubee_session/include',
                                              SDK/'cubee_ota/include', SDK/'cubee_version/include')]
            for src in [json/'cJSON.c', SDK/'cubee_log/src/cubee_log.c']:
                subprocess.run(['gcc','-std=c11',*includes,'-c',src,'-o',path/(src.stem+'.o')], check=True)
            subprocess.run(['g++','-std=c++17','-ffunction-sections','-Wl,--gc-sections',*includes,
                            path/'check.cc',path/'cJSON.o',path/'cubee_log.o','-o',path/'check'],check=True)
            subprocess.run([path/'check'],check=True,timeout=10)
