"""Exercise the two init phases using only disposable paths/process fixtures."""
import os
import signal
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class EarlyBootTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.path = Path(self.temp.name)
        self.persist = self.path / 'package'
        self.persist.mkdir()
        self.runtime = self.path / 'runtime'
        self.userdata = self.path / 'userdata'
        self.userdata.mkdir()
        self.sd = self.path / 'sd'
        self.sd.mkdir()
        self.cmdline = self.path / 'cmdline'
        self.cmdline.write_text('foo root=ubi0:system ro\n')
        (self.persist / 'enabled').touch()
        self.env = dict(os.environ, FIXTURE=str(self.path), CASE='stock',
                        PATH=f'{self.path}:{os.environ["PATH"]}')
        self.write_script(self.path / 'pidof', '#!/bin/sh\nexit 1')
        self.client = self.write_script(self.persist / 'panel-client', '''#!/bin/sh
case "$1" in
--choose-only)
    touch "$FIXTURE/choice.running"
    trap 'rm -f "$FIXTURE/choice.running"; touch "$FIXTURE/choice.done"; exit 1' TERM INT HUP
    if [ "$CASE" = hang ]; then while :; do sleep .1; done; fi
    sleep 2.5
    rm -f "$FIXTURE/choice.running"; touch "$FIXTURE/choice.done"
    case "$CASE" in new|managed_guard) exit 43 ;; crash) exit 7 ;; *) exit 0 ;; esac
    ;;
--managed)
    [ ! -f "$FIXTURE/choice.running" ] && [ -f "$FIXTURE/choice.done" ] || exit 99
    touch "$FIXTURE/managed.running"
    trap 'rm -f "$FIXTURE/managed.running"; touch "$FIXTURE/managed.done"; exit 1' TERM INT HUP
    while :; do sleep .1; done
    ;;
*) exit 99 ;;
esac''')
        self.factory = self.write_script(self.path / 'factory', '''#!/bin/sh
case "$1" in start)
 [ ! -f "$FIXTURE/choice.running" ] && [ ! -f "$FIXTURE/managed.running" ] || touch "$FIXTURE/overlap"
 touch "$FIXTURE/factory.started" ;;
stop) touch "$FIXTURE/factory.stopped" ;;
esac''')
        src = (ROOT / 'native/early-supervisor.sh').read_text()
        for original, fixture in {'/tmp/panel-client': self.runtime,
                                  '/usr/data/panel-client': self.persist,
                                  '/usr/data': self.userdata,
                                  '/mnt/sdcard/sys': self.sd,
                                  '/proc/cmdline': self.cmdline}.items():
            src = src.replace(original, str(fixture))
        # Shorten watchdog only in fixture; production waits ten seconds.
        src = src.replace('1 2 3 4 5 6 7 8 9 10', '1 2 3 4')
        self.supervisor = self.write_script(self.persist / 'early-supervisor.sh', src)
        for name in ('S21zpanel-choice', 'S70panel-choice'):
            src = (ROOT / 'native' / name).read_text()
            for original, target in {'/usr/data/panel-client': self.persist,
                                     '/tmp/panel-client': self.runtime,
                                     '/etc/init.d/.S70YZ61_UPDATE.original': self.factory,
                                     '/tmp/panel-choice.log': self.path / 'choice.log',
                                     '/tmp/panel-boot.log': self.path / 'boot.log'}.items():
                src = src.replace(original, str(target))
            self.write_script(self.path / name, src)

    def write_script(self, path, text):
        path.write_text(text + '\n')
        path.chmod(0o755)
        return path

    def init(self, name, action='start'):
        start = time.monotonic()
        subprocess.run([str(self.path / name), action], env=self.env, check=True, timeout=5)
        return time.monotonic() - start

    def wait_marker(self, path, timeout=6):
        end = time.monotonic() + timeout
        while not path.exists() and time.monotonic() < end:
            time.sleep(.025)
        self.assertTrue(path.exists(), f'missing: {path.name}')

    def begin(self, case):
        self.env['CASE'] = case
        self.assertLess(self.init('S21zpanel-choice'), 1.5)
        self.wait_marker(self.path/'choice.running')
        self.assertFalse((self.path/'factory.started').exists())
        self.assertLess(self.init('S70panel-choice'), 1.5)

    def stock(self):
        self.wait_marker(self.path/'factory.started')
        self.assertFalse((self.path/'overlap').exists())
        self.assertFalse((self.path/'managed.running').exists())

    def tearDown(self):
        if self.runtime.exists():
            subprocess.run([str(self.supervisor), 'stop'], env=self.env, timeout=10, check=False)
        self.temp.cleanup()

    def test_stock_or_crash(self):
        self.begin('crash')
        self.stock()
        self.assertEqual((self.runtime/'choice.result').read_text().strip(), '0')

    def test_new_and_managed_guardian(self):
        self.begin('managed_guard')
        self.wait_marker(self.path/'managed.running')
        self.assertFalse((self.path/'factory.started').exists())
        self.assertEqual((self.runtime/'choice.result').read_text().strip(), '43')
        os.kill(int((self.runtime/'early.pid').read_text()), signal.SIGKILL)
        self.stock()
        self.assertTrue((self.path/'managed.done').exists())

    def test_timeout_cancel(self):
        self.begin('hang')
        self.stock()
        self.assertTrue((self.path/'choice.done').exists())

    def test_chooser_guardian(self):
        self.env['CASE'] = 'hang'
        self.init('S21zpanel-choice')
        self.wait_marker(self.path/'choice.running')
        os.kill(int((self.runtime/'choice.pid').read_text()), signal.SIGKILL)
        self.wait_marker(self.runtime/'choice.result')
        self.assertFalse((self.path/'factory.started').exists())
        self.init('S70panel-choice')
        self.stock()

    def test_ota_skipped(self):
        (self.userdata/'OTA_ACTION').write_text('pending\n')
        self.init('S21zpanel-choice')
        self.init('S70panel-choice')
        self.stock()
        self.assertFalse((self.runtime/'choice.started').exists())

    def test_recovery_skipped(self):
        self.cmdline.write_text('root=ubi0:recovery\n')
        self.init('S21zpanel-choice')
        self.init('S70panel-choice')
        self.stock()
        self.assertFalse((self.runtime/'choice.started').exists())

    def test_disabled_skipped(self):
        (self.persist/'enabled').unlink()
        self.init('S21zpanel-choice')
        self.init('S70panel-choice')
        self.stock()
        self.assertFalse((self.runtime/'choice.started').exists())

    def test_user_selects_stock(self):
        self.begin('stock')
        self.stock()
        self.assertTrue((self.path/'choice.done').exists())


if __name__ == '__main__':
    unittest.main()
