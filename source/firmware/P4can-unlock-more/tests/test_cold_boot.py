"""Exercise production preference and web startup functions without radio hardware."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_s3xy_pairing_host import source_block

ROOT = Path(__file__).resolve().parents[1]
EAP = (ROOT / 'feifan_eap_norestart.h').read_text(encoding='utf8')
WEB = (ROOT / 'web_api.h').read_text(encoding='utf8')
UPLINK = (ROOT / 'p4_uplink.h').read_text(encoding='utf8')

FAKES = r'''
#include <stddef.h>
using uint8_t = unsigned char;
using uint32_t = unsigned int;
#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (false)
#define P4CAN_SERIAL_PRINTLN(message) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
static bool same(const char* a, const char* b) {
  while (*a && *a == *b) { ++a; ++b; }
  return *a == *b;
}
// -1 = absent, 2 = wrong type
static int current = -1, v2 = -1, legacy = -1;
static bool bootOn, radioOn, failWrite;
struct Preferences {
  bool begin(const char*, bool) { return true; }
  void end() {}
  int value(const char* k) {
    if (same(k, "eapNrOn")) return current;
    if (same(k, "eapNrV2")) return v2;
    if (same(k, "eapNr")) return legacy;
    if (same(k, "boot_on")) return bootOn;
    if (same(k, "radio_on")) return radioOn;
    return -1;
  }
  bool isKey(const char* k) { return value(k) >= 0; }
  bool getBool(const char* k, bool def) {
    int n = value(k);
    return n == 0 || n == 1 ? n == 1 : def;
  }
  unsigned getUInt(const char*, unsigned def) { return def; }
  size_t putBool(const char* k, bool on) {
    if (failWrite || !same(k, "eapNrOn")) return 0;
    current = on;
    return 1;
  }
};
static bool eapNrEnabled, eapNrFrameValid, eapNrPersisted, eapNrArmRequest;
static bool eapNrWindowDone, eapNrWindowActive, p4RadioOn, p4RadioLoaded, p4BootOn, p4SleepEn;
static int eapNrEndReason, p4SleepMin;
enum { EAP_NR_END_DISABLED, EAP_LOG_ENABLE };
static void feifanEapNrPersistFrame() {}
static void feifanEapNrLog(int, int, int, int) {}
static bool p4WebLoopbackReady, socketBeforeInit;
static int attempts, delays, starts, failures;
struct FakeNetwork { bool begin() { return ++attempts > failures; } } Network;
struct FakeServer {
  void begin() { ++starts; socketBeforeInit = attempts <= failures; }
} server;
static void vTaskDelay(int ms) { if (ms > 0 && !p4WebLoopbackReady) ++delays; }
'''

CASES = r'''
int main() {
  Preferences p;
  const char* note = nullptr;
  CHECK(feifanEapNrReadEnabled(p)); // factory default
  legacy = 0;
  CHECK(!feifanEapNrReadEnabled(p));
  legacy = 1;
  CHECK(feifanEapNrReadEnabled(p));
  v2 = 0;
  CHECK(!feifanEapNrReadEnabled(p));
  v2 = 1;
  CHECK(feifanEapNrSet(false, note));
  CHECK(!feifanEapNrReadEnabled(p) && !eapNrEnabled);
  failWrite = true;
  CHECK(!feifanEapNrSet(true, note) && !eapNrEnabled && !feifanEapNrReadEnabled(p));
  legacy = v2 = 0;
  failWrite = false;
  CHECK(feifanEapNrSet(true, note) && feifanEapNrReadEnabled(p));
  current = 2;
  CHECK(!feifanEapNrReadEnabled(p));

  for (int policy = 0; policy < 4; ++policy) {
    bootOn = policy & 1;
    radioOn = policy & 2;
    p4RadioLoaded = p4WebLoopbackReady = false;
    attempts = delays = starts = 0;
    failures = policy == 0 ? 2 : 0;
    p4RadioLoad();
    p4WebStartServer();
    CHECK(p4RadioOn == (bootOn || radioOn));
    CHECK(!socketBeforeInit && starts == 1 && p4WebLoopbackReady);
    CHECK(attempts == failures + 1 && delays == failures);
  }
  return 0;
}
'''


class ColdBoot(unittest.TestCase):
    def test_storage_and_loopback(self):
        defines = re.findall(r'^#define (?:FEIFAN_EAP_NR_|P4_UP_).*', EAP + '\n' + UPLINK, re.M)
        code = '\n'.join([FAKES, *defines, source_block(EAP, 'static bool feifanEapNrReadEnabled('),
                          source_block(EAP, 'static bool feifanEapNrSet('),
                          source_block(UPLINK, 'static void p4RadioLoad('),
                          source_block(WEB, 'static void p4WebStartServer('), CASES])
        compiler = os.environ.get('CXX') or shutil.which('g++') or 'clang++'
        flags = shlex.split(os.environ.get('CXXFLAGS', ''))
        # Standalone Windows LLVM can run this header-only harness without an MSVC SDK.
        if os.name == 'nt' and not flags and Path(compiler).stem == 'clang++' and shutil.which('lld-link'):
            flags = ['-O2', '-nostdlib', '-fno-stack-protector', '-fuse-ld=lld',
                     '-Wl,/entry:main,/subsystem:console']
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'boot.exe'
            subprocess.run([compiler, '-std=c++17', *flags, '-x', 'c++', '-', '-o', str(exe)],
                           input=code.encode('utf8'), check=True)
            result = subprocess.run([str(exe)], timeout=5)
            if result.returncode:
                self.fail(f'boot harness failed at line {result.returncode}')

    def test_boot_calls(self):
        self.assertIn('on = feifanEapNrReadEnabled(p);', source_block(EAP, 'static void feifanEapNrLoad('))
        task = source_block(WEB, 'static void webTask(')
        self.assertLess(task.index('feifanRegisterRoutes();'), task.index('p4WebStartServer();'))
        bridge = (ROOT / 'ble_link_api.h').read_text(encoding='utf8')
        self.assertLess(bridge.index('__atomic_load_n(&p4WebLoopbackReady'),
                        bridge.index('bleApiFetch("http://127.0.0.1"'))


if __name__ == '__main__':
    unittest.main()
