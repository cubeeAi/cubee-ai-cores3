"""编译生产版本报告模块，验证真实分块摘要输入、字段、启动身份与有界入队重试。"""
import hashlib
import json
import subprocess
import tempfile
import unittest
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
IMAGE = bytes(i % 251 for i in range(10003))


class CubeeVersionTelemetryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        cjson = ROOT / 'managed_components/espressif__cjson/cJSON'
        if not (cjson / 'cJSON.c').exists() or not Path('/usr/include/openssl/sha.h').exists():
            raise unittest.SkipTest('需要本机已有 cJSON 源码和 OpenSSL 开发库')
        headers = {
            'cubee_session.h': '''#include <cstdint>
struct cubee_session_t; struct cubee_device_t;
enum cubee_channel_t {CUBEE_CHANNEL_TELEMETRY};
enum cubee_status_t {CUBEE_OK,CUBEE_SEND_FAILED};''',
            'esp_log.h': '''#define ESP_LOGI(tag,...) ((void)(tag))
#define ESP_LOGW(tag,...) ((void)(tag))''',
            'esp_timer.h': '#include <cstdint>\nint64_t esp_timer_get_time();',
            'mbedtls/build_info.h': '#define MBEDTLS_VERSION_MAJOR 4',
        }
        sdk = ROOT / 'third_party/cubee-sdk/components/cubee_version'
        for name in ('esp_random', 'esp_app_desc', 'esp_partition', 'esp_ota_ops', 'esp_image_format',
                     'esp_secure_boot', 'esp_system', 'psa/crypto'):
            headers[name + '.h'] = '#include "host.h"'
        headers['host.h'] = r"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum {ESP_OK=0, ESP_IMAGE_VERIFY=1, PSA_SUCCESS=0, PSA_ALG_SHA_256=256};
typedef struct {char version[32], date[16], time[16]; uint8_t app_elf_sha256[32];} esp_app_desc_t;
typedef struct {uint32_t address,size; char label[17];} esp_partition_t;
typedef struct {uint32_t offset,size;} esp_partition_pos_t;
typedef struct {uint32_t image_len;} esp_image_metadata_t;
typedef enum {ESP_RST_UNKNOWN,ESP_RST_POWERON,ESP_RST_EXT,ESP_RST_SW,ESP_RST_PANIC,
ESP_RST_INT_WDT,ESP_RST_TASK_WDT,ESP_RST_WDT,ESP_RST_DEEPSLEEP,ESP_RST_BROWNOUT,ESP_RST_SDIO,
ESP_RST_USB,ESP_RST_JTAG,ESP_RST_EFUSE,ESP_RST_PWR_GLITCH,ESP_RST_CPU_LOCKUP} esp_reset_reason_t;
void esp_fill_random(void*,size_t);
const esp_app_desc_t* esp_app_get_description(void);
const esp_partition_t* esp_ota_get_running_partition(void);
int esp_ota_get_partition_description(const esp_partition_t*, esp_app_desc_t*);
int esp_image_verify(int,const esp_partition_pos_t*,esp_image_metadata_t*);
int esp_partition_read(const esp_partition_t*,size_t,void*,size_t);
bool esp_secure_boot_enabled(void);
esp_reset_reason_t esp_reset_reason(void);
typedef struct {size_t len; uint8_t data[10003];} psa_hash_operation_t;
#define PSA_HASH_OPERATION_INIT {0}
int psa_crypto_init(void);
int psa_hash_setup(psa_hash_operation_t*,int);
int psa_hash_update(psa_hash_operation_t*,const uint8_t*,size_t);
int psa_hash_finish(psa_hash_operation_t*,uint8_t*,size_t,size_t*);
int psa_hash_abort(psa_hash_operation_t*);
#ifdef __cplusplus
}
#endif
"""
        for name, content in headers.items():
            target = path / name
            target.parent.mkdir(exist_ok=True)
            target.write_text('#pragma once\n'+content+'\n')
        driver = path / 'driver.cc'
        driver.write_text(r'''
#include "version_telemetry.h"
#include <esp_app_desc.h>
#include <esp_ota_ops.h>
#include <esp_image_format.h>
#include <esp_system.h>
#include <psa/crypto.h>
#include <openssl/sha.h>
#include <algorithm>
#include <cassert>
#include <cstring>
#include <ctime>
#include <iostream>
#include <memory>
#include <string>
static time_t wall=1793450736;
static int64_t now_us;
static int metadata_reads,partition_reads,random_calls,hash_bytes,max_chunk,fail_enqueue;
static std::string fault;
extern "C" time_t time(time_t* value) noexcept {
    if(value) *value=wall;
    return wall;
}
int64_t esp_timer_get_time() { return now_us; }
void esp_fill_random(void* data,size_t size) {
    ++random_calls;
    memset(data,random_calls,size);
}
const esp_app_desc_t* esp_app_get_description() {
    static esp_app_desc_t desc=[] {
        esp_app_desc_t value{};
        strcpy(value.version,"2.5.2");
        for(int i=0;i<32;++i) value.app_elf_sha256[i]=i;
        return value;
    }();
    return &desc;
}
const esp_partition_t* esp_ota_get_running_partition() {
    static const esp_partition_t partition{131072,16384,"ota_0"};
    return fault=="partition" ? nullptr : &partition;
}
int esp_ota_get_partition_description(const esp_partition_t*, esp_app_desc_t* app) {
    *app=*esp_app_get_description();
    return ESP_OK;
}
int esp_image_verify(int mode,const esp_partition_pos_t* pos,esp_image_metadata_t* metadata) {
    assert(mode==ESP_IMAGE_VERIFY);
    ++metadata_reads;
    assert(pos->offset==131072 && pos->size==16384);
    metadata->image_len=fault=="oversize" ? 16385 : fault=="empty" ? 0 : 10003;
    return fault=="metadata" ? 2 : ESP_OK;
}
int esp_partition_read(const esp_partition_t*,size_t offset,void* data,size_t length) {
    ++partition_reads;
    max_chunk=std::max(max_chunk,static_cast<int>(length));
    assert(offset+length<=10003 && length<=4096);
    if(fault=="read") return 2;
    auto* bytes=static_cast<uint8_t*>(data);
    for(size_t i=0;i<length;++i) bytes[i]=(offset+i)%251;
    return ESP_OK;
}
bool esp_secure_boot_enabled() { return true; }
esp_reset_reason_t esp_reset_reason() { return ESP_RST_SW; }
int psa_crypto_init() { return fault=="init" ? 2 : PSA_SUCCESS; }
int psa_hash_setup(psa_hash_operation_t*,int algorithm) {
    assert(algorithm==PSA_ALG_SHA_256);
    return fault=="setup" ? 2 : PSA_SUCCESS;
}
int psa_hash_update(psa_hash_operation_t* operation,const uint8_t* data,size_t size) {
    hash_bytes+=size;
    assert(operation->len+size<=sizeof(operation->data));
    memcpy(operation->data+operation->len,data,size);
    operation->len+=size;
    return fault=="update" ? 2 : PSA_SUCCESS;
}
int psa_hash_finish(psa_hash_operation_t* operation,uint8_t* digest,size_t size,size_t* length) {
    assert(size==32);
    if(fault=="finish") return 2;
    SHA256(operation->data,operation->len,digest);
    *length=32;
    return PSA_SUCCESS;
}
int psa_hash_abort(psa_hash_operation_t* operation) { operation->len=0; return 0; }
cubee_status_t cubee::Send(uint64_t epoch, cubee_channel_t channel, const char* data,
                           int qos, uint64_t ticket) {
    assert(epoch==1 && channel==CUBEE_CHANNEL_TELEMETRY && !ticket);
    const auto len=std::string(data).size();
    assert(qos==1);
    const auto topic="cubee/TEST-001/telemetry";
    bool fail=fail_enqueue<0 || (fail_enqueue>0 && --fail_enqueue==0);
    std::cout<<"MSG|"<<!fail<<"|"<<topic<<"|"<<std::string(data,len)<<"\n";
    return fail ? CUBEE_SEND_FAILED : CUBEE_OK;
}
int main() {
    auto telemetry=std::make_unique<cubee::VersionTelemetry>();
    std::string line;
    while(std::getline(std::cin,line)) {
        if(line.empty()) continue;
        switch(line[0]) {
            case 'N': fault=line.substr(2); break;
            case 'I': telemetry->Initialize(); break;
            case 'C': telemetry->Connect(); break;
            case 'D': telemetry->Disconnect(); break;
            case 'R': telemetry=std::make_unique<cubee::VersionTelemetry>();
                      telemetry->Initialize(); break;
            case 'Q': fail_enqueue=std::stoi(line.substr(2)); break;
            case 'W': wall=std::stoll(line.substr(2)); break;
            case 'P': now_us=std::stoll(line.substr(2))*1000;
                      telemetry->Poll(1); break;
        }
        std::cout<<"STATE|"<<metadata_reads<<"|"<<partition_reads<<"|"<<random_calls<<"|"
                 <<hash_bytes<<"|"<<max_chunk<<"|"<<telemetry->NextDelayMs()<<"\n";
    }
}
''')
        subprocess.run(['gcc', '-std=c11', '-c', str(cjson / 'cJSON.c'), '-I', str(cjson),
                        '-o', str(path / 'cjson.o')], check=True, capture_output=True, text=True)
        # 使用 SDK 实际版本组件，硬件模拟只替代分区、时钟和 PSA 驱动。
        subprocess.run(['gcc', '-std=gnu11', '-I', str(path), '-I', str(cjson),
                        '-I', str(sdk / 'include'), '-c', str(sdk / 'src/version.c'),
                        '-o', str(path / 'version.o')], check=True)
        cls.program = path / 'version'
        build = subprocess.run(['g++', '-std=c++23', '-Wall', '-Wextra', '-Werror',
                                '-DCONFIG_IDF_TARGET_ESP32S3=1', '-I', str(path),
                                '-I', str(ROOT / 'main/cubee'), '-I', str(cjson),
                                '-I', str(sdk / 'include'), str(path / 'version.o'),
                                str(driver), str(ROOT / 'main/cubee/version_telemetry.cc'),
                                str(path / 'cjson.o'), '-lcrypto', '-o', str(cls.program)],
                               capture_output=True, text=True)
        if build.returncode:
            raise AssertionError(build.stderr)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_case(self, commands):
        run = subprocess.run([str(self.program)], input='\n'.join(commands), check=True,
                             capture_output=True, text=True)
        messages, states = [], []
        for line in run.stdout.splitlines():
            if line.startswith('STATE|'):
                states.append(tuple(map(int, line.split('|')[1:])))
            else:
                _, queued, topic, raw = line.split('|', 3)
                messages.append(dict(queued=bool(int(queued)), topic=topic, raw=raw,
                                     body=json.loads(raw)))
        return messages, states

    def test_complete_platform_contract_has_real_model_and_distinct_build_and_package_hash(self):
        messages, states = self.run_case(['I', 'C', 'P 0'])
        self.assertEqual(len(messages), 1)
        self.assertEqual(messages[0]['topic'], 'cubee/TEST-001/telemetry')
        body = messages[0]['body']
        self.assertEqual(set(body), {'schemaVersion', 'ts', 'versionInfo'})
        self.assertEqual(body['schemaVersion'], 1)
        info = body['versionInfo']
        self.assertEqual(set(info), {'schemaVersion', 'hardware', 'boot', 'modules', 'reportedAt'})
        self.assertEqual(info['schemaVersion'], 1)
        self.assertEqual(info['hardware'], {'model': 'CB-VRB-001', 'chipModel': 'ESP32-S3'})
        self.assertEqual(set(info['boot']), {'bootId', 'bootReason', 'appSlot', 'secureBoot'})
        self.assertEqual(info['boot']['bootReason'], 'SOFTWARE_RESET')
        self.assertEqual(info['boot']['appSlot'], 'ota_0')
        self.assertIs(info['boot']['secureBoot'], True)
        self.assertRegex(info['boot']['bootId'], r'^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$')
        self.assertEqual(info['modules'], [dict(moduleCode='MAIN', artifactType='FIRMWARE',
            version='2.5.2', buildId=bytes(range(32)).hex(), sha256=hashlib.sha256(IMAGE).hexdigest())])
        self.assertEqual(datetime.fromisoformat(info['reportedAt'].replace('Z', '+00:00')).timestamp(), body['ts'])
        self.assertEqual(states[-1], (1, 3, 1, 10003, 4096, 60000))

    def test_reconnect_and_background_recreation_keep_boot_id_and_read_image_once(self):
        messages, states = self.run_case(['I', 'C', 'P 0', 'P 10000', 'P 60000',
                                          'D', 'W 1793450737', 'R', 'C', 'P 60001'])
        self.assertEqual(len(messages), 2)
        self.assertEqual(messages[0]['body']['versionInfo']['boot'], messages[1]['body']['versionInfo']['boot'])
        self.assertNotEqual(messages[0]['body']['versionInfo']['reportedAt'], messages[1]['body']['versionInfo']['reportedAt'])
        self.assertEqual(states[-1][:5], (1, 3, 1, 10003, 4096))

    def test_outbox_retry_is_bounded_and_retains_original_time_and_body(self):
        messages, states = self.run_case(['I', 'C', 'Q 1', 'P 0', 'W 1793450740',
                                          'P 999', 'P 1000', 'P 1001'])
        self.assertEqual([m['queued'] for m in messages], [False, True])
        self.assertEqual(messages[0]['raw'], messages[1]['raw'])
        self.assertEqual(states[3][-1], 1000)
        self.assertEqual(states[5][-1], 1)
        self.assertEqual(states[-1][:5], (1, 3, 1, 10003, 4096))

    def test_disconnected_module_does_not_publish(self):
        messages, states = self.run_case(['I', 'P 0', 'C', 'D', 'P 1', 'C', 'P 2'])
        self.assertEqual(len(messages), 1)
        self.assertEqual(states[-1][:5], (1, 3, 1, 10003, 4096))

    def test_hash_or_partition_failure_omits_digest_without_inventing_other_metadata(self):
        for fault in ('partition', 'metadata', 'oversize', 'empty', 'read', 'init', 'setup', 'update', 'finish'):
            with self.subTest(fault=fault):
                messages, states = self.run_case(['N '+fault, 'I', 'C', 'P 0'])
                self.assertEqual(len(messages), 1)
                info = messages[0]['body']['versionInfo']
                self.assertNotIn('sha256', info['modules'][0])
                self.assertEqual(info['modules'][0]['version'], '2.5.2')
                if fault == 'partition':
                    self.assertNotIn('appSlot', info['boot'])
                    self.assertEqual(states[-1][:2], (0, 0))

    def test_invalid_wall_time_waits_until_real_utc_is_available(self):
        messages, states = self.run_case(['I', 'W 0', 'C', 'P 0', 'P 999',
                                          'W 1793450736', 'P 1000'])
        self.assertEqual(len(messages), 1)
        self.assertEqual(states[3][-1], 1000)
        self.assertEqual(messages[0]['body']['versionInfo']['reportedAt'], '2026-10-31T12:45:36Z')


if __name__ == '__main__':
    unittest.main()
