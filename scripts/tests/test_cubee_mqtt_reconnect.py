"""以模拟传输驱动随固件编译的 SDK，验证重连与票据交接。"""
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SDK = ROOT / 'third_party/cubee-sdk'
CORE = SDK / 'components/cubee_device'
SESSION = SDK / 'components/cubee_session'


class MqttSessionTest(unittest.TestCase):
    def test_sdk_session(self):
        json = ROOT / 'managed_components/espressif__cjson/cJSON'
        if not (json/'cJSON.c').exists():
            self.skipTest('需要先下载 cJSON')
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            subprocess.run(['gcc','-c',json/'cJSON.c','-o',path/'json.o'],check=True)
            subprocess.run(['g++','-std=c++17','-pthread','-Wall','-Wextra','-Werror',
                            '-I',SDK/'tests/adapter_stubs','-I',CORE/'include','-I',SESSION/'include','-I',json,
                            *sorted((CORE/'src/core').glob('*.cpp')), SESSION/'src/session.cpp',
                            SDK/'tests/session.cpp',path/'json.o','-o',path/'session'],check=True)
            subprocess.run([path/'session'],check=True,timeout=20)
