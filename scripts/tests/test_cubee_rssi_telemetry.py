"""编译真实 RSSI 遥测模块，用主机替身验证时序、报文和有界失败恢复。"""
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class CubeeRssiTelemetryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        (path / 'mqtt_client.h').write_text('''#pragma once
typedef void* esp_mqtt_client_handle_t;
int esp_mqtt_client_enqueue(esp_mqtt_client_handle_t,const char*,const char*,int,int,int,bool);
''')
        (path / 'esp_log.h').write_text('''#pragma once
#define ESP_LOGI(tag,...) ((void)(tag))
#define ESP_LOGW(tag,...) ((void)(tag))
''')
        (path / 'esp_timer.h').write_text('#pragma once\n#include <cstdint>\nint64_t esp_timer_get_time();\n')
        (path / 'esp_random.h').write_text('#pragma once\n#include <cstdint>\nuint32_t esp_random();\n')
        (path / 'esp_wifi.h').write_text('''#pragma once
#include <cstdint>
#define ESP_OK 0
struct wifi_ap_record_t { int8_t rssi; };
int esp_wifi_sta_get_ap_info(wifi_ap_record_t*);
''')
        driver = path / 'driver.cc'
        driver.write_text(r'''
#include "rssi_telemetry.h"
#include <esp_wifi.h>
#include <cassert>
#include <iostream>
#include <string>
static int64_t now_us;
static uint32_t random_value;
static int wifi_result, rssi, enqueue_result, reads, attempts;
int64_t esp_timer_get_time() { return now_us; }
uint32_t esp_random() { return random_value; }
int esp_wifi_sta_get_ap_info(wifi_ap_record_t* ap) {
    ++reads;
    ap->rssi = rssi;
    return wifi_result;
}
int esp_mqtt_client_enqueue(void* client, const char* topic, const char* data,
                            int len, int qos, int retain, bool store) {
    assert(client == reinterpret_cast<void*>(1));
    assert(std::string(topic) == "cubee/TEST-001/telemetry");
    assert(qos == 0 && retain == 0 && store);
    ++attempts;
    std::cout << "message " << std::string(data, len) << "\n";
    return enqueue_result;
}
int main() {
    cubee::RssiTelemetry telemetry;
    char command;
    int64_t now_ms;
    while (std::cin >> command >> now_ms >> random_value >> rssi >> wifi_result >> enqueue_result) {
        now_us = now_ms * 1000;
        if (command == 'C') telemetry.Connect(reinterpret_cast<void*>(1), "TEST-001");
        else if (command == 'D') telemetry.Disconnect();
        else if (command == 'T') telemetry.SetVoiceTraceEnabled(rssi != 0);
        else if (command == 'J') telemetry.SetVoiceRoomJoined(rssi != 0);
        else if (command == 'V') telemetry.SetSpeakerVolume(rssi);
        else telemetry.Poll();
        std::cout << "state " << reads << " " << attempts << " " << telemetry.NextDelayMs() << "\n";
    }
}
''')
        cls.program = path / 'telemetry'
        subprocess.run(['g++', '-std=c++23', '-Wall', '-Wextra', '-Werror',
                        '-I', str(path), '-I', str(ROOT / 'main/cubee'),
                        str(driver), str(ROOT / 'main/cubee/rssi_telemetry.cc'),
                        '-o', str(cls.program)], check=True, capture_output=True, text=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_case(self, commands):
        result = subprocess.run([str(self.program)], input='\n'.join(commands),
                                check=True, text=True, capture_output=True)
        messages, states = [], []
        for line in result.stdout.splitlines():
            if line.startswith('message '):
                messages.append(json.loads(line[8:]))
            else:
                states.append(tuple(map(int, line.split()[1:])))
        return messages, states


    def test_speaker_volume_is_in_full_snapshot_without_extra_sampling(self):
        messages, states = self.run_case([
            'V 0 0 85 0 0', 'C 0 60000 -55 0 0', 'P 0 0 -55 0 0',
            'V 100 0 0 0 0', 'P 100 0 -55 0 0', 'P 60000 0 -55 0 0'])
        self.assertEqual(len(messages), 1)
        self.assertEqual(messages[0]['speakerVolume'], 0)
        self.assertEqual(states[-1][0], 2)

    def test_speaker_volume_full_snapshot_restores_after_reconnect(self):
        messages, _ = self.run_case([
            'V 0 0 100 0 0', 'C 0 0 -55 1 0', 'P 0 0 -55 1 0',
            'D 1 0 -55 1 0', 'C 1000 0 -55 1 0', 'P 1000 0 -55 1 0'])
        self.assertEqual([m['speakerVolume'] for m in messages], [100, 100])

    def test_room_change_is_immediate_and_delta_does_not_reset_first_full(self):
        messages, _ = self.run_case([
            'J 0 0 0 0 0', 'T 0 0 0 0 0', 'C 0 60000 -55 0 0',
            'P 0 0 -55 0 0', 'J 100 0 1 0 0', 'P 100 0 -55 0 0',
            'P 59999 0 -55 0 0', 'P 60000 0 -55 0 0'])
        self.assertEqual(set(messages[0]), {'schemaVersion', 'ts', 'voiceRoomJoined'})
        self.assertIs(messages[0]['voiceRoomJoined'], True)
        self.assertEqual(set(messages[1]), {'schemaVersion', 'ts', 'voiceRoomJoined',
                                           'voiceTraceEnabled', 'rssi'})

    def test_room_false_is_explicit_and_repeat_has_no_delta(self):
        messages, _ = self.run_case([
            'J 0 0 0 0 0', 'C 0 60000 -55 0 0', 'P 0 0 -55 0 0',
            'J 10 0 1 0 0', 'P 10 0 -55 0 0',
            'J 20 0 1 0 0', 'P 20 0 -55 0 0',
            'J 30 0 0 0 0', 'P 30 0 -55 0 0'])
        self.assertEqual([m['voiceRoomJoined'] for m in messages], [True, False])
        self.assertTrue(all(set(m)=={'schemaVersion','ts','voiceRoomJoined'} for m in messages))

    def test_room_recovery_only_current_snapshot_after_new_jitter(self):
        messages, _ = self.run_case([
            'J 0 0 0 0 0', 'C 0 0 -55 0 0', 'P 0 0 -55 0 0',
            'D 10 0 -55 0 0', 'J 100 0 1 0 0', 'J 200 0 0 0 0',
            'J 300 0 1 0 0', 'C 1000 60000 -55 0 0', 'P 1000 0 -55 0 0',
            'P 60999 0 -55 0 0', 'P 61000 0 -55 0 0'])
        self.assertEqual([m['voiceRoomJoined'] for m in messages], [False, True])

    def test_room_failure_coalesces_latest_value_and_retry_is_bounded(self):
        messages, states = self.run_case([
            'J 0 0 0 0 0', 'C 0 60000 -55 0 0', 'P 0 0 -55 0 0',
            'J 10 0 1 0 0', 'P 10 0 -55 0 -1',
            'P 999 0 -55 0 -1', 'J 1000 0 0 0 0', 'P 1000 0 -55 0 0'])
        self.assertEqual([m['voiceRoomJoined'] for m in messages], [True, False])
        self.assertEqual(states[4][2], 1000)

    def test_sample_once_per_ten_seconds_and_random_first_full(self):
        messages, states = self.run_case([
            'C 0 60000 -55 0 0', 'P 0 0 -55 0 0', 'P 9999 0 -60 0 0',
            'P 10000 0 -55 0 0', 'P 59999 0 -55 0 0', 'P 60000 0 -55 0 0'])
        self.assertEqual([s[0] for s in states], [0, 1, 1, 2, 3, 3])
        self.assertEqual([m['rssi'] for m in messages], [-55])
        self.assertEqual(states[-2][2], 1)

    def test_delta_before_first_full_and_delta_does_not_delay_full(self):
        messages, states = self.run_case([
            'C 0 55000 -55 0 0', 'P 0 0 -55 0 0', 'P 10000 0 -60 0 0',
            'P 20000 0 -60 0 0', 'P 50000 0 -61 0 0', 'P 55000 0 -61 0 0',
            'P 102999 0 -61 0 0', 'P 103000 0 -61 0 0'])
        self.assertEqual([m['rssi'] for m in messages], [-60, -61, -61, -61])
        self.assertEqual([s[1] for s in states], [0, 0, 1, 1, 2, 3, 3, 4])

    def test_full_period_upper_boundary_and_wire_contract(self):
        messages, states = self.run_case([
            'C 0 0 -127 0 0', 'P 0 24000 -127 0 0',
            'P 71999 0 -127 0 0', 'P 72000 0 -127 0 0'])
        self.assertEqual([s[1] for s in states], [0, 1, 1, 2])
        self.assertEqual(set(messages[0]), {'schemaVersion', 'ts', 'rssi'})
        self.assertEqual(messages[0]['schemaVersion'], 1)
        self.assertIsInstance(messages[0]['rssi'], int)
        self.assertEqual(messages[0]['rssi'], -127)
        self.assertLess(abs(messages[0]['ts'] - __import__('time').time()), 5)

    def test_wifi_failure_omits_invalid_value_and_recovery_uses_current_sample(self):
        messages, states = self.run_case([
            'C 0 0 -55 1 0', 'P 0 0 0 1 0', 'P 9999 0 0 1 0',
            'P 10000 0 -62 0 0', 'P 20000 0 0 1 0', 'P 58000 0 0 1 0',
            'P 68000 0 -70 0 0'])
        self.assertEqual([m['rssi'] for m in messages], [-62, -70])
        self.assertEqual(states[1][2], 10000)

    def test_queue_failure_has_bounded_retry_and_keeps_latest_value(self):
        messages, states = self.run_case([
            'C 0 0 -55 0 0', 'P 0 0 -55 0 -2', 'P 1 0 -55 0 -2',
            'P 9999 0 -55 0 -2', 'P 10000 0 -65 0 0',
            'P 57999 0 -65 0 0', 'P 58000 0 -65 0 0'])
        self.assertEqual([s[1] for s in states], [0, 1, 1, 1, 2, 2, 3])
        self.assertEqual([m['rssi'] for m in messages], [-55, -65, -65])
        self.assertEqual(states[1][2], 10000)

    def test_reconnect_resets_first_timer_and_does_not_replay_offline_samples(self):
        messages, states = self.run_case([
            'C 0 0 -55 0 0', 'P 0 0 -55 0 0', 'D 1000 0 -55 0 0',
            'P 20000 0 -90 0 0', 'C 30000 60000 -60 0 0',
            'P 30000 0 -60 0 0', 'P 89999 0 -60 0 0', 'P 90000 0 -60 0 0'])
        self.assertEqual([m['rssi'] for m in messages], [-55, -60])
        self.assertEqual(states[2][:2], states[3][:2])
        self.assertEqual(states[5][1], 1)

    def test_successful_full_does_not_postpone_next_sample_delta(self):
        messages, states = self.run_case([
            'C 0 55000 -55 0 0', 'P 0 0 -55 0 0', 'P 50000 0 -55 0 0',
            'P 55000 0 -55 0 0', 'P 60000 0 -65 0 0'])
        self.assertEqual([m['rssi'] for m in messages], [-55, -65])
        self.assertEqual(states[-1][1], 2)

    def test_full_snapshot_has_trace_value_but_rssi_delta_stays_minimal(self):
        messages, states = self.run_case([
            'C 0 55000 -55 0 0', 'T 0 0 0 0 0', 'P 0 0 -55 0 0',
            'P 10000 0 -60 0 0', 'T 10001 0 1 0 0',
            'P 55000 0 -60 0 0', 'P 65000 0 -61 0 0'])
        self.assertEqual([m['rssi'] for m in messages], [-60, -60, -61])
        self.assertNotIn('voiceTraceEnabled', messages[0])
        self.assertIs(messages[1]['voiceTraceEnabled'], True)
        self.assertNotIn('voiceTraceEnabled', messages[2])
        self.assertEqual(states[-1][1], 3)

    def test_full_trace_value_is_reported_when_rssi_is_unavailable(self):
        messages, states = self.run_case([
            'C 0 5000 -55 1 0', 'T 0 0 0 0 0', 'P 0 0 -55 1 0',
            'P 5000 0 -55 1 0', 'P 10000 0 -62 0 0', 'P 53000 0 -62 0 0'])
        self.assertEqual(states[2][2], 5000)
        self.assertIs(messages[0]['voiceTraceEnabled'], False)
        self.assertNotIn('rssi', messages[0])
        self.assertEqual(messages[1]['rssi'], -62)
        self.assertIs(messages[1]['voiceTraceEnabled'], False)


if __name__ == '__main__':
    unittest.main()
