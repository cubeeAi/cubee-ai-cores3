"""验证固定输出配置，并用真实 Opus 包核对 48 kHz 双声道到 24 kHz 单声道的时长。"""
import ctypes
import ctypes.util
import math
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class DecoderOutputPolicyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        source = (ROOT / 'third_party/av_render/src/av_render.c').read_text()
        start = source.index('static int set_audio_decoder_output(')
        end = source.index('/** 初始化解码流', start)
        driver = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define ESP_LOGI(...) ((void)0)
#define ESP_MEDIA_ERR_OK 0
#define ESP_MEDIA_ERR_NOT_SUPPORT -1
#define AV_RENDER_AUDIO_CODEC_OPUS 9
typedef struct { int codec; uint8_t channel,bits_per_sample; uint32_t sample_rate; void* extra; } audio_info;
typedef struct { uint8_t channel,bits_per_sample; uint32_t sample_rate; } av_render_audio_frame_info_t;
typedef struct { audio_info audio_info; void* frame_cb; void* ctx; } adec_cfg_t;
typedef struct { struct { bool opus_decode_to_fixed_output; } cfg; av_render_audio_frame_info_t aud_fix_info; } av_render_t;
''' + source[start:end] + r'''
int main(int argc,char** argv) {
    assert(argc==2);
    audio_info original={AV_RENDER_AUDIO_CODEC_OPUS,2,16,48000,(void*)1};
    adec_cfg_t cfg={original,(void*)2,(void*)3};
    av_render_t render={{true},{1,16,24000}};
    if(!strcmp(argv[1],"native")) {
        assert(set_audio_decoder_output(&render,&cfg)==0);
        assert(cfg.audio_info.channel==1 && cfg.audio_info.bits_per_sample==16 && cfg.audio_info.sample_rate==24000);
        assert(original.channel==2 && original.sample_rate==48000);
        assert(cfg.audio_info.codec==original.codec && cfg.audio_info.extra==original.extra);
        assert(cfg.frame_cb==(void*)2 && cfg.ctx==(void*)3);
    } else if(!strcmp(argv[1],"invalid")) {
        av_render_audio_frame_info_t bad[]={{1,16,44100},{0,16,24000},{3,16,24000},{1,24,24000},{1,16,0}};
        for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);++i) {
            render.aud_fix_info=bad[i]; assert(set_audio_decoder_output(&render,&cfg)==-1);
            assert(cfg.audio_info.channel==2 && cfg.audio_info.sample_rate==48000);
        }
        uint32_t rates[]={8000,12000,16000,24000,48000};
        for(unsigned i=0;i<5;++i) for(unsigned ch=1;ch<=2;++ch) {
            render.aud_fix_info=(av_render_audio_frame_info_t){ch,16,rates[i]};
            assert(set_audio_decoder_output(&render,&cfg)==0);
            assert(cfg.audio_info.sample_rate==rates[i] && cfg.audio_info.channel==ch);
        }
    } else {
        render.cfg.opus_decode_to_fixed_output=false;
        render.aud_fix_info=(av_render_audio_frame_info_t){3,24,44100};
        assert(set_audio_decoder_output(&render,&cfg)==0);
        assert(cfg.audio_info.channel==2 && cfg.audio_info.sample_rate==48000);
        render.cfg.opus_decode_to_fixed_output=true;cfg.audio_info.codec=1;
        assert(set_audio_decoder_output(&render,&cfg)==0);
        assert(cfg.audio_info.channel==2 && cfg.audio_info.sample_rate==48000);
    }
}
'''
        (path / 'policy.c').write_text(driver, encoding='utf-8')
        cls.program = path / 'policy'
        subprocess.run(['gcc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        str(path / 'policy.c'), '-o', str(cls.program)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_native_output_keeps_wire_format_and_decoder_callback(self):
        subprocess.run([self.program, 'native'], check=True, timeout=5)

    def test_unsupported_target_is_rejected_without_fallback(self):
        subprocess.run([self.program, 'invalid'], check=True, timeout=5)

    def test_default_and_other_codecs_keep_existing_decode_format(self):
        subprocess.run([self.program, 'legacy'], check=True, timeout=5)


class RealOpusOutputTest(unittest.TestCase):
    def test_same_packets_keep_duration_at_native_mono_output(self):
        """真实压缩包保持顺序和时长；该主机库验证不代替 ESP32 的声音或性能验收。"""
        name = ctypes.util.find_library('opus')
        if not name:
            self.skipTest('主机缺少 libopus；ESP32 实际库仍须实机验证')
        lib = ctypes.CDLL(name)
        lib.opus_encoder_create.restype = ctypes.c_void_p
        lib.opus_encoder_create.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
        lib.opus_encode.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int16), ctypes.c_int,
                                   ctypes.POINTER(ctypes.c_ubyte), ctypes.c_int]
        lib.opus_decoder_create.restype = ctypes.c_void_p
        lib.opus_decoder_create.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
        lib.opus_decode.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_ubyte), ctypes.c_int,
                                   ctypes.POINTER(ctypes.c_int16), ctypes.c_int, ctypes.c_int]
        lib.opus_encoder_destroy.argtypes = [ctypes.c_void_p]
        lib.opus_decoder_destroy.argtypes = [ctypes.c_void_p]
        for channels in (1, 2):
            error = ctypes.c_int()
            enc = lib.opus_encoder_create(48000, channels, 2049, ctypes.byref(error))
            self.assertEqual(error.value, 0)
            high = lib.opus_decoder_create(48000, 2, ctypes.byref(error))
            self.assertEqual(error.value, 0)
            native = lib.opus_decoder_create(24000, 1, ctypes.byref(error))
            self.assertEqual(error.value, 0)
            try:
                elapsed = native_samples = 0
                for milliseconds in (20, 40, 60, 20):
                    count = milliseconds * 48
                    pcm = (ctypes.c_int16 * (count * channels))()
                    for sample in range(count):
                        for channel in range(channels):
                            pcm[sample * channels + channel] = int(8000 * math.sin(
                                2 * math.pi * (440 + channel * 220) * (sample + elapsed * 48) / 48000))
                    packet = (ctypes.c_ubyte * 1500)()
                    size = lib.opus_encode(enc, pcm, count, packet, len(packet))
                    self.assertGreater(size, 0)
                    high_pcm = (ctypes.c_int16 * (5760 * 2))()
                    mono_pcm = (ctypes.c_int16 * 2880)()
                    full_count = lib.opus_decode(high, packet, size, high_pcm, 5760, 0)
                    mono_count = lib.opus_decode(native, packet, size, mono_pcm, 2880, 0)
                    self.assertEqual(full_count, count)
                    self.assertEqual(mono_count, milliseconds * 24)
                    self.assertTrue(any(mono_pcm[:mono_count]))
                    elapsed += milliseconds
                    native_samples += mono_count
                self.assertEqual(native_samples / 24, elapsed)
            finally:
                lib.opus_encoder_destroy(enc)
                lib.opus_decoder_destroy(high)
                lib.opus_decoder_destroy(native)
