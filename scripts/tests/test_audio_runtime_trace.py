"""编译实际计时代理与调度器，验证透明转发、关闭观测及跨房间复用。"""
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class AudioRuntimeTraceTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        (path / 'freertos').mkdir()
        (path / 'common.h').write_text(r'''
#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <string>
using esp_audio_err_t = int;
constexpr int ESP_AUDIO_ERR_OK=0, ESP_AUDIO_TYPE_OPUS=1;
struct esp_audio_enc_in_frame_t { int value; };
struct esp_audio_enc_out_frame_t { int value; };
struct esp_audio_dec_in_raw_t { int value; };
struct esp_audio_dec_out_frame_t { int value; };
struct esp_audio_dec_info_t {};
struct esp_audio_enc_ops_t {
    int (*open)(void*,uint32_t,void**);
    int (*process)(void*,esp_audio_enc_in_frame_t*,esp_audio_enc_out_frame_t*);
    void (*close)(void*);
};
struct esp_audio_dec_ops_t {
    int (*decode)(void*,esp_audio_dec_in_raw_t*,esp_audio_dec_out_frame_t*,esp_audio_dec_info_t*);
    void (*close)(void*);
};
struct esp_opus_enc_config_t {
    int sample_rate,channel,frame_duration,application_mode,complexity,bitrate;
    bool enable_fec,enable_dtx,enable_vbr;
};
const esp_audio_enc_ops_t* esp_audio_enc_get_ops(int);
const esp_audio_dec_ops_t* esp_audio_dec_get_ops(int);
int esp_audio_enc_register(int,const esp_audio_enc_ops_t*);
int esp_audio_dec_register(int,const esp_audio_dec_ops_t*);
int64_t esp_timer_get_time();
constexpr int MALLOC_CAP_INTERNAL=1;
inline unsigned heap_caps_get_free_size(int) { return 50000; }
inline unsigned heap_caps_get_minimum_free_size(int) { return 40000; }
inline unsigned heap_caps_get_largest_free_block(int) { return 30000; }
using UBaseType_t=unsigned;
using configRUN_TIME_COUNTER_TYPE=uint32_t;
constexpr int pdFALSE=0,eInvalid=0;
struct TaskStatus_t { unsigned xTaskNumber,ulRunTimeCounter,uxCurrentPriority; };
inline void* xTaskGetHandle(const char*) { return nullptr; }
inline void vTaskGetInfo(void*,TaskStatus_t*,int,int) { std::abort(); }
inline std::string logs;
#define ESP_LOGI(tag,format,...) do { char b[1024]; std::snprintf(b,sizeof(b),format,__VA_ARGS__); logs+=b; logs+='\n'; } while(0)
''', encoding='utf-8')
        for name in ('esp_audio_dec_reg.h', 'esp_audio_enc_reg.h', 'esp_heap_caps.h',
                     'esp_log.h', 'esp_opus_enc.h', 'esp_timer.h',
                     'freertos/FreeRTOS.h', 'freertos/task.h'):
            (path / name).write_text('#include "common.h"\n')
        (path / 'driver.cc').write_text(r'''
#include "common.h"
#include "audio_runtime_trace.h"
#include <cassert>
static int64_t now=100;
static unsigned clock_reads=0, enc_reg=0;
static bool fail_dec=false;
static void* original_cfg;
static uint32_t original_size;
int64_t esp_timer_get_time() { ++clock_reads; return now; }
int open_enc(void* cfg,uint32_t size,void** out) {
    original_cfg=cfg; original_size=size; *out=reinterpret_cast<void*>(42); return -3;
}
int encode(void* handle,esp_audio_enc_in_frame_t* in,esp_audio_enc_out_frame_t* out) {
    assert(handle==reinterpret_cast<void*>(42)); out->value=in->value+10; now+=700; return -7;
}
int decode(void* handle,esp_audio_dec_in_raw_t* in,esp_audio_dec_out_frame_t* out,esp_audio_dec_info_t* info) {
    assert(handle==reinterpret_cast<void*>(42) && info); out->value=in->value+20; now+=300; return -9;
}
void close_codec(void*) {}
static const esp_audio_enc_ops_t enc_original={open_enc,encode,close_codec};
static const esp_audio_dec_ops_t dec_original={decode,close_codec};
static const esp_audio_enc_ops_t* enc=&enc_original;
static const esp_audio_dec_ops_t* dec=&dec_original;
const esp_audio_enc_ops_t* esp_audio_enc_get_ops(int) { return enc; }
const esp_audio_dec_ops_t* esp_audio_dec_get_ops(int) { return dec; }
int esp_audio_enc_register(int,const esp_audio_enc_ops_t* ops) { ++enc_reg; enc=ops; return 0; }
int esp_audio_dec_register(int,const esp_audio_dec_ops_t* ops) { if(fail_dec) return -1; dec=ops; return 0; }
int main(int argc,char** argv) {
    assert(argc==2);
    const bool disabled=std::string(argv[1])=="disabled";
    if(std::string(argv[1])=="retry") {
        fail_dec=true; assert(!cubee::InitializeAudioRuntimeTrace(true));
        assert(enc->process==encode && dec->decode==decode);
        fail_dec=false;
    }
    assert(cubee::InitializeAudioRuntimeTrace(!disabled));
    const auto installed_count=enc_reg;
    for(int room=0;room<3;++room) {
        assert(cubee::InitializeAudioRuntimeTrace(!disabled));
        assert(enc_reg==installed_count);
        esp_opus_enc_config_t cfg{16000,1,3,0,0,64000,false,false,false};
        void* handle=nullptr;
        assert(enc->open(&cfg,sizeof(cfg),&handle)==-3);
        assert(original_cfg==&cfg && original_size==sizeof(cfg));
        esp_audio_enc_in_frame_t in{5}; esp_audio_enc_out_frame_t out{};
        assert(enc->process(handle,&in,&out)==-7 && out.value==15);
        esp_audio_dec_in_raw_t raw{6}; esp_audio_dec_out_frame_t frame{}; esp_audio_dec_info_t info{};
        assert(dec->decode(handle,&raw,&frame,&info)==-9 && frame.value==26);
        {
            cubee::AudioWorkScope sink(cubee::AudioWorkStage::kPcmSink);
            now+=25000;
        }
        cubee::PublishAudioRuntimeTrace();
        if(!disabled) {
            assert(logs.find("stage=opus_encode calls=1 wall_avg_us=700 wall_max_us=700")!=std::string::npos);
            assert(logs.find("stage=opus_decode calls=1 wall_avg_us=300 wall_max_us=300")!=std::string::npos);
            assert(logs.find("stage=pcm_sink calls=1 wall_avg_us=25000 wall_max_us=25000 over_20ms=1")!=std::string::npos);
            assert(logs.find("complexity=0 bitrate=64000")!=std::string::npos);
        }
        logs.clear();
    }
    if(disabled) assert(clock_reads==0 && logs.empty());
}
''', encoding='utf-8')
        cls.exe = path / 'runtime'
        subprocess.run([
            'g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
            '-DCONFIG_FREERTOS_USE_TRACE_FACILITY=1',
            '-DCONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=1', '-I', str(path),
            '-I', str(ROOT / 'main/cubee'), str(path / 'driver.cc'),
            str(ROOT / 'main/cubee/audio_runtime_trace.cc'), '-o', str(cls.exe),
        ], check=True, text=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_codec_output_and_error_remain_unchanged_across_rooms(self):
        subprocess.run([self.exe, 'enabled'], check=True, timeout=5)

    def test_disabled_diagnostics_do_not_read_clock(self):
        subprocess.run([self.exe, 'disabled'], check=True, timeout=5)

    def test_registration_failure_restores_encoder_before_retry(self):
        subprocess.run([self.exe, 'retry'], check=True, timeout=5)


class AudioSchedulerTest(unittest.TestCase):
    def test_cubee_variant_default_preserves_required_device_aec(self):
        """标准入口必须选择与 Cubee Kconfig 强制项一致的设备 AEC。"""
        config = (ROOT / 'main/Kconfig.projbuild').read_text()
        self.assertIn('select USE_DEVICE_AEC', config)
        self.assertIn('select USE_AUDIO_PROCESSOR', config)

    def test_decode_precedes_encode_without_changing_other_targets(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            source = (ROOT / 'third_party/livekit/core/system.c').read_text()
            start = source.index('static void media_lib_scheduler(')
            end = source.index('// MARK: - Public API')
            driver = r'''
#include <assert.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
typedef struct { uint8_t priority,core_id; uint32_t stack_size; } media_lib_thread_cfg_t;
typedef struct { unsigned stack_size; uint8_t priority,core_id; bool stack_in_ext; } esp_capture_thread_schedule_cfg_t;
''' + source[start:end] + r'''
int main() {
    media_lib_thread_cfg_t enc={0},dec={0};
    media_lib_scheduler("aenc_0",&enc); media_lib_scheduler("Adec",&dec);
#if CONFIG_CUBEE_DEVICE_AUTH_VALIDATION && CONFIG_IDF_TARGET_ESP32S3
    assert(enc.core_id==1 && enc.priority==4 && dec.core_id==1 && dec.priority==6);
#elif CONFIG_CUBEE_DEVICE_AUTH_VALIDATION
    assert(enc.core_id==1 && enc.priority==10 && dec.core_id==0 && dec.priority==5);
#else
    assert(enc.core_id==1 && enc.priority==10 && dec.core_id==0 && dec.priority==15);
#endif
    esp_capture_thread_schedule_cfg_t cap={0};
    capture_scheduler("aenc_0",&cap);
    assert(cap.stack_in_ext && cap.core_id==enc.core_id && cap.priority==enc.priority);
    assert(cap.stack_size==40*1024 && dec.stack_size==40*1024);
}
'''
            (path / 'scheduler.c').write_text(driver, encoding='utf-8')
            for cubee, s3 in ((1, 1), (1, 0), (0, 1)):
                subprocess.run([
                    'gcc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    f'-DCONFIG_CUBEE_DEVICE_AUTH_VALIDATION={cubee}',
                    f'-DCONFIG_IDF_TARGET_ESP32S3={s3}', str(path / 'scheduler.c'),
                    '-o', str(path / 'scheduler'),
                ], check=True, text=True)
                subprocess.run([path / 'scheduler'], check=True, timeout=5)


class OpusCaptureProfileTest(unittest.TestCase):
    def test_audio_profile_and_capture_element_ownership(self):
        """配置保留 20 ms/64 kbps/complexity 0；注册失败只释放未转交元素。"""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            source = (ROOT / 'main/cubee/livekit_uplink.cc').read_text()
            start = source.index('static bool ConfigureOpusCapture(')
            end = source.index('// SDK 拉取 PCM', start)
            driver = r'''
#include <cassert>
#include <cstdint>
using esp_capture_handle_t=void*;
using esp_gmf_element_handle_t=void*;
constexpr int ESP_AUDIO_TYPE_OPUS=1,ESP_OPUS_ENC_FRAME_DURATION_20_MS=3;
constexpr int ESP_OPUS_ENC_APPLICATION_AUDIO=1,ESP_GMF_ERR_OK=0;
constexpr int ESP_CAPTURE_STREAM_TYPE_AUDIO=1,ESP_CAPTURE_ERR_OK=0;
struct esp_opus_enc_config_t {
    int sample_rate,channel,bits_per_sample,bitrate,frame_duration,application_mode,complexity;
    bool enable_fec,enable_dtx,enable_vbr;
};
#define ESP_OPUS_ENC_CONFIG_DEFAULT() {8000,2,16,90000,3,0,0,false,false,false}
struct esp_audio_enc_config_t { int type; void* cfg; uint32_t cfg_sz; };
#define ESP_LOGE(...) ((void)0)
static int fail_create=0,fail_register=0,deleted=0,registered=0;
static esp_opus_enc_config_t configured;
int esp_gmf_audio_enc_init(esp_audio_enc_config_t* c,void** out) {
    assert(c->type==ESP_AUDIO_TYPE_OPUS && c->cfg_sz==sizeof(configured));
    configured=*static_cast<esp_opus_enc_config_t*>(c->cfg);
    if(fail_create) return -1;
    *out=reinterpret_cast<void*>(2); return 0;
}
int esp_capture_register_element(void* capture,int type,void* encoder) {
    assert(capture==reinterpret_cast<void*>(1) && type==ESP_CAPTURE_STREAM_TYPE_AUDIO);
    assert(encoder==reinterpret_cast<void*>(2)); ++registered; return fail_register?-1:0;
}
void esp_gmf_obj_delete(void* encoder) { assert(encoder==reinterpret_cast<void*>(2)); ++deleted; }
''' + source[start:end] + r'''
int main() {
    void* capture=reinterpret_cast<void*>(1);
    assert(ConfigureOpusCapture(capture));
    assert(configured.sample_rate==16000 && configured.channel==1 && configured.bits_per_sample==16);
    assert(configured.bitrate==64000 && configured.frame_duration==3 && configured.application_mode==1);
    assert(configured.complexity==0 && !configured.enable_fec && !configured.enable_dtx && !configured.enable_vbr);
    assert(registered==1 && deleted==0);
    fail_register=1; assert(!ConfigureOpusCapture(capture)); assert(registered==2 && deleted==1);
    fail_create=1; assert(!ConfigureOpusCapture(capture)); assert(registered==2 && deleted==1);
}
'''
            (path / 'profile.cc').write_text(driver, encoding='utf-8')
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            str(path / 'profile.cc'), '-o', str(path / 'profile')], check=True)
            subprocess.run([path / 'profile'], check=True, timeout=5)
