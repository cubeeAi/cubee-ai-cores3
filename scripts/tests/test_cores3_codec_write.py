"""编译生产 codec 写入边界，防止关闭输出或驱动失败误记完整首播。"""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class CodecWriteTest(unittest.TestCase):
    def test_aec_input_selects_mic1_and_hardware_mic3_reference(self):
        """编译真实 EnableInput，按 ES7210 的物理槽序验证人声和回采分离。"""
        source = (ROOT / 'main/boards/m5stack/core-s3/cores3_audio_codec.cc').read_text()
        start = source.index('void CoreS3AudioCodec::EnableInput(')
        end = source.index('\n}\n', start) + 3
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            driver = path / 'input.cc'
            driver.write_text(r"""
#include <cassert>
#include <cstdint>
#include <mutex>
#include <vector>
#define ESP_ERROR_CHECK(value) assert((value)==0)
#define ESP_CODEC_DEV_MAKE_CHANNEL_MASK(value) (1U<<(value))
struct esp_codec_dev_sample_info_t { int bits_per_sample; uint8_t channel; unsigned channel_mask;
    uint32_t sample_rate; int mclk_multiple; };
static esp_codec_dev_sample_info_t opened;
static unsigned gains;
int esp_codec_dev_open(void*,const esp_codec_dev_sample_info_t* fs) { opened=*fs; return 0; }
int esp_codec_dev_close(void*) { return 0; }
int esp_codec_dev_set_in_channel_gain(void*,unsigned mask,int gain) {
    if(mask==1) assert(gain==30); else assert(mask==4 && gain==0);
    gains|=mask; return 0;
}
struct AudioCodec { void EnableInput(bool) {} };
struct CoreS3AudioCodec:AudioCodec {
    bool input_enabled_=false,input_reference_=false,output_enabled_=false;
    int input_gain_=30,output_sample_rate_=24000;
    void* input_dev_=nullptr;
    void ConfigureOutputClock(bool) {}
    void EnableInput(bool);
};
""" + source[start:end] + r"""
// ES7210 数据手册图 2e：TDM/I2S 的四槽顺序是 MIC1、MIC3、MIC2、MIC4。
// 用独立的物理帧模拟 I2S 掩码筛选，不按被测代码的选择生成输入。
std::vector<int16_t> capture(const int16_t (&physical)[4]) {
    std::vector<int16_t> selected;
    for (unsigned slot=0; slot<opened.channel; ++slot) {
        if (opened.channel_mask & (1U<<slot)) selected.push_back(physical[slot]);
    }
    return selected;
}
int main() {
    const int16_t near_voice[4]={1100,0,2200,0};
    const int16_t playback[4]={50,1000,60,0};
    CoreS3AudioCodec codec;
    codec.EnableInput(true);
    assert(opened.channel==2 && opened.channel_mask==1 && gains==1);
    assert(capture(near_voice)==std::vector<int16_t>({1100}));
    codec.input_reference_=true;
    codec.EnableInput(true);
    assert(capture(near_voice)==std::vector<int16_t>({1100,0}));
    assert(capture(playback)==std::vector<int16_t>({50,1000}));
    // I2S 接收按槽 0/1 取样，增益接口仍按物理 MIC1/MIC3 编号设置。
    assert(opened.channel==4 && opened.channel_mask==3 && gains==5);
    assert(opened.bits_per_sample==16 && opened.sample_rate==24000);
}
""", encoding='utf-8')
            program = path / 'input'
            subprocess.run(['g++', '-std=c++23', '-Wall', '-Wextra', '-Werror', str(driver),
                            '-o', str(program)], check=True, capture_output=True, text=True)
            subprocess.run([str(program)], check=True, timeout=3)


    def test_speaker_clock_follows_shared_bus_in_both_open_orders(self):
        """用功放复位值复现 32fs/64fs 不匹配，覆盖先录后播、先播后录与重开。"""
        source = (ROOT / 'main/boards/m5stack/core-s3/cores3_audio_codec.cc').read_text()
        methods = []
        for name in ('ConfigureOutputClock', 'EnableInput', 'EnableOutput'):
            signature = 'void CoreS3AudioCodec::' + name + '('
            if signature in source:
                start = source.index(signature)
                methods.append(source[start:source.index('\n}\n', start) + 3])
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            driver = path / 'clock.cc'
            driver.write_text(r"""
#include <cassert>
#include <cstdint>
#include <mutex>
#define ESP_ERROR_CHECK(value) assert((value)==0)
#define ESP_LOGI(...) ((void)0)
#define ESP_CODEC_DEV_MAKE_CHANNEL_MASK(value) (1U<<(value))
struct esp_codec_dev_sample_info_t { int bits_per_sample; uint8_t channel; unsigned channel_mask;
    uint32_t sample_rate; int mclk_multiple; };
int speaker_i2s=0x3cc8;
int read_reg(const void*,int reg,int* value) { assert(reg==6); *value=speaker_i2s; return 0; }
int write_reg(const void*,int reg,int value) { assert(reg==6); speaker_i2s=value; return 0; }
struct CodecIf {
    decltype(&read_reg) get_reg=read_reg;
    decltype(&write_reg) set_reg=write_reg;
} iface;
int esp_codec_dev_open(void* dev,const esp_codec_dev_sample_info_t* fs) {
    if(dev) {
        assert(fs->bits_per_sample==16 && fs->channel==1 && fs->sample_rate==24000);
        // 当前 AW88298 驱动按有效样本位宽设置 BCK，尚不知道共享总线的槽宽。
        speaker_i2s=(speaker_i2s & ~0xff) | 5;
    }
    return 0;
}
int esp_codec_dev_close(void*) { return 0; }
int esp_codec_dev_set_out_vol(void*,int) { return 0; }
int esp_codec_dev_set_in_channel_gain(void*,unsigned,int) { return 0; }
struct AudioCodec {
    bool input_enabled_=false,output_enabled_=false;
    void EnableInput(bool v) { input_enabled_=v; }
    void EnableOutput(bool v) { output_enabled_=v; }
};
struct CoreS3AudioCodec:AudioCodec {
    bool input_reference_=true;
    std::mutex output_control_mutex_;
    int input_gain_=30,output_sample_rate_=24000,output_volume_=70;
    int output_volume() const {return output_volume_;}
    void* input_dev_=nullptr;
    void* output_dev_=this;
    CodecIf* out_codec_if_=&iface;
    void ConfigureOutputClock(bool);
    void EnableInput(bool);
    void EnableOutput(bool);
};
""" + '\n'.join(methods) + r"""
int main() {
    CoreS3AudioCodec codec;
    codec.EnableOutput(true);
    assert(speaker_i2s==0x3c05); // 单独播放：16-bit 数据，两个 16-bit 槽。
    codec.EnableInput(true);
    assert(speaker_i2s==0x3c25); // 回采开启：保留数据格式，只改成 64fs。
    codec.EnableInput(false);
    assert(speaker_i2s==0x3c25); // 关闭 RX 不收窄正在播放的共享总线。
    codec.EnableOutput(false);
    codec.EnableOutput(true);
    assert(speaker_i2s==0x3c05); // 单独重开播放恢复 32fs。
    codec.EnableOutput(false);
    codec.EnableInput(true);
    codec.EnableOutput(true);
    assert(speaker_i2s==0x3c25); // 先录后播同样匹配。
    codec.EnableOutput(false);
    codec.EnableInput(false);
    codec.input_reference_=false;
    codec.EnableInput(true);
    codec.EnableOutput(true);
    assert(speaker_i2s==0x3c05); // 无回采的双槽输入保持原行为。
}
""", encoding='utf-8')
            program = path / 'clock'
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', str(driver),
                            '-o', str(program)], check=True, capture_output=True, text=True)
            subprocess.run([str(program)], check=True, timeout=3)

    def test_production_write_result_is_not_assumed_success(self):
        core = (ROOT / 'main/boards/m5stack/core-s3/cores3_audio_codec.cc').read_text()
        codec = (ROOT / 'main/audio/audio_codec.cc').read_text()
        write = re.search(r'int\s+CoreS3AudioCodec::Write\([^}]+\}[^}]*\}', core).group()
        output = re.search(r'void\s+AudioCodec::OutputData\([^}]+\}', codec).group()
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'driver.cc').write_text(r'''
#include <cassert>
#include <cstdint>
#include <vector>
#define ESP_LOGE(...) ((void)0)
constexpr int ESP_CODEC_DEV_OK = 0;
int write_result = 0, calls = 0;
int esp_codec_dev_write(void*, void*, int size) {
    assert(size == 960);
    ++calls;
    return write_result;
}
class AudioCodec {
public:
    int last_output_write_samples_ = 0;
    virtual int Write(const int16_t*, int) = 0;
    void OutputData(std::vector<int16_t>&);
};
class CoreS3AudioCodec : public AudioCodec {
public:
    bool output_enabled_ = false;
    void* output_dev_ = nullptr;
    int Write(const int16_t*, int) override;
};
''' + write + '\n' + output + r'''
int main() {
    CoreS3AudioCodec codec;
    std::vector<int16_t> pcm(480, 1000);
    codec.OutputData(pcm);
    assert(calls == 0 && codec.last_output_write_samples_ == 0);
    codec.output_enabled_ = true;
    write_result = -1;
    codec.OutputData(pcm);
    assert(calls == 1 && codec.last_output_write_samples_ == 0);
    write_result = ESP_CODEC_DEV_OK;
    codec.OutputData(pcm);
    assert(calls == 2 && codec.last_output_write_samples_ == 480);
    write_result = -1;
    codec.OutputData(pcm);
    assert(calls == 3 && codec.last_output_write_samples_ == 0);
}
''', encoding='utf-8')
            binary = path / 'codec'
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            str(path / 'driver.cc'), '-o', str(binary)],
                           check=True, capture_output=True, text=True)
            subprocess.run([str(binary)], check=True, capture_output=True, timeout=3)


if __name__ == '__main__':
    unittest.main()
