"""编译生产实时控制解析器；不把 ACK 或主机测试当作实机播放证据。"""
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NOW = 1793430000.25


def request(req='end-1', **fields):
    value = dict(schemaVersion=1, topic='cubee.voice.control.v1', type='session.end',
                 reqId=req, sessionId='session-1', deviceId='TEST-001', source='agent',
                 target='device', seq=1, ts=NOW, expiresAt=NOW+1.5,
                 payload=dict(reason='user_farewell', mode='immediate',
                              inputMessageId='input-1'))
    value.update(fields)
    return value


class VoiceSessionControlTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        directory = Path(cls.temp.name)
        cjson = ROOT/'managed_components/espressif__cjson/cJSON'
        if not (cjson/'cJSON.c').exists():
            raise unittest.SkipTest('需要现有 cJSON 组件源码')
        (directory/'driver.cc').write_text(r"""
#include "voice_session_control.h"
#include <cJSON.h>
#include <iostream>
#include <string>
int main(int argc,char** argv) {
    cubee::VoiceSessionControl control;
    control.Start("session-1", "TEST-001");
    std::string line;
    while (std::getline(std::cin, line)) {
        if(line=="STOP") { control.Stop(); continue; }
        if(line=="NEW") { control.Start("session-2", "TEST-001"); continue; }
        auto* root=cJSON_Parse(line.c_str());
        auto text=[root](const char* key) { return cJSON_GetObjectItem(root,key)->valuestring; };
        auto result=control.Handle(text("topic"),text("sender"),text("body"),
            cJSON_GetObjectItem(root,"now")->valuedouble,
            static_cast<int64_t>(cJSON_GetObjectItem(root,"mono")->valuedouble));
        if (argc > 1 && std::string(argv[1]) == "--interrupt-details") {
            std::string code="stale";
            int result=control.InterruptAck(text("sender"),text("body"),"agent-worker","int-1","speech-1",&code);
            std::cout << result << "|" << code << "\n";
        }
        else if (argc > 1 && std::string(argv[1]) == "--interrupt-ack")
            std::cout << control.InterruptAck(text("sender"),text("body"),"agent-worker","int-1","speech-1") << "\n";
        else if (argc > 1 && std::string(argv[1]) == "--interruptions")
            std::cout << result.output_interrupted << "\n";
        else if (argc > 1)
            std::cout << result.output_id << "|" << result.output_started << "|" << result.output_ended << "\n";
        else
            std::cout << (result.end_session ? "1|" : "0|") << result.ack << "\n";
        cJSON_Delete(root);
    }
}
""", encoding='utf-8')
        subprocess.run(['gcc', '-c', str(cjson/'cJSON.c'), '-I', str(cjson), '-o', str(directory/'cjson.o')], check=True)
        cls.binary = directory/'control'
        subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-I', str(ROOT/'main/cubee'), '-I', str(cjson),
                        str(directory/'driver.cc'), str(ROOT/'main/cubee/voice_session_control.cc'),
                        str(directory/'cjson.o'), '-o', str(cls.binary)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def message(self, body=None, sender='agent-worker', topic='cubee.voice.control.v1',
                now=NOW, mono=0):
        return json.dumps(dict(topic=topic, sender=sender, now=now, mono=mono,
                               body=body if isinstance(body, str) else json.dumps(body or request())))

    def run_messages(self, *messages):
        out = subprocess.run([str(self.binary)], input='\n'.join(messages)+'\n',
                             text=True, capture_output=True, check=True).stdout
        result = []
        for line in out.splitlines():
            end, ack = line.split('|', 1)
            result.append((end == '1', json.loads(ack) if ack else None))
        return result

    def code(self, body, expected, **kwargs):
        end, ack = self.run_messages(self.message(body, **kwargs))[0]
        self.assertEqual(ack['payload']['code'], expected)
        self.assertIs(ack['payload']['ok'], expected == 'ACCEPTED')
        self.assertEqual(end, expected == 'ACCEPTED')
        return ack

    def test_immediate_ack_contract(self):
        ack = self.code(request(), 'ACCEPTED')
        self.assertEqual(ack['ackOf'], 'end-1')
        self.assertNotEqual(ack['reqId'], ack['ackOf'])
        self.assertEqual(ack['sessionId'], 'session-1')
        self.assertEqual(ack['source'], 'device')
        self.assertEqual(ack['target'], 'agent')
        self.assertEqual(ack['payload']['inputMessageId'], 'input-1')
        self.assertNotIn('outputTurnId', ack['payload'])

    def test_interrupt_ack_matches_sender_session_request_and_output(self):
        """ACK 只收口本次匹配请求，不能凭旧别名或错误来源确认。"""
        ack=dict(schemaVersion=1,topic='cubee.voice.control.v1',type='ack',ackOf='int-1',
            sessionId='session-1',deviceId='TEST-001',source='agent',target='device',
            payload=dict(ok=True,code='ACCEPTED',outputSegmentId='speech-1'))
        values=[ack,dict(ack,sessionId='old'),dict(ack,ackOf='old'),
            dict(ack,payload=dict(ok=True,code='ACCEPTED',outputSegmentId='other')),
            dict(ack,payload=dict(ok=False,code='BUSY',outputSegmentId='speech-1'))]
        result=subprocess.run([str(self.binary),'--interrupt-ack'],input='\n'.join(self.message(value) for value in values)+'\n',
            capture_output=True,text=True,check=True).stdout.splitlines()
        self.assertEqual(result,['1','0','0','0','-1'])

    def test_interrupt_diagnostics_only_export_safe_matching_codes(self):
        """诊断不记录自由文本，错误来源不输出此前请求的枚举。"""
        ack=dict(schemaVersion=1,topic='cubee.voice.control.v1',type='ack',ackOf='int-1',
            sessionId='session-1',deviceId='TEST-001',source='agent',target='device',
            payload=dict(ok=False,code='OUTPUT_MISMATCH',outputSegmentId='speech-1'))
        values=[ack,dict(ack,payload=dict(ok=False,code='private text\n',outputSegmentId='speech-1')),
                dict(ack,sessionId='old')]
        result=subprocess.run([str(self.binary),'--interrupt-details'],
            input='\n'.join(self.message(value) for value in values)+'\n',
            capture_output=True,text=True,check=True).stdout.splitlines()
        self.assertEqual(result,['-1|OUTPUT_MISMATCH','-1|UNKNOWN','0|'])

    def test_untrusted_or_mismatched_source_dropped(self):
        for sender in ('user:123', 'device:TEST-001', 'agent:', 'server-worker'):
            with self.subTest(sender=sender):
                self.assertEqual(self.run_messages(self.message(sender=sender)), [(False, None)])

    def test_server_sender(self):
        self.code(request(source='server'), 'ACCEPTED', sender='server:control')

    def test_old_session_and_wrong_device(self):
        for key in ('sessionId', 'deviceId'):
            self.code(request(**{key:'other'}), 'SESSION_MISMATCH')

    def test_fractional_expiry(self):
        self.code(request(expiresAt=NOW+0.1), 'ACCEPTED', now=NOW+0.099)
        self.code(request(expiresAt=NOW+0.1), 'EXPIRED', now=NOW+0.1)

    def test_duplicate_returns_original_after_expiry(self):
        first, second = self.run_messages(self.message(), self.message(now=NOW+2, mono=2000))
        self.assertEqual(first, second)

    def test_reordered_json_duplicate(self):
        first, second = self.run_messages(self.message(), self.message(dict(reversed(list(request().items())))))
        self.assertEqual(first, second)

    def test_changed_duplicate_rejected(self):
        values = self.run_messages(self.message(), self.message(request(seq=2)))
        self.assertEqual(values[1][1]['payload']['code'], 'BAD_PAYLOAD')
        self.assertFalse(values[1][0])

    def test_drain_is_explicitly_unavailable(self):
        payload = dict(reason='user_farewell', mode='drain', outputSegmentId='speech-1')
        self.code(request(payload=payload), 'DRAIN_UNAVAILABLE')

    def test_bad_mode_reason_and_correlations(self):
        for payload in (dict(reason='bye', mode='immediate'), dict(reason='error', mode='other'),
                        dict(reason='error', mode='drain'),
                        dict(reason='error', mode='immediate', outputTurnId='input-1'),
                        dict(reason='error', inputMessageId='input-1'),
                        dict(reason='error', mode='immediate', inputMessageId=1),
                        dict(reason='error', mode='immediate', inputMessageId='')):
            with self.subTest(payload=payload): self.code(request(payload=payload), 'BAD_PAYLOAD')

    def test_reqid_byte_limits(self):
        self.code(request(req='x'*39), 'ACCEPTED')
        for req in ('', 'x'*40, '中'*14):
            self.assertEqual(self.run_messages(self.message(request(req=req))), [(False, None)])

    def test_output_id_byte_limit(self):
        self.code(request(payload=dict(reason='error', mode='immediate', inputMessageId='中'*34)), 'BAD_PAYLOAD')

    def test_bad_numeric_contracts(self):
        for fields in (dict(ts='1'), dict(expiresAt='2'), dict(expiresAt=NOW-1),
                       dict(ts=NOW*1000, expiresAt=(NOW+1)*1000), dict(seq=1.5), dict(seq=-1)):
            self.code(request(**fields), 'BAD_PAYLOAD')

    def test_unknown_type_has_failure_ack(self):
        self.code(request(type='light.set'), 'UNSUPPORTED_TYPE')

    def test_output_facts_never_complete_or_end(self):
        for kind in ('output.intent', 'output.ended'):
            self.assertEqual(self.run_messages(self.message(request(type=kind))), [(False, None)])

    def test_output_facts_validate_identity_and_sequence_without_action_ack(self):
        intent = request(type='output.intent', payload=dict(outputSegmentId='speech'))
        intent.pop('reqId')
        intent.pop('expiresAt')
        ended = dict(intent, type='output.ended', seq=2,
                     payload=dict(outputSegmentId='speech', status='completed'))
        invalid = [dict(intent, sessionId='old'), dict(intent, seq=True),
                   dict(intent, seq=1.5), dict(intent, source='server'),
                   dict(intent, payload=dict(outputSegmentId='中'*34))]
        messages = [self.message(value) for value in invalid]
        messages += [self.message(intent), self.message(intent), self.message(ended)]
        out = subprocess.run([str(self.binary), '--facts'], input='\n'.join(messages)+'\n',
                             capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertEqual(out, ['|0|0']*len(invalid)+['speech|1|0', '|0|0', 'speech|0|1'])
        self.assertEqual(self.run_messages(self.message(intent), self.message(ended)),
                         [(False, None), (False, None)])

    def test_interruption_only_cancels_matching_active_output(self):
        """旧输出、旧会话、错误发送者和重复包都不能取消当前输出。"""
        def fact(kind, output, seq, status=None):
            payload = dict(outputSegmentId=output)
            if status:
                payload['status'] = status
            return request(type=kind, seq=seq, payload=payload)

        values = [fact('output.intent', 'old', 1), fact('output.intent', 'new', 2),
                  fact('output.ended', 'old', 3, 'interrupted'),
                  dict(fact('output.ended', 'new', 4, 'interrupted'), sessionId='stale'),
                  fact('output.ended', 'new', 5, 'interrupted'),
                  fact('output.ended', 'new', 6, 'interrupted'),
                  fact('output.intent', 'next', 7),
                  fact('output.ended', 'next', 8, 'completed')]
        out = subprocess.run([str(self.binary), '--interruptions'],
                             input='\n'.join(self.message(value) for value in values)+'\n',
                             capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertEqual(out, ['0', '0', '0', '0', '1', '0', '0', '0'])

    def test_output_sequences_do_not_block_immediate_session_end(self):
        intent = request(type='output.intent', seq=99, payload=dict(outputSegmentId='speech'))
        result = self.run_messages(self.message(intent), self.message(request(seq=1)))
        self.assertEqual(result[0], (False, None))
        self.assertTrue(result[1][0])

    def test_invalid_topic_version_target_and_json(self):
        for body in (request(topic='other'), request(schemaVersion=2), request(target='agent'),
                     json.dumps(request())+' trailing', '{bad}',
                     json.dumps(request())[:-1]+',"source":"agent"}', '{"x":"'+'x'*1024+'"}'):
            self.assertEqual(self.run_messages(self.message(body)), [(False, None)])
        self.assertEqual(self.run_messages(self.message(topic='other')), [(False, None)])

    def test_bounded_cache(self):
        messages = [self.message(request(req=str(i), type='light.set', seq=i)) for i in range(9)]
        results = self.run_messages(*messages)
        self.assertTrue(all(ack['payload']['code']=='UNSUPPORTED_TYPE' for _,ack in results[:8]))
        self.assertEqual(results[8][1]['payload']['code'], 'BUSY')

    def test_switch_and_stop_clear_old_execution(self):
        results = self.run_messages(self.message(), 'NEW', self.message(), 'STOP', self.message())
        self.assertEqual(results[1][1]['payload']['code'], 'SESSION_MISMATCH')
        self.assertEqual(results[2], (False, None))


if __name__ == '__main__':
    unittest.main()
