"""编译真实房间控制，验证异步 ACCEPTED、实际完成、幂等和有界回执恢复。"""
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class CubeeVoiceRoomControlTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        p = Path(cls.temp.name)
        cjson = ROOT / "managed_components/espressif__cjson/cJSON"
        if not (cjson / "cJSON.c").exists():
            raise unittest.SkipTest("需要已有 cJSON 源码")
        (p / "mqtt_client.h").write_text("""#pragma once
using esp_mqtt_client_handle_t=void*;
struct esp_mqtt_event_t { void* client=nullptr; char* data=nullptr; };
constexpr int ESP_OK=0;
int esp_mqtt_dispatch_custom_event(void*,esp_mqtt_event_t*);
int esp_mqtt_client_enqueue(void*,const char*,const char*,int,int,int,bool);
""")
        (p / "esp_log.h").write_text("#pragma once\n#define ESP_LOGW(...) ((void)0)\n#define ESP_LOGI(...) ((void)0)\n")
        (p / "esp_timer.h").write_text("#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n")
        driver = p / "driver.cc"
        driver.write_text(r"""
#include "voice_room_control.h"
#include <cassert>
#include <ctime>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <vector>
static int64_t now_us=0;
static int next_id=0,fail_enqueue=0,fail_event=0,actions=0;
static bool desired=false;
static void* scheduled=nullptr;
static std::map<int,std::string> outbox;
int64_t esp_timer_get_time() { return now_us; }
extern "C" time_t time(time_t* result) noexcept {
    time_t value=1793491200+now_us/1000000;
    if (result) *result=value;
    return value;
}
int esp_mqtt_dispatch_custom_event(void* client,esp_mqtt_event_t* event) {
    assert(client==reinterpret_cast<void*>(1));
    if (fail_event) return 1;
    assert(!scheduled);
    scheduled=event->data;
    return ESP_OK;
}
int esp_mqtt_client_enqueue(void* client,const char* topic,const char* body,int length,
                            int qos,int retain,bool store) {
    assert(client==reinterpret_cast<void*>(1));
    assert(std::string(topic)=="cubee/TEST-001/cmd/ack");
    assert(qos==1 && !retain && store && length>0 && length<384);
    const bool success=fail_enqueue==0;
    const int id=success ? ++next_id : -1;
    if (fail_enqueue) --fail_enqueue;
    if (success) {
        assert(outbox.size()<4);
        outbox[id]=std::string(body,length);
    }
    std::cout<<"MSG|"<<id<<"|"<<std::string(body,length)<<"\n";
    return id;
}
int main() {
    auto room=std::make_unique<cubee::VoiceRoomControl>();
    const auto initialize=[&] {
        room->Initialize("TEST-001",[](bool value) {
            if (desired!=value) {
                ++actions;
                desired=value;
                std::cout<<"REQUEST|"<<value<<"\n";
            }
        });
    };
    initialize();
    std::string line;
    while (std::getline(std::cin,line)) {
        std::istringstream input(line);
        char op; input>>op;
        switch(op) {
            case 'C': next_id=0; room->Connect(); break;
            case 'D': room->Disconnect(); scheduled=nullptr; outbox.clear(); break;
            case 'S': {
                std::string id; int value; input>>id>>value;
                assert(room->Submit(id,value));
                room->Schedule(reinterpret_cast<void*>(1));
                break;
            }
            case 'T': { int64_t ms; input>>ms; now_us=ms*1000; break; }
            case 'P': room->Poll(reinterpret_cast<void*>(1),desired); break;
            case 'F': {
                if (scheduled) {
                    auto* target=static_cast<cubee::VoiceRoomControl*>(scheduled);
                    scheduled=nullptr;
                    target->Flush(reinterpret_cast<void*>(1));
                }
                break;
            }
            case 'A': {
                std::vector<int> ids;
                for (const auto& entry:outbox) ids.push_back(entry.first);
                outbox.clear();
                for (int id:ids) room->Published(id);
                break;
            }
            case 'Z': {
                int id; input>>id; outbox.erase(id); room->Published(id,true); break;
            }
            case 'B': room->Begin(); break;
            case 'O': { int value; input>>value; room->Observe(value); break; }
            case 'E': { int value,failed; input>>value>>failed; room->Finish(value,failed); break; }
            case 'L': { int value; input>>value; desired=value; break; }
            case 'Q': input>>fail_enqueue; break;
            case 'U': input>>fail_event; break;
            case 'R': {
                scheduled=nullptr; outbox.clear();
                desired=false;
                room=std::make_unique<cubee::VoiceRoomControl>();
                initialize(); break;
            }
        }
        std::cout<<"STATE|"<<desired<<"|"<<actions<<"|"<<outbox.size()<<"|"
                 <<(scheduled!=nullptr)<<"|"<<room->NextDelayMs()<<"\n";
    }
}
""")
        subprocess.run(["cc","-I",str(cjson),"-c",str(cjson/"cJSON.c"),"-o",str(p/"cjson.o")],
                       check=True,capture_output=True,text=True)
        cls.program = p/"room"
        build = subprocess.run(["g++","-std=c++20","-Wall","-Wextra","-Werror","-pthread",
                                "-I",str(p),"-I",str(cjson),"-I",str(ROOT/"main/cubee"),
                                str(driver),str(ROOT/"main/cubee/voice_room_control.cc"),
                                str(p/"cjson.o"),"-o",str(cls.program)],capture_output=True,text=True)
        if build.returncode:
            raise AssertionError(build.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_case(self, commands):
        result = subprocess.run([str(self.program)],input="\n".join(commands),
                                check=True,capture_output=True,text=True)
        messages, states, requests = [], [], []
        for line in result.stdout.splitlines():
            parts = line.split("|",2)
            if parts[0]=="MSG":
                messages.append((int(parts[1]),json.loads(parts[2])))
            elif parts[0]=="STATE":
                states.append(tuple(map(int,line.split("|")[1:])))
            elif parts[0]=="REQUEST":
                requests.append(bool(int(parts[1])))
        return messages, states, requests

    @staticmethod
    def acks(messages):
        return [(body["reqId"],body["code"]) for packet,body in messages if packet>0]

    def test_accepted_async_does_not_wait_for_network_or_puback_before_join(self):
        messages, states, requests=self.run_case(
            ["C","S join 1","P","B","F","O 1","P","F"])
        self.assertEqual(states[2][0:3],(1,1,0))  # 动作已推进，发送任务尚未执行。
        self.assertEqual(self.acks(messages),[("join","ACCEPTED"),("join","DONE")])
        self.assertEqual(requests,[True])

    def test_true_finishes_at_actual_connected_without_pcm_readiness(self):
        messages, _, _=self.run_case(["C","S a 1","P","B","F","O 0","P","O 1","P","F"])
        self.assertEqual(self.acks(messages),[("a","ACCEPTED"),("a","DONE")])

    def test_false_cancels_pending_join_and_done_waits_for_stop_completion(self):
        messages, states, requests=self.run_case(
            ["C","S join 1","P","B","F","S leave 0","P","F",
             "E 0 0","P","T 1000","F","A","P","F"])
        self.assertEqual(requests,[True,False])
        self.assertEqual(states[6][0],0)
        self.assertIn(("join","CANCELLED"),self.acks(messages))
        self.assertIn(("leave","DONE"),self.acks(messages))
        self.assertTrue(all(body["ok"]==(body["code"] in ("ACCEPTED","DONE"))
                            for _,body in messages))

    def test_old_duplicate_does_not_rejoin_after_later_local_leave(self):
        messages, _, requests=self.run_case(
            ["C","S a 1","P","B","O 1","P","F","A",
             "L 0","E 0 0","S a 1","P","F"])
        self.assertEqual(requests,[True])
        self.assertEqual(self.acks(messages),[("a","ACCEPTED"),("a","DONE"),("a","DONE")])

    def test_conflicting_duplicate_rejected_without_corrupting_original_identity(self):
        messages, states, requests=self.run_case(
            ["C","S a 1","P","O 1","P","F","A",
             "S a 0","P","F","A","L 0","E 0 0","S a 1","P","F"])
        self.assertEqual(requests,[True])
        self.assertEqual(states[-1][0],0)
        self.assertEqual(self.acks(messages)[-2:],[("a","BAD_PAYLOAD"),("a","DONE")])

    def test_repeated_target_is_idempotent_with_different_request_ids(self):
        messages, _, requests=self.run_case(
            ["C","S a 1","P","O 1","P","F","A","S b 1","P","F"])
        self.assertEqual(requests,[True])
        self.assertEqual(self.acks(messages)[-2:],[("b","ACCEPTED"),("b","DONE")])

    def test_at_most_four_unconfirmed_reports_then_puback_releases_slots(self):
        commands=["C"]+[f"S a{i} 1" for i in range(4)]+["P","O 1","P","F","A","P","F"]
        messages, states, requests=self.run_case(commands)
        self.assertEqual(len(messages),8)
        self.assertTrue(all(state[2]<=4 for state in states))
        self.assertEqual(requests,[True])

    def test_full_cache_rejects_new_action_and_preserves_previous_results(self):
        commands=["C"]+[f"S a{i} 1" for i in range(4)]+["S overflow 0","P","F","A","P","F"]
        messages, _, requests=self.run_case(commands)
        self.assertEqual(requests,[True])
        self.assertIn(("overflow","BUSY"),self.acks(messages))

    def test_reconnect_preserves_original_body_id_and_time(self):
        messages, _, requests=self.run_case(
            ["C","S a 1","P","O 1","P","F","D","T 900000","C","P","F"])
        self.assertEqual(len(messages),4)
        self.assertEqual(messages[0][1],messages[2][1])
        self.assertEqual(messages[1][1],messages[3][1])
        self.assertEqual(requests,[True])

    def test_expired_sdk_report_retries_same_body(self):
        messages, _, _=self.run_case(
            ["C","S a 1","P","F","Z 1","T 90000","P","F"])
        self.assertEqual(len(messages),2)
        self.assertEqual(messages[0][1],messages[1][1])

    def test_queue_failure_and_dispatch_failure_do_not_block_room_action(self):
        messages, states, requests=self.run_case(
            ["C","U 1","S a 1","P","B","U 0","T 999","P","T 1000","P",
             "Q 1","F","O 1","P","T 2000","P","F"])
        self.assertEqual(requests,[True])
        self.assertEqual(states[3][0],1)
        self.assertEqual([packet for packet,_ in messages],[-1,1,2])

    def test_join_failure_has_final_error_and_idle_false_is_done(self):
        messages, _, requests=self.run_case(
            ["C","S a 1","P","B","E 0 1","P","F","A",
             "L 0","S b 0","P","F"])
        self.assertEqual(requests,[True])
        self.assertEqual(self.acks(messages),
                         [("a","ACCEPTED"),("a","INTERNAL_ERROR"),
                          ("b","ACCEPTED"),("b","DONE")])

    def test_reboot_does_not_restore_property_target_or_dedup_state(self):
        messages, states, requests=self.run_case(
            ["C","S a 1","P","O 1","P","F","A","R","C","S a 1","P","F"])
        self.assertEqual(requests,[True,True])
        self.assertEqual(states[7][0],0)


if __name__=="__main__":
    unittest.main()
