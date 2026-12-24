"""编译生产解析器，验证设备身份、有效期和协议拒绝路径；不连接真实平台。"""
import copy
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class CubeeVoiceConnectionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        cjson = ROOT / "managed_components/espressif__cjson/cJSON"
        if not (cjson / "cJSON.c").exists():
            raise unittest.SkipTest("需要本机已有 cJSON 组件源码")
        driver = path / "driver.cc"
        driver.write_text(r"""
#include "voice_connection.h"
#include "internal.hpp"
#include <cstring>
#include <iostream>
#include <iterator>
int main(int argc,char** argv) {
    std::string input((std::istreambuf_iterator<char>(std::cin)), {});
    cubee::VoiceConnection result;
    result.session_id = "unchanged";
    cubee::Message message;
    message.size = input.size();
    message.bytes.reset(new char[message.size + 1]);
    std::memcpy(message.bytes.get(), input.c_str(), message.size + 1);
    auto status = cubee::ResponseResult::kInvalid;
    if (message.size <= CUBEE_MESSAGE_BYTES && cubee::parse(message, false) == CUBEE_OK)
        status = cubee::ParseVoiceConnection(message.view, "TEST-001", "req-001", 1792767600, result);
    if(argc>1 && std::string(argv[1])=="--interaction") {
        std::cout << static_cast<int>(status) << "|" << result.full_duplex << "|" << result.speech_interrupt
                  << "|" << result.touch_interrupt;
        return 0;
    }
    std::cout << static_cast<int>(status) << "|" << result.session_id << "|"
              << result.identity_version << "|" << result.expires_epoch;
}
""")
        subprocess.run(["gcc", "-std=c11", "-c", str(cjson / "cJSON.c"), "-I", str(cjson),
                        "-o", str(path / "cjson.o")], check=True, capture_output=True, text=True)
        sdk = ROOT / "third_party/cubee-sdk/components/cubee_device"
        cls.program = path / "parse"
        subprocess.run(["g++", "-std=c++23", "-Wall", "-Wextra", "-Werror",
                        "-I", str(sdk / "include"), "-I", str(sdk / "src/core"), str(sdk / "src/core/protocol.cpp"),
                        "-I", str(ROOT / "main/cubee"), "-I", str(cjson), str(driver),
                        str(ROOT / "main/cubee/voice_connection.cc"), str(path / "cjson.o"),
                        "-o", str(cls.program)], check=True, capture_output=True, text=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def setUp(self):
        self.response = {
            "schemaVersion": 1, "ts": 1792767600, "reqId": "req-001", "type": "startVoiceSession",
            "ok": True, "code": "DONE",
            "payload": {"sessionId": "vs_test", "room": "default/TEST-001/vs_test",
                "livekitUrl": "wss://livekit.example.invalid", "token": "test-token",
                "identity": "device:TEST-001", "expiresAt": "2026-10-23T16:00:00.123456789Z",
                "prepared": False, "scope": "USER_CONFIRMED",
                "identityVersion": "9223372036854775807",
                "capabilityRevision": "1", "interaction": {"duplexMode":"FULL_DUPLEX", "interruptSources":["SPEECH","TOUCH"]},
                "webrtc": {"publishAudio": True, "subscribeAudio": True,
                           "publishData": True, "subscribeData": True}}
        }

    def parse(self, value=None):
        raw = value if isinstance(value, str) else json.dumps(self.response if value is None else value)
        output = subprocess.run([str(self.program)], input=raw, text=True,
                                capture_output=True, check=True).stdout.split("|")
        return int(output[0]), output[1:]

    def assert_invalid(self):
        status, data = self.parse()
        self.assertEqual(status, 2)
        self.assertEqual(data[0], "unchanged")

    def test_valid_response_preserves_long_and_fractional_instant(self):
        status, data = self.parse()
        self.assertEqual(status, 3)
        self.assertEqual(data, ["vs_test", "9223372036854775807", "1792771200"])

    def test_interaction_snapshot_is_required_and_never_defaults_to_full(self):
        """旧包、未知模式、半双工语音插话及未接入的物理按键都拒绝入房。"""
        original=copy.deepcopy(self.response)
        for interaction in (None, dict(duplexMode='OTHER',interruptSources=[]),
                dict(duplexMode='HALF_DUPLEX',interruptSources=['SPEECH']),
                dict(duplexMode='FULL_DUPLEX',interruptSources=['BUTTON']),
                dict(duplexMode='FULL_DUPLEX',interruptSources=['TOUCH','TOUCH'])):
            self.response=copy.deepcopy(original)
            if interaction is None: self.response['payload'].pop('interaction')
            else: self.response['payload']['interaction']=interaction
            self.assert_invalid()
        self.response=copy.deepcopy(original)
        self.response['payload']['interaction']=dict(duplexMode='HALF_DUPLEX',interruptSources=['TOUCH'])
        result=subprocess.run([str(self.program),'--interaction'],input=json.dumps(self.response),text=True,capture_output=True,check=True)
        self.assertEqual(result.stdout,'3|0|0|1')

    def test_unrelated_request_is_ignored(self):
        self.response["reqId"] = "another-request"
        self.assertEqual(self.parse()[0], 0)

    def test_business_rejection_is_distinct(self):
        self.response["ok"] = False
        self.response.pop("payload")
        self.assertEqual(self.parse()[0], 1)

    def test_other_device_and_mismatched_room_are_rejected(self):
        for key, value in (("identity", "user:123"), ("identity", "device:OTHER"),
                           ("room", "default/OTHER/vs_test"), ("sessionId", "pr_test")):
            with self.subTest(key=key, value=value):
                original = self.response["payload"][key]
                self.response["payload"][key] = value
                self.assert_invalid()
                self.response["payload"][key] = original

    def test_expired_or_invalid_date_is_rejected(self):
        for value in ("2026-10-23T15:00:05Z", "2026-02-30T16:00:00Z",
                      "2026-10-23T16:00:00+00:00", "2026-10-23T16:00:00.Z",
                      "2026-10-23T16:00:60Z"):
            with self.subTest(value=value):
                self.response["payload"]["expiresAt"] = value
                self.assert_invalid()

    def test_identity_version_requires_exact_positive_long_string(self):
        for value in (1, "0", "-1", "01", "+1", "9223372036854775808"):
            with self.subTest(value=value):
                self.response["payload"]["identityVersion"] = value
                self.assert_invalid()

    def test_scope_prewarm_and_missing_token_are_rejected(self):
        for key, value in (("scope", "DEVICE_RESTRICTED"), ("scope", "UNKNOWN"),
                           ("prepared", True), ("token", "")):
            original = self.response["payload"][key]
            self.response["payload"][key] = value
            self.assert_invalid()
            self.response["payload"][key] = original

    def test_cleartext_or_credential_url_is_rejected(self):
        for value in ("ws://host", "wss://", "wss://secret@host"):
            self.response["payload"]["livekitUrl"] = value
            self.assert_invalid()

    def test_capabilities_are_required_booleans(self):
        self.response["payload"]["webrtc"]["publishData"] = 1
        self.assert_invalid()

    def test_malformed_duplicate_oversized_or_trailing_json_is_rejected(self):
        base = json.dumps(self.response)
        for value in (base + " false", '{"reqId":"a","reqId":"b"}', "x"*8193,
                      base.replace('"test-token"', '"test-token\u0000hidden"')):
            with self.subTest(value=value[:30]):
                self.assertEqual(self.parse(value)[0], 2)

    def test_envelope_schema_and_done_code_are_checked(self):
        for key, value in (("schemaVersion", 1.5), ("schemaVersion", "1"), ("code", "QUEUED")):
            original = self.response[key]
            self.response[key] = value
            self.assert_invalid()
            self.response[key] = original


if __name__ == "__main__":
    unittest.main()
