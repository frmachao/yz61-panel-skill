"""Read-only preflight and cross-compiled binary checks, no device required."""
import contextlib
import importlib.util
import io
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import device_common

spec = importlib.util.spec_from_file_location('install_ui', ROOT / 'tools/install-ui.py')
installer = importlib.util.module_from_spec(spec)
spec.loader.exec_module(installer)


class TestCompatibility(unittest.TestCase):
    def test_check_current_factory_or_verified_wrapper(self):
        for modified in (False, True):
            with self.subTest(modified=modified):
                hashes = {
                    installer.INIT: installer.digest(ROOT / 'native/S70panel-choice') if modified else installer.FACTORY_HASH,
                    '/usr/bin/uirun.sh': installer.UIRUN_HASH,
                    installer.FACTORY: installer.FACTORY_HASH,
                    installer.EARLY_INIT: installer.digest(ROOT / 'native/S21zpanel-choice'),
                }
                with patch.object(installer, 'require_panel'), patch.object(installer, 'require_panel_hardware'), patch.object(installer, 'remote_digest', side_effect=hashes.__getitem__), \
                     patch.object(installer, 'exists', side_effect=lambda path: modified and path in hashes), \
                     patch.object(installer, 'shell') as shell, patch.object(installer, 'run_adb') as adb, \
                     patch.object(sys, 'argv', ['install-ui.py', 'check']), contextlib.redirect_stdout(io.StringIO()) as output:
                    installer.main()
                    self.assertIn('Verified software fingerprint and launchers', output.getvalue())
                    shell.assert_not_called()
                    adb.assert_not_called()

    def test_check_refuses_unknown_launcher(self):
        with patch.object(installer, 'require_panel'), patch.object(installer, 'require_panel_hardware'), patch.object(installer, 'remote_digest', return_value='unknown'), \
             patch.object(sys, 'argv', ['install-ui.py', 'check']):
            with self.assertRaisesRegex(RuntimeError, 'Unexpected S70'):
                installer.main()

    def test_check_refuses_missing_original_backup(self):
        hashes = {installer.INIT: installer.digest(ROOT / 'native/S70panel-choice'), '/usr/bin/uirun.sh': installer.UIRUN_HASH}
        with patch.object(installer, 'require_panel'), patch.object(installer, 'require_panel_hardware'), patch.object(installer, 'remote_digest', side_effect=hashes.__getitem__), \
             patch.object(installer, 'exists', return_value=False), patch.object(sys, 'argv', ['install-ui.py', 'check']):
            with self.assertRaisesRegex(RuntimeError, 'Factory backup missing'):
                installer.main()

    def test_hardware_check(self):
        with patch.object(device_common, 'shell', return_value='HARDWARE_READY'):
            device_common.require_panel_hardware()
        with patch.object(device_common, 'shell', return_value=''):
            with self.assertRaisesRegex(RuntimeError, 'Required amplifier'):
                device_common.require_panel_hardware()

    def test_binary_target(self):
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'panel-client'
            header = bytearray(52)
            header[:7] = b'\x7fELF\x01\x01\x01'
            struct.pack_into('<HH', header, 16, 2, 8)
            for flags in (0x50001004, 0x70001005):
                struct.pack_into('<I', header, 36, flags)
                binary.write_bytes(header)
                device_common.require_panel_binary(binary)
            struct.pack_into('<H', header, 18, 62)  # x86_64
            binary.write_bytes(header)
            with self.assertRaises(RuntimeError):
                device_common.require_panel_binary(binary)
            binary.write_bytes(b'not an ELF')
            with self.assertRaises(RuntimeError):
                device_common.require_panel_binary(binary)

if __name__ == '__main__':
    unittest.main()
