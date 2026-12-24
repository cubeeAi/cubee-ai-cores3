"""编译真实退避策略及建会/连接片段，验证持续恢复、稳定复位和单次取凭据。"""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class CubeeMqttReconnectTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        source = (ROOT / "main/cubee/device_bootstrap.cc").read_text()
        run = source[source.index("    void Run(AudioService& audio,"):
                     source.index("\nprivate:")]
        callback = source[source.index("    static void OnEvent("):
                          source.index("    // 单个组装区复用响应与命令")]
        join = source[source.index("            on_state(CubeeVoiceState::kConnecting);"):
                      source.index("            if (!ready) {")]
        harness = r"""
#include "mqtt_reconnect_policy.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>
using EventBits_t = unsigned;
using EventGroupHandle_t = unsigned*;
using esp_event_base_t = const char*;
constexpr unsigned kConnected=1,kSubscribed=2,kResponse=4,kDisconnected=8,kFatal=16,kMediaFailed=32,kCommand=128,kMediaControl=256;
constexpr int MQTT_EVENT_CONNECTED=1,MQTT_EVENT_DISCONNECTED=2,MQTT_EVENT_ERROR=3;
constexpr int MQTT_EVENT_SUBSCRIBED=4,MQTT_EVENT_DATA=5,MQTT_EVENT_ANY=-1,MQTT_USER_EVENT=6,MQTT_EVENT_PUBLISHED=7,MQTT_EVENT_DELETED=8;
constexpr int MQTT_ERROR_TYPE_CONNECTION_REFUSED=1;
constexpr int MQTT_CONNECTION_REFUSE_SERVER_UNAVAILABLE=3;
constexpr int ESP_OK=0,MQTT_TRANSPORT_OVER_SSL=1;
constexpr char kTag[]="test";
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
enum class CubeeVoiceState { kConnecting,kReconnecting,kIdle,kMissingIdentity };
struct AudioService {};
static unsigned event_bits=0;
static int64_t now_us=1000000;
static std::vector<int> scenario;
static std::vector<unsigned> delays;
static int starts=0,stops=0,request_calls=0,uplink_calls=0;
static unsigned random_value=0;
static bool request_success=true,client_alive=false;
struct Controller { EventGroupHandle_t events=&event_bits; std::atomic<bool> desired{true}; };
Controller& Control() { static Controller c; return c; }
void SetCubeeVoiceRoomDesired(bool value) { Control().desired.store(value); }
void xEventGroupSetBits(EventGroupHandle_t e,unsigned bits) { *e|=bits; }
void xEventGroupClearBits(EventGroupHandle_t e,unsigned bits) { *e&=~bits; }
unsigned xEventGroupGetBits(EventGroupHandle_t e) { return *e; }
int64_t esp_timer_get_time() { return now_us; }
unsigned esp_random() { return random_value; }
void vTaskDelay(unsigned ms) { delays.push_back(ms); now_us+=int64_t(ms)*1000; }
void esp_crt_bundle_attach() {}
struct cubee_identity_t {
    const char *device_id="test", *secret="test", *mqtt_host="";
    int mqtt_port=0;
};
int cubee_identity_load(const char*,cubee_identity_t*) { return 0; }
void cubee_identity_clear(cubee_identity_t* identity) { identity->secret=""; }
struct esp_mqtt_client_config_t {
    struct {
        struct { const char* hostname=nullptr; int port=0,transport=0; } address;
        struct { void(*crt_bundle_attach)()=nullptr; } verification;
    } broker;
    struct {
        const char *client_id=nullptr,*username=nullptr;
        struct { const char* password=nullptr; } authentication;
    } credentials;
    struct { int keepalive=0; } session;
    struct { bool disable_auto_reconnect=false; int timeout_ms=0; } network;
    struct { int size=0,out_size=0; } buffer;
    struct { int limit=0; } outbox;
    struct { int stack_size=0; } task;
};
using esp_mqtt_client_handle_t=void*;
void* esp_mqtt_client_init(const esp_mqtt_client_config_t* config) {
    assert(!client_alive); client_alive=true; ++starts;
    assert(starts<=int(scenario.size()));
    assert(config->session.keepalive==40 && config->network.disable_auto_reconnect);
    assert(config->outbox.limit==16384);
    return reinterpret_cast<void*>(1);
}
template<typename... Args> int esp_mqtt_client_register_event(Args...) { return ESP_OK; }
int esp_mqtt_client_start(void*) { return ESP_OK; }
int esp_mqtt_client_subscribe_single(void*,const char* topic,int) {
    return std::string(topic).ends_with("/resp") ? 1 : 2;
}
struct Error { int error_type=MQTT_ERROR_TYPE_CONNECTION_REFUSED,connect_return_code=0; };
struct esp_mqtt_event_t {
    void* client=reinterpret_cast<void*>(1);
    void* user_context=nullptr;
    int msg_id=0,data_len=1;
    char* data=nullptr;
    Error* error_handle=nullptr;
};
struct Reporter {
    void Load(const std::string&) {}
    template<typename... Args> void Initialize(Args...) {}
    template<typename... Args> void Connect(Args...) {}
    template<typename... Args> void SetRoomHandler(Args...) {}
    void SetVoiceRoomJoined(bool) {}
    bool Submit(const std::string&,bool) { return true; }
    void Begin() {}
    void Flush(void*) {}
    void Published(int,bool) {}
};
namespace cubee::maintenance {
bool Ready() { return true; }
void Attach(void*) {}
void Offline() {}
void Dispatch(esp_mqtt_event_t*) {}
void Published(int,bool) {}
}
namespace cubee {
struct VoiceConnection { std::string session_id,room; };
struct LivekitUplink {
    explicit LivekitUplink(AudioService&) {}
    template<typename... Args> bool Start(const VoiceConnection& c,bool,Args...) {
        assert(c.session_id=="session"); ++uplink_calls; return true;
    }
    bool EndRequested() { return false; }
};
}
struct Harness {
    EventGroupHandle_t events_=nullptr;
    void* client_=nullptr;
    std::string device_id_,secret_,host_,response_topic_,request_topic_,command_topic_;
    std::string incoming_,assembling_,request_id_="request";
    std::mutex message_mutex_;
    size_t expected_bytes_=0;
    std::atomic<int> cmd_id_{-1},resp_id_{-1};
    std::atomic<int64_t> connected_us_{-1},disconnected_us_{-1};
    bool cmd_ack_=false,resp_ack_=false,session_trace_enabled_=false;
    Reporter trace_,versions_,telemetry_,room_;
    cubee::VoiceConnection connection_;
    cubee::LivekitUplink* media_=nullptr;
    bool SafeName(const std::string&,size_t,bool) { return true; }
    bool SyncTime() { return true; }
    void Receive(const esp_mqtt_event_t&) {}
    void PollBackground() {}
    void StopClient() {
        assert(client_alive); client_alive=false; ++stops; client_=nullptr;
        cmd_ack_=resp_ack_=false;
    }
    unsigned Wait(unsigned expected,unsigned) {
        const int action=scenario.at(starts-1);
        esp_mqtt_event_t event;
        if (expected==kConnected) {
            if (action<0) {
                if (action==-4) return 0; // 建连超时后仍应恢复。
                Error error;
                error.connect_return_code=action==-3 ? 3 : 5;
                event.error_handle=&error;
                OnEvent(this,nullptr,action==-1 ? MQTT_EVENT_DISCONNECTED : MQTT_EVENT_ERROR,&event);
            } else {
                OnEvent(this,nullptr,MQTT_EVENT_CONNECTED,&event);
            }
        } else {
            char granted=1; event.data=&granted; event.msg_id=1;
            OnEvent(this,nullptr,MQTT_EVENT_SUBSCRIBED,&event);
            event.msg_id=2; OnEvent(this,nullptr,MQTT_EVENT_SUBSCRIBED,&event);
        }
        return event_bits;
    }
    void ConfigureSpeakerVolumeControl() {}
    void RunRoomLoop(cubee::LivekitUplink&,const std::function<void(CubeeVoiceState)>&) {
        now_us+=int64_t(scenario.at(starts-1))*1000;
        esp_mqtt_event_t event;
        OnEvent(this,nullptr,MQTT_EVENT_DISCONNECTED,&event);
        // 后台清理即使跨过 120 秒，也不能把短连接误判成稳定在线。
        now_us+=5000000;
    }
    bool RequestConnection(cubee::VoiceConnection& c) {
        ++request_calls;
        c={"session","room"};
        return request_success;
    }
""" + run + callback + r"""
    bool Join() {
        AudioService audio;
        cubee::LivekitUplink uplink(audio);
        auto on_state=[](CubeeVoiceState) {};
""" + join + r"""
        return ready;
    }
};
int main(int argc,char** argv) {
    assert(argc==2);
    const std::string mode=argv[1];
    if (mode=="policy") {
        cubee::MqttReconnectPolicy low,high;
        for (auto window : {2000U,4000U,8000U,16000U,32000U,64000U,120000U,120000U}) {
            assert(low.NextDelayMs(0)==window/2);
            assert(high.NextDelayMs(window/2)==window);
        }
        return 0;
    }
    if (mode=="join_ok" || mode=="join_error") {
        Harness h; h.events_=&event_bits;
        request_success=mode=="join_ok";
        const bool ready=h.Join();
        std::cout<<request_calls<<" "<<uplink_calls<<" "<<ready<<"\n";
        return 0;
    }
    if (mode=="many") {
        scenario=std::vector<int>(12,-1);
        scenario.push_back(-2);
    } else if (mode=="stable") {
        scenario={-1,-1,-1,119999,-1,120000,-1,-2};
    } else if (mode=="temporary") {
        scenario={-3,-4,-1,-2};
    } else if (mode=="fatal" || mode=="immediate") {
        scenario={-2};
        if (mode=="immediate") random_value=30000;
    } else { assert(false); }
    Harness h; AudioService audio;
    h.Run(audio,[](CubeeVoiceState) {});
    assert(!client_alive);
    std::cout<<starts<<" "<<stops<<"\n";
    for (const auto delay : delays) std::cout<<delay<<" ";
    std::cout<<"\n";
}
"""
        driver=path/"driver.cc"
        driver.write_text(harness.replace("Harness","DeviceBootstrap"))
        cls.program=path/"mqtt_reconnect"
        build=subprocess.run(["g++","-std=c++20","-Wall","-Wextra","-Werror",
                              "-I",str(ROOT/"main/cubee"),str(driver),"-o",str(cls.program)],
                             capture_output=True,text=True)
        if build.returncode:
            raise AssertionError(build.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_case(self, mode):
        result=subprocess.run([str(self.program),mode],check=True,capture_output=True,text=True)
        return [list(map(int,line.split())) for line in result.stdout.splitlines()]

    def test_reconnect_jitter_window_edges(self):
        self.assertEqual(self.run_case("policy"), [])

    def test_initial_connection_does_not_wait_even_with_nonzero_random(self):
        self.assertEqual(self.run_case("immediate"), [[1,1],[]])

    def test_more_than_five_network_failures_still_retry_with_capped_budget(self):
        counts, delays=self.run_case("many")
        self.assertEqual(counts,[13,13])
        self.assertEqual(delays,[1000,2000,4000,8000,16000,32000]+[60000]*6)

    def test_short_connection_and_slow_cleanup_do_not_reset_but_stable_connection_does(self):
        counts, delays=self.run_case("stable")
        self.assertEqual(counts,[8,8])
        self.assertEqual(delays,[1000,2000,4000,8000,16000,1000,2000])

    def test_temporary_server_refusal_and_connect_timeout_retry(self):
        counts, delays=self.run_case("temporary")
        self.assertEqual(counts,[4,4])
        self.assertEqual(delays,[1000,2000,4000])

    def test_invalid_credentials_stop_instead_of_looping(self):
        self.assertEqual(self.run_case("fatal"), [[1,1],[]])

    def test_valid_credentials_request_once_then_join(self):
        self.assertEqual(self.run_case("join_ok"), [[1,1,1]])

    def test_failed_credentials_request_does_not_join(self):
        self.assertEqual(self.run_case("join_error"), [[1,0,0]])


if __name__ == "__main__":
    unittest.main()
