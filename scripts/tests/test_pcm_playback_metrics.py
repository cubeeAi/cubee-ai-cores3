"""主机编译生产首播记录器，检查乱序、写入失败、容量和断线清理。"""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class PlaybackMetricsTest(unittest.TestCase):
    def test_production_metric_boundaries(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'test.cc').write_text(r'''
#include "pcm_playback_metrics.h"
#include <cassert>
int main() {
    PcmPlaybackMetrics recorder;
    PcmPlaybackMetric result;
    assert(!recorder.Begin(100, true));
    assert(!recorder.Enqueued(200, true));
    assert(!recorder.Take(9000000, result));
    recorder.Reset(true);
    auto first = recorder.Begin(100, true);
    assert(first);
    assert(recorder.Enqueued(200, false) == first);
    recorder.Written(first, 200, 210, 220, false, true);
    assert(!recorder.Take(300, result)); // 静音成功不算首播。
    assert(recorder.Enqueued(300, true) == first);
    recorder.Written(first, 300, 310, 320, true, false);
    assert(!recorder.Take(400, result)); // 失败后保留下一帧成功机会。
    recorder.Enqueued(400, true);
    recorder.Written(first, 400, 410, 420, true, true);
    recorder.Written(first, 500, 510, 520, true, true);
    assert(recorder.Take(600, result));
    assert(result.token == first && result.first_pcm_us == 200);
    assert(result.first_audible_pcm_us == 300 && result.playback_pcm_us == 400);
    assert(result.write_completed_us == 420 && result.write_errors == 1);
    assert(!recorder.Take(700, result));
    assert(!recorder.Enqueued(800, true)); // 一次交付后不再计时。
    recorder.End(first, 900);
    auto second = recorder.Begin(1000, true);
    assert(second && second != first);
    recorder.Written(first, 100, 200, 300, true, true); // 旧帧绝不改属新输出。
    recorder.End(second, 1200);
    assert(!recorder.Take(5001199, result));
    assert(recorder.Take(5001200, result));
    assert(result.token == second && !result.write_completed_us && !result.ambiguous);
    recorder.Reset(true);
    assert(!recorder.Enqueued(50, true));
    first = recorder.Begin(100, true);
    assert(recorder.Take(110, result) && result.ambiguous); // 先音频后标记。
    recorder.Reset(true);
    first = recorder.Begin(100, true);
    assert(!recorder.Enqueued(99, true));
    assert(recorder.Take(110, result) && result.ambiguous); // 已到达但延迟入队。
    recorder.Reset(true);
    first = recorder.Begin(100, true);
    second = recorder.Begin(200, true);
    assert(recorder.Take(210, result) && result.token == second && result.ambiguous);
    recorder.Reset(true);
    first = recorder.Begin(100, false);
    assert(recorder.Take(110, result) && result.ambiguous); // 旧播放尾部仍在。
    recorder.Reset(true);
    for (int i = 0; i < 8; ++i) assert(recorder.Begin(100 + i, true));
    assert(!recorder.Begin(200, true)); // 容量固定，不覆盖未交付事实。
    assert(!recorder.Enqueued(210, true)); // 被拒新输出的音频不能改属旧输出。
    recorder.Reset(false);
    recorder.Written(first, 100, 200, 300, true, true);
    assert(!recorder.Take(9000000, result)); // 断线后无跨会话旧事实。
}
''', encoding='utf-8')
            binary = path / 'metrics'
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-I', str(ROOT / 'main/audio'), str(path / 'test.cc'),
                            '-o', str(binary)], check=True, capture_output=True, text=True)
            subprocess.run([str(binary)], check=True, capture_output=True, timeout=3)


if __name__ == '__main__':
    unittest.main()
