"""使用真实 MQTT 分流、回执映射和 SDK 日志解析器，替换硬件与网络调用。"""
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
                'mqtt_client.h': r'''#pragma once
#include <string>
using esp_mqtt_client_handle_t = void*;
struct esp_mqtt_event_t { void* client; char* data; };
esp_mqtt_event_t posted{};
std::string topic, body;
int esp_mqtt_dispatch_custom_event(void*,esp_mqtt_event_t* event) {posted=*event; return 0;}
int esp_mqtt_client_enqueue(void*,const char* t,const char* b,int,int,int,bool) {
    topic=t; body=b; return 19;
}
int esp_mqtt_client_get_outbox_size(void*) {return 0;}
int esp_mqtt_client_publish(void*,const char*,const char*,int,int,int) {return 0;}
''',
                'esp_log.h': '#define ESP_LOGW(...) ((void)0)\n#define ESP_ERROR_CHECK(x) ((void)(x))',
                'esp_ota_ops.h': '''enum {ESP_OK,ESP_OTA_IMG_PENDING_VERIFY};
using esp_ota_img_states_t=int;
int esp_ota_get_running_partition();
int esp_ota_get_state_partition(int,int*);
int esp_ota_mark_app_invalid_rollback_and_reboot();''',
                'psa/crypto.h': 'enum {PSA_SUCCESS}; int psa_crypto_init();',
                'audio_service.h': 'class AudioService {public: bool SelfTest();};',
                'cubee_identity.h': '''struct cubee_identity_t {char device_id[129];};
int cubee_identity_load(const char*,cubee_identity_t*);
void cubee_identity_clear(cubee_identity_t*);''',
            }
            for name, text in headers.items():
                (path/name).parent.mkdir(exist_ok=True)
                (path/name).write_text(text)
            (path/'check.cc').write_text(r'''
#include <cassert>
#include "maintenance.cc"
#include "cubee_log.h"
bool idle=true;
bool CubeeCanUpdate() {return idle;}
bool cubee_ota_busy() {return false;}
uint32_t ack=0;
std::string submitted_wire;
void cubee_ota_puback(uint64_t epoch,uint32_t ticket) {
    assert(epoch==cubee::maintenance::Session()); ack=ticket;
}
bool cubee_ota_submit(const char* wire,size_t size) {
    submitted_wire.assign(wire,size); return true;
}
namespace cubee::maintenance {
unsigned selected=0;
const char* QueueDiagnostics(const cJSON* root,const char*) {
    cubee_log_config_t config{};
    if (!cubee_log_parse(root, CUBEE_LOG_AUDIO|CUBEE_LOG_SYSTEM|CUBEE_LOG_NETWORK,&config))
        return "BAD_PAYLOAD";
    selected=config.categories; return nullptr;
}
}
int main() {
    using namespace cubee::maintenance;
    void* transport=&ack;
    prefix="cubee/unit/";
    ready=true;
    Attach(transport);
    auto epoch=Session();
    assert(Publish(nullptr,epoch,CUBEE_OTA_EVENT,"{}",23));
    Dispatch(&posted); assert(topic=="cubee/unit/event");
    Published(18,false); assert(!ack);
    Published(19,true); assert(!ack);
    assert(Publish(nullptr,epoch,CUBEE_OTA_VERSION,"{}",24));
    Dispatch(&posted); Offline(); Published(19,false); assert(!ack);
    Detach(); Stopped(); Attach(transport);
    assert(!Publish(nullptr,epoch,CUBEE_OTA_ACK,"{}",25));
    assert(Publish(nullptr,Session(),CUBEE_OTA_ACK,"{}",26));
    Dispatch(&posted); Published(19,false); assert(ack==26);
    idle=false; assert(!Acquire(nullptr)); idle=true;
    Submitted(); assert(!Acquire(nullptr)); Drained(Snapshot());
    auto route = [&](std::string wire) {Activity guard; return Route(wire,transport,guard);};
    std::string log=R"({"schemaVersion":1,"reqId":"c1","ts":1800000000,"type":"writeProperty","payload":{"identifier":"diagnosticLogging","value":{"enabled":true,"categories":["audio"]}}})";
    assert(Acquire(nullptr));
    assert(route(log) && selected==0 && body.find("BUSY")!=std::string::npos);
    users.store(0);
    assert(route(log) && selected==CUBEE_LOG_AUDIO);
    assert(route(log.replace(log.find("audio"),5,"sensor")) && body.find("BAD_PAYLOAD")!=std::string::npos);
    assert(!route(R"({"reqId":"c2","type":"writeProperty","payload":{"identifier":"speakerVolume"}})"));
    const std::string ota=R"({"reqId":"o1","type":"ota.switch","payload":{"taskId":987654321098765432,"data":")"
        +std::string(3000,'t')+R"("}})";
    assert(route(ota) && submitted_wire==ota);
    submitted_wire.clear();
    assert(route(R"({"reqId":"o2","type":"ota.switch","type":"writeProperty"})") && submitted_wire.empty());
    ready=false;
    assert(route(ota) && submitted_wire.empty() && body.find("SAFETY_LIMIT")!=std::string::npos);
}
''')
            includes = ['-I'+str(d) for d in (path, ROOT/'main/cubee', json, SDK/'cubee_log/include',
                                              SDK/'cubee_ota/include', SDK/'cubee_version/include')]
            for src in [json/'cJSON.c', SDK/'cubee_log/src/cubee_log.c']:
                subprocess.run(['gcc','-std=c11',*includes,'-c',src,'-o',path/(src.stem+'.o')], check=True)
            subprocess.run(['g++','-std=c++17','-ffunction-sections','-Wl,--gc-sections',*includes,
                            path/'check.cc',path/'cJSON.o',path/'cubee_log.o','-o',path/'check'],check=True)
            subprocess.run([path/'check'],check=True,timeout=10)
