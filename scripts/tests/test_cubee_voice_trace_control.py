"""编译生产属性控制器，验证持久化、回执、重投和有界背压；不连接真实平台。"""
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def command(req='req-1', enabled=True, **extra):
    return 'S ' + json.dumps(dict(schemaVersion=1, type='writeProperty', reqId=req,
                                ts='1793429767', payload=dict(identifier='voiceTraceEnabled',
                                                            value=enabled), **extra))


class CubeeVoiceTraceControlTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        cjson = ROOT / 'managed_components/espressif__cjson/cJSON'
        if not (cjson / 'cJSON.c').exists():
            raise unittest.SkipTest('需要本机已有 cJSON 组件源码')
        (path / 'esp_log.h').write_text('''#pragma once
#define ESP_LOGE(tag,...) ((void)(tag))
#define ESP_LOGW(tag,...) ((void)(tag))
''')
        (path / 'esp_timer.h').write_text('''#pragma once
#include <cstdint>
int64_t esp_timer_get_time();
''')
        (path / 'nvs.h').write_text('''#pragma once
#include <cstddef>
#include <cstdint>
using nvs_handle_t = uint32_t;
constexpr int ESP_OK=0, ESP_ERR_NVS_NOT_FOUND=1, NVS_READONLY=0, NVS_READWRITE=1;
int nvs_open(const char*,int,nvs_handle_t*);
int nvs_get_blob(nvs_handle_t,const char*,void*,size_t*);
int nvs_set_blob(nvs_handle_t,const char*,const void*,size_t);
int nvs_commit(nvs_handle_t);
void nvs_close(nvs_handle_t);
''')
        driver = path / 'driver.cc'
        driver.write_text(r'''
#include "voice_trace_control.h"
#include "diagnostics.h"
#include "maintenance.h"
#include <nvs.h>
#include <algorithm>
#include <cassert>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <vector>
static int64_t now_us;
static int writes, commits, reads, fail_enqueue;
static std::string fault;
static std::vector<char> durable, staged;
static int speaker_volume=85, speaker_saved=85, volume_target=85, volume_result=-1, volume_calls=0;
static bool volume_pending=false, volume_registered=false;
int64_t esp_timer_get_time() { return now_us; }
int nvs_open(const char* ns, int, nvs_handle_t* handle) {
    assert(std::string(ns)=="cubee");
    *handle=1;
    return fault=="open" ? 2 : ESP_OK;
}
int nvs_get_blob(nvs_handle_t, const char* key, void* data, size_t* size) {
    assert(std::string(key)=="voice_trace");
    ++reads;
    if (fault=="get") return 2;
    if (durable.empty()) return ESP_ERR_NVS_NOT_FOUND;
    if (*size<durable.size()) return 2;
    memcpy(data,durable.data(),durable.size());
    *size=durable.size();
    return ESP_OK;
}
int nvs_set_blob(nvs_handle_t, const char* key, const void* data, size_t size) {
    assert(std::string(key)=="voice_trace");
    ++writes;
    if (fault=="set") return 2;
    staged.assign(static_cast<const char*>(data),static_cast<const char*>(data)+size);
    return ESP_OK;
}
int nvs_commit(nvs_handle_t) {
    ++commits;
    if (fault=="commit") return 2;
    durable=staged;
    return ESP_OK;
}
void nvs_close(nvs_handle_t) { staged.clear(); }
static cubee_device_t* core;
static uint64_t epoch;
static bool desired;
static std::string inbox;
void SetCubeeVoiceRoomDesired(bool joined) {
    desired=joined;
    std::cout<<"ROOM|target|"<<joined<<"\n";
}
namespace cubee {
cubee_device_t* Device(){return core;}
namespace maintenance {
Activity::Activity():active_(true){}
Activity::~Activity()=default;
cubee_result_t QueueDiagnostics(uint64_t,const char*,const cubee_log_config_t& cfg) {
    assert(cfg.issued_sec==1800000000);
    assert(cfg.enabled ? cfg.categories==CUBEE_LOG_AUDIO : cfg.categories==(CUBEE_LOG_SYSTEM|CUBEE_LOG_NETWORK));
    return CUBEE_DONE;
}
}
}
static bool emit(void*,uint64_t,const char* topic,const char* data,size_t len,uint64_t ticket) {
    const int qos=1;
    bool fail=fail_enqueue<0 || (fail_enqueue>0 && --fail_enqueue==0);
    std::cout<<"MSG|"<<qos<<"|"<<!fail<<"|"<<topic<<"|"
             <<std::string(data,len ? len : strlen(data))<<"\n";
    if (!fail && ticket) cubee_device_puback(core,ticket);
    return !fail;
}
cubee_status_t cubee::Send(uint64_t gen,cubee_channel_t c,const char* body,int qos,uint64_t t) {
    assert(c==CUBEE_CHANNEL_TELEMETRY && qos==1 && !t);
    return emit(nullptr,gen,"cubee/TEST-001/telemetry",body,strlen(body),0)?CUBEE_OK:CUBEE_SEND_FAILED;
}
void deliver(const std::string& mode,const std::string& body) {
    const char* topic=mode=="resp"?"cubee/TEST-001/resp":
                      mode=="other"?"cubee/OTHER/cmd":"cubee/TEST-001/cmd";
    int total=int(body.size());
    bool split=mode=="fragmented" || mode=="bad_offset";
    int len=split ? total/2 : total;
    cubee_fragment_t f{topic,int(strlen(topic)),body.data(),len,0,total};
    cubee_device_receive(core,epoch,&f);
    if(split) {
        f={nullptr,0,body.data()+len,total-len,len+(mode=="bad_offset"),total};
        cubee_device_receive(core,epoch,&f);
    }
}
int main() {
    std::unique_ptr<cubee::VoiceTraceControl> control;
    cubee::VoiceRoomControl room;
    auto boot=[&] {
        cubee_config_t cfg{};
        cfg.device_id="TEST-001";cfg.enqueue=emit;
        cfg.clock_ms=[](void*)->uint64_t{return 1800000000000ULL + now_us/1000;};
        cfg.on_response=[](void*,const cubee_message_t* m){
            if(inbox.empty()) inbox.assign(m->wire,m->size);
            return true;
        };
        assert(cubee_device_create(&cfg,&core)==CUBEE_OK);
        control=std::make_unique<cubee::VoiceTraceControl>();
        control->Load();
        room={};
        assert(control->Register(core,room)==CUBEE_OK);
        for(auto event:{CUBEE_WIFI_STARTED,CUBEE_WIFI_ASSOCIATED,CUBEE_WIFI_GOT_IP})
            assert(cubee_device_wifi(core,event)==CUBEE_OK);
        epoch=cubee_device_begin(core);
        assert(cubee_device_connected(core,epoch,1,2)==CUBEE_OK);
    };
    boot();
    std::string line;
    while(std::getline(std::cin,line)) {
        if(line.empty()) continue;
        switch(line[0]) {
            case 'V': volume_registered=true;
                      control->SetSpeakerVolumeHandlers([] { return speaker_volume; },
                          [](int target)->std::optional<int> {
                              if (!volume_pending) {
                                  volume_pending=true; volume_target=target; ++volume_calls;
                                  return std::nullopt;
                              }
                              if (volume_result==-1) return std::nullopt;
                              volume_pending=false;
                              const int result=volume_result; volume_result=-1;
                              return result;
                          }); break;
            case 'A': if (fault=="volume") volume_result=-2;
                      else { speaker_volume=speaker_saved=volume_target; volume_result=speaker_volume; }
                      break;
            case 'B': room.Begin(); break;
            case 'J': room.Observe(true); break;
            case 'L': room.Finish(false,false); break;
            case 'F': room.Finish(false,true); break;
            case 'C': cubee_device_suback(core,epoch,1,1);
                      cubee_device_suback(core,epoch,2,1);control->Connect(); break;
            case 'D': control->Disconnect(); break;
            case 'R': assert(cubee_device_destroy(core)==CUBEE_OK);
                      speaker_volume=speaker_saved;volume_pending=false;volume_result=-1;
                      boot();break;
            case 'S': deliver("cmd",line.substr(2));break;
            case 'I': {
                auto pos=line.find('|');
                deliver(line.substr(2,pos-2),line.substr(pos+1));
                std::cout<<"INBOX|"<<inbox<<"\n";break;
            }
            case 'P': now_us=std::stoll(line.substr(2))*1000;
                      control->Poll(epoch);room.Poll(desired);break;
            case 'Q': fail_enqueue=std::stoi(line.substr(2)); break;
            case 'N': fault=line.substr(2); break;
            case 'X': durable.assign(3,'x'); break;
        }
        std::cout<<"STATE|"<<control->enabled()<<"|"<<writes<<"|"<<commits<<"|"
                 <<control->NextDelayMs()<<"|"<<reads<<"\n";
        if(volume_registered)
            std::cout<<"VOLUME|"<<speaker_volume<<"|"<<volume_calls<<"\n";
    }
}
''')
        subprocess.run(['gcc', '-std=c11', '-c', str(cjson / 'cJSON.c'), '-I', str(cjson),
                        '-o', str(path / 'cjson.o')], check=True, capture_output=True, text=True)
        cls.program = path / 'voice_trace'
        sdk = ROOT / 'third_party/cubee-sdk/components'
        core = sdk / 'cubee_device'
        subprocess.run(['gcc','-I',cjson,'-I',sdk/'cubee_log/include','-c',
                        sdk/'cubee_log/src/cubee_log.c','-o',path/'log.o'],check=True)
        build = subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror','-pthread',
                                '-I',path,'-I',ROOT/'main/cubee','-I',cjson,'-I',core/'include',
                                '-I',sdk/'cubee_session/include','-I',sdk/'cubee_log/include',
                                driver,ROOT/'main/cubee/voice_trace_control.cc',
                                ROOT/'main/cubee/voice_room_control.cc',
                                *sorted((core/'src/core').glob('*.cpp')),path/'cjson.o',path/'log.o',
                                '-o',cls.program],capture_output=True,text=True)
        if build.returncode:
            raise AssertionError(build.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_case(self, commands):
        run = subprocess.run([str(self.program)], input='\n'.join(commands), check=True,
                             capture_output=True, text=True)
        messages, states = [], []
        self.inboxes = []
        self.room_requests = []
        self.volume_states = []
        for line in run.stdout.splitlines():
            if line.startswith('STATE|'):
                states.append(tuple(map(int, line.split('|')[1:])))
            elif line.startswith('ROOM|'):
                _, req, value = line.split('|')
                self.room_requests.append((req, value == '1'))
            elif line.startswith('INBOX|'):
                self.inboxes.append(line[6:])
            elif line.startswith('VOLUME|'):
                self.volume_states.append(tuple(map(int, line.split('|')[1:])))
            else:
                _, qos, queued, topic, body = line.split('|', 4)
                messages.append(dict(qos=int(qos), queued=bool(int(queued)), topic=topic,
                                     body=json.loads(body)))
        return messages, states

    def acks(self, messages):
        return [(m['body']['reqId'], m['body']['ok'], m['body']['code'])
                for m in messages if m['queued'] and m['topic'].endswith('/cmd/ack')]

    def actuals(self, messages):
        return [m['body']['voiceTraceEnabled'] for m in messages
                if m['queued'] and 'voiceTraceEnabled' in m['body']]

    def volume_command(self, req, value):
        """使用已交付 TSL 的字段生成真实属性报文。"""
        return command(req, value).replace('voiceTraceEnabled', 'speakerVolume')

    def volume_actuals(self, messages):
        return [m['body']['speakerVolume'] for m in messages
                if m['queued'] and 'speakerVolume' in m['body']]

    def test_diagnostic_logging_is_routed_and_invalid_categories_rejected(self):
        def log(req, cats):
            body = json.loads(command(req)[2:])
            body.update(ts=1800000000, payload=dict(identifier='diagnosticLogging',
                        value=dict(enabled=True, categories=cats)))
            return 'S '+json.dumps(body)
        messages, _ = self.run_case(['C', log('ok',['audio']), 'P 0',
            log('bad',['sensor']), log('duplicate',['system','system']), 'P 1'])
        self.assertEqual(self.acks(messages), [('ok',True,'ACCEPTED'),('ok',True,'DONE'),
            ('bad',False,'BAD_PAYLOAD'), ('duplicate',False,'BAD_PAYLOAD')])

    def test_logging_disable_keeps_categories_and_conflicts_do_not_replay_success(self):
        def log(enabled, categories):
            body = json.loads(command('switch')[2:])
            body.update(ts=1800000000, payload=dict(identifier='diagnosticLogging',
                        value=dict(enabled=enabled, categories=categories)))
            return 'S '+json.dumps(body)
        messages, _ = self.run_case(['C', log(False,['system','network']), 'P 0',
                                      log(False,['network','system']), log(True,['audio'])])
        self.assertEqual(self.acks(messages), [('switch',True,'ACCEPTED'),('switch',True,'DONE'),
                                                ('switch',True,'DONE'), ('switch',False,'BAD_PAYLOAD')])

    def test_room_commands_complete_after_handoff_or_cancel(self):
        def room(req, target):
            return command(req,target).replace('voiceTraceEnabled','voiceRoomJoined')
        msgs, _ = self.run_case(['C', room('join',True),'P 0','B',room('leave',False),
                                  'P 1','L',room('join',True),'P 2',room('join',False)])
        self.assertEqual(self.acks(msgs), [('join',True,'ACCEPTED'),('leave',True,'ACCEPTED'),
            ('join',False,'CANCELLED'),('leave',True,'DONE'),('join',False,'CANCELLED'),
            ('join',False,'BAD_PAYLOAD')])
        self.assertEqual(len(self.room_requests),2)

    def test_speaker_volume_waits_for_main_task_and_accepts_mute_and_maximum(self):
        commands = ['V', 'C', 'P 0']
        for index, volume in enumerate((0, 100, 85)):
            commands += [self.volume_command(f'vol-{index}', volume), f'P {index*10+1}',
                         f'P {index*10+2}', 'A', f'P {index*10+3}']
        messages, states = self.run_case(commands)
        self.assertEqual(self.volume_actuals(messages), [85, 0, 100, 85])
        self.assertEqual(self.acks(messages), [(f'vol-{i}', True, code)
                         for i in range(3) for code in ('ACCEPTED', 'DONE')])
        self.assertEqual(self.volume_states[-1], (85, 3))
        self.assertIn(100, [state[3] for state in states])

    def test_speaker_volume_replay_does_not_undo_newer_setting(self):
        messages, _ = self.run_case(['V', 'C', self.volume_command('old', 40), 'P 0', 'A', 'P 1',
            self.volume_command('new', 90), 'P 2', 'A', 'P 3', 'D', 'C', 'P 4',
            self.volume_command('old', 40), 'P 5', self.volume_command('old', 0), 'P 6'])
        self.assertEqual(self.volume_states[-1], (90, 2))
        self.assertEqual(self.acks(messages)[-2:], [('old', True, 'DONE'),
                                                   ('old', False, 'BAD_PAYLOAD')])
        self.assertTrue(all(v == 90 for v in self.volume_actuals(messages)[2:]))

    def test_speaker_volume_rejects_non_integer_types_and_ranges(self):
        for value in (True, False, '85', None, {}, [], -1, 101, 0.5, 85.2, 1e300):
            with self.subTest(value=value):
                messages, _ = self.run_case(['V', 'C', self.volume_command('bad', value), 'P 0'])
                self.assertEqual(self.acks(messages), [('bad', False, 'BAD_PAYLOAD')])
                self.assertEqual(self.volume_states[-1], (85, 0))

    def test_speaker_volume_unavailable_or_apply_failure_never_claims_done(self):
        messages, _ = self.run_case(['C', self.volume_command('no-driver', 40), 'P 0'])
        self.assertEqual(self.acks(messages)[-1], ('no-driver', False, 'UNSUPPORTED_TYPE'))
        messages, _ = self.run_case(['V', 'C', self.volume_command('failed', 40), 'P 0',
                                      'N volume', 'A', 'P 1'])
        self.assertEqual(self.acks(messages), [('failed', True, 'ACCEPTED'),
                                               ('failed', False, 'INTERNAL_ERROR')])
        self.assertEqual(self.volume_states[-1], (85, 1))

    def test_speaker_volume_ack_backpressure_does_not_repeat_apply(self):
        messages, _ = self.run_case(['V', 'C', 'P 0', self.volume_command('v', 40), 'P 1', 'A',
                                      'Q 1', 'P 2', 'D', 'C', 'P 1002', 'P 1003'])
        self.assertEqual(self.volume_states[-1], (40, 1))
        self.assertEqual(self.acks(messages), [('v', True, 'ACCEPTED'), ('v', True, 'DONE')])
        self.assertEqual(self.volume_actuals(messages)[-1], 40)

    def test_speaker_volume_zero_is_reported_after_restoring_saved_value(self):
        messages, _ = self.run_case(['V', 'C', self.volume_command('mute', 0), 'P 0', 'A',
                                      'P 1', 'R', 'V', 'C', 'P 2'])
        self.assertEqual(self.volume_actuals(messages)[-1], 0)
        self.assertEqual(self.volume_states[-1], (0, 1))

    def test_room_property_routes_to_runtime_handler_without_nvs_write(self):
        request = command('room-1', True).replace('voiceTraceEnabled', 'voiceRoomJoined')
        messages, states = self.run_case(['C', request, 'P 0'])
        self.assertEqual(self.room_requests, [('target', True)])
        self.assertEqual(self.acks(messages), [('room-1', True, 'ACCEPTED')])
        self.assertEqual(states[-1][:3], (0, 0, 0))

    def test_room_property_requires_json_bool_before_runtime_handler(self):
        requests = [command('bad-' + str(i), value).replace('voiceTraceEnabled', 'voiceRoomJoined')
                    for i, value in enumerate([1, 'true', None])]
        messages, states = self.run_case(['C'] + requests + ['P 0', 'P 1', 'P 2'])
        self.assertEqual(self.room_requests, [])
        self.assertEqual(self.acks(messages), [('bad-' + str(i), False, 'BAD_PAYLOAD')
                                               for i in range(3)])
        self.assertEqual(states[-1][:3], (0, 0, 0))

    def test_default_disabled_and_only_one_reconnect_report(self):
        messages, states = self.run_case(['C', 'P 0', 'P 1', 'P 60000', 'D', 'C', 'P 60001'])
        self.assertEqual(self.actuals(messages), [False, False])
        self.assertTrue(all(s[:3] == (0, 0, 0) for s in states))
        self.assertEqual(set(messages[0]['body']), {'schemaVersion', 'ts', 'voiceTraceEnabled'})
        self.assertEqual(messages[0]['topic'], 'cubee/TEST-001/telemetry')
        self.assertEqual(messages[0]['body']['schemaVersion'], 1)

    def test_write_enable_disable_and_business_ack_order(self):
        messages, states = self.run_case(['C', command('on', True), 'P 0',
                                           command('off', False), 'P 1'])
        self.assertEqual(self.acks(messages), [('on', True, 'ACCEPTED'), ('on', True, 'DONE'),
                                               ('off', True, 'ACCEPTED'), ('off', True, 'DONE')])
        self.assertEqual(self.actuals(messages), [True, False])
        self.assertEqual(states[-1][:3], (0, 2, 2))
        self.assertTrue(all(isinstance(m['body']['ts'], int) for m in messages))

    def test_older_duplicate_survives_restart_without_reenabling_or_writing_nvs(self):
        messages, states = self.run_case(['C', command('on', True), 'P 0',
            command('off', False), 'P 1', 'R', 'C', 'P 2', command('on', True), 'P 3'])
        self.assertEqual(self.acks(messages)[-1], ('on', True, 'DONE'))
        self.assertEqual(len(self.acks(messages)), 6)
        self.assertEqual(self.actuals(messages), [True, False, False, False])
        self.assertEqual(states[-1][:3], (0, 2, 2))

    def test_same_request_with_different_value_is_rejected(self):
        messages, states = self.run_case(['C', command(), 'P 0', command(enabled=False), 'P 1'])
        self.assertEqual(self.acks(messages)[-1], ('req-1', False, 'BAD_PAYLOAD'))
        self.assertEqual(states[-1][:3], (1, 1, 1))

    def test_boolean_type_schema_and_unsupported_property(self):
        for value in (1, 0, 'true', 'false', None, {}, []):
            with self.subTest(value=value):
                messages, states = self.run_case(['C', command(enabled=value), 'P 0'])
                self.assertEqual(self.acks(messages), [('req-1', False, 'BAD_PAYLOAD')])
                self.assertEqual(states[-1][:3], (0, 0, 0))
        for field, value, code in [('schemaVersion', 1.5, 'BAD_PAYLOAD'),
                                   ('type', 'reboot', 'UNSUPPORTED_TYPE'),
                                   ('payload', {'identifier': 'other', 'value': True}, 'UNSUPPORTED_TYPE')]:
            body = json.loads(command()[2:])
            body[field] = value
            messages, states = self.run_case(['C', 'S '+json.dumps(body), 'P 0'])
            self.assertEqual(self.acks(messages), [('req-1', False, code)])
            self.assertEqual(states[-1][:3], (0, 0, 0))

    def test_malformed_oversized_duplicate_or_embedded_nul_is_not_applied(self):
        base = command()[2:]
        for body in (base+' false', base+' '*1024, base.replace('"req-1"', '"bad\\u0000id"'),
                     base.replace('"value": true', '"value":'+'['*100+'0'+']'*100),
                     base.replace('"value": true', '"value":true,"value":false'),
                     base.replace('"reqId": "req-1"', '"reqId":"req-1","reqId":"req-2"')):
            with self.subTest(body=body[:80]):
                messages, states = self.run_case(['C', 'S '+body, 'P 0'])
                self.assertFalse(any(a[2] == 'DONE' for a in self.acks(messages)))
                self.assertEqual(states[-1][:3], (0, 0, 0))

    def test_nvs_failures_return_error_and_do_not_claim_applied(self):
        for fault in ('open', 'set', 'commit'):
            with self.subTest(fault=fault):
                messages, states = self.run_case(['C', 'N '+fault, command(), 'P 0',
                                                  'N none', 'R', 'C', 'P 1'])
                self.assertEqual(self.acks(messages), [('req-1', True, 'ACCEPTED'),
                                                       ('req-1', False, 'INTERNAL_ERROR')])
                self.assertEqual(self.actuals(messages), [False, False])
                self.assertEqual(states[-1][0], 0)

    def test_read_failure_or_corrupt_storage_defaults_to_disabled(self):
        for action in ('N get', 'X'):
            messages, states = self.run_case(['C', command(), 'P 0', action, 'R', 'C', 'P 1'])
            self.assertEqual(self.actuals(messages), [True, False])
            self.assertEqual(states[-1][0], 0)

    def test_outbox_backpressure_before_acceptance_and_after_commit(self):
        # SDK 在收包时尝试接单。首次入队失败必须等待平台再次投递。
        messages, states = self.run_case(['C','Q 1',command(),'P 0',command(),'P 1'])
        self.assertEqual(states[3][1], 0)
        self.assertEqual(states[-1][:3], (1,1,1))
        self.assertEqual(self.acks(messages), [('req-1', True, 'ACCEPTED'), ('req-1', True, 'DONE')])
        for failed_send in (1,2):
            with self.subTest(failed_send=failed_send):
                messages, states = self.run_case(['C',command(),f'Q {failed_send}',
                    'P 0','P 999','P 1000','P 1001'])
                self.assertEqual(states[3][1],1)
                self.assertEqual(states[3][3],1000)
                self.assertEqual(states[4][3],1)
                self.assertEqual(states[-1][:3],(1,1,1))
                self.assertEqual(self.acks(messages), [('req-1', True, 'ACCEPTED'), ('req-1', True, 'DONE')])
                self.assertEqual(self.actuals(messages),[True])

    def test_pending_command_budget_and_busy_do_not_apply_rejected_command(self):
        messages, states = self.run_case(['C'] + [command(f'req-{i}', False) for i in range(4)] +
            [command('busy', True), 'P 0', 'P 1', 'P 2', 'P 3', 'P 4'])
        self.assertEqual(self.acks(messages)[4], ('busy', False, 'BUSY'))
        self.assertEqual(states[-1][:3], (0, 4, 4))
        self.assertEqual(len(self.acks(messages)), 9)

    def test_disconnected_command_waits_for_reconnect(self):
        messages, states = self.run_case([command(), 'P 0', 'C', 'P 1', 'D',
                                         command('off', False), 'P 2', 'C', 'P 3'])
        self.assertEqual(states[1][:3], (0, 0, 0))
        self.assertEqual(states[6][:3], (1, 1, 1))
        self.assertEqual(self.actuals(messages), [True, False])

    def test_long_escaped_request_id_is_preserved(self):
        req = '"\\' * 64
        messages, states = self.run_case(['C', command(req), 'P 0'])
        self.assertEqual(self.acks(messages), [(req, True, 'ACCEPTED'), (req, True, 'DONE')])
        self.assertEqual(states[-1][:3], (1, 1, 1))

    def test_mqtt_command_and_fragmented_command_reach_property_control(self):
        for mode in ('cmd', 'fragmented'):
            with self.subTest(mode=mode):
                messages, states = self.run_case(['C', f'I {mode}|'+command()[2:], 'P 0'])
                self.assertEqual(self.acks(messages), [('req-1', True, 'ACCEPTED'),
                                                       ('req-1', True, 'DONE')])
                self.assertEqual(states[-1][:3], (1, 1, 1))
                self.assertEqual(self.inboxes, [''])

    def test_mqtt_other_device_bad_fragment_and_oversize_never_apply(self):
        for mode, body in [('other', command()[2:]),
                           ('bad_offset', command()[2:]), ('cmd', command()[2:]+' '*1024)]:
            with self.subTest(mode=mode):
                messages, states = self.run_case(['C', f'I {mode}|'+body, 'P 0'])
                self.assertFalse(any(a[1] for a in self.acks(messages)))
                self.assertEqual(states[-1][:3], (0, 0, 0))

    def test_mqtt_response_slot_is_preserved_while_commands_are_processed(self):
        messages, states = self.run_case(['C', 'I resp|{"type":"startVoiceSession","schemaVersion":1,"ts":1,"reqId":"resp-1"}',
            'I fragmented|'+command()[2:], 'P 0', 'I resp|{"type":"startVoiceSession","schemaVersion":1,"ts":1,"reqId":"resp-2"}'])
        self.assertEqual(self.inboxes, ['{"type":"startVoiceSession","schemaVersion":1,"ts":1,"reqId":"resp-1"}'] * 3)
        self.assertEqual(states[-1][:3], (1, 1, 1))


if __name__ == '__main__':
    unittest.main()
