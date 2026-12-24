"""编译实际授时函数，验证保留 RTC 时间也必须重新同步及原有失败预算。"""

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class ClockSyncTest(unittest.TestCase):
    """可信年份不代表短期限控制消息可以使用旧 RTC 偏差。"""

    @classmethod
    def setUpClass(cls):
        """只替换 SNTP 和时钟系统边界，执行生产 SyncTime 完整函数。"""
        cls.temp = tempfile.TemporaryDirectory()
        path = Path(cls.temp.name)
        source = (ROOT / 'main/cubee/device_bootstrap.cc').read_text()
        start = source.index('static bool SyncTime() {')
        end = source.index('// 由原后台读取 SDK', start)
        driver = r'''
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <sys/time.h>
constexpr char kTag[] = "clock-test";
using esp_err_t = int;
constexpr int ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_TIMEOUT = -2;
struct esp_sntp_config_t { const char* server; };
#define ESP_NETIF_SNTP_DEFAULT_CONFIG(server) esp_sntp_config_t{server}
#define pdMS_TO_TICKS(ms) (ms)
template<class... Args> void Log(Args...) {}
#define ESP_LOGI(...) Log(__VA_ARGS__)
#define ESP_LOGW(...) Log(__VA_ARGS__)
#define ESP_LOGE(...) Log(__VA_ARGS__)
const char* esp_err_to_name(int) { return "stub"; }
constexpr int64_t kTrustedUs = 1794037406000000LL;
int64_t wall_us = kTrustedUs - 55000000LL, mono_us = 0;
int init_calls = 0, waits = 0, deinits = 0, fail_count = 0;
bool init_fail = false;
esp_err_t esp_netif_sntp_init(const esp_sntp_config_t*) {
    ++init_calls; return init_fail ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_netif_sntp_sync_wait(int timeout_ms) {
    assert(timeout_ms == 10000);
    ++waits;
    if (waits <= fail_count) { mono_us += 10000000; wall_us += 10000000; return ESP_ERR_TIMEOUT; }
    mono_us += 200000; wall_us = kTrustedUs + mono_us; return ESP_OK;
}
void esp_netif_sntp_deinit() { ++deinits; }
int64_t esp_timer_get_time() { return mono_us; }
time_t FakeTime(time_t*) { return wall_us / 1000000; }
int FakeGetTime(timeval* value, void*) {
    value->tv_sec = wall_us / 1000000; value->tv_usec = wall_us % 1000000; return 0;
}
#define time FakeTime
#define gettimeofday FakeGetTime
''' + source[start:end] + r'''
int main(int argc, char** argv) {
    assert(argc == 2);
    if (!strcmp(argv[1], "retained")) {
        assert(wall_us / 1000000 > 1704067200);
        assert(SyncTime());
        assert(init_calls == 1 && waits == 1 && deinits == 1);
        assert(wall_us == kTrustedUs + mono_us);
    } else if (!strcmp(argv[1], "fallback")) {
        fail_count = 1;
        assert(SyncTime());
        assert(init_calls == 2 && waits == 2 && deinits == 2);
        assert(mono_us == 10200000);
    } else if (!strcmp(argv[1], "exhausted")) {
        fail_count = 3;
        assert(!SyncTime());
        assert(init_calls == 3 && waits == 3 && deinits == 3);
        assert(mono_us == 30000000);
    } else {
        init_fail = true;
        assert(!SyncTime());
        assert(init_calls == 1 && waits == 0 && deinits == 0);
    }
}
'''
        (path / 'clock.cc').write_text(driver, encoding='utf-8')
        cls.program = path / 'clock'
        subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        str(path / 'clock.cc'), '-o', str(cls.program)], check=True)

    @classmethod
    def tearDownClass(cls):
        """回收本测试的临时编译目录。"""
        cls.temp.cleanup()

    def test_plausible_retained_clock_is_resynchronized(self):
        subprocess.run([self.program, 'retained'], check=True, timeout=5)

    def test_next_server_reuses_bounded_wait_and_releases_client(self):
        subprocess.run([self.program, 'fallback'], check=True, timeout=5)

    def test_old_clock_is_not_accepted_after_all_servers_timeout(self):
        subprocess.run([self.program, 'exhausted'], check=True, timeout=5)

    def test_initialization_failure_does_not_use_retained_clock(self):
        subprocess.run([self.program, 'init_failure'], check=True, timeout=5)
