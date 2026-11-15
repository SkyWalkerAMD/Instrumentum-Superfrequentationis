"""Unchanged Ubuntu 22.04 ELF diagnostics must follow the requested distro."""
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'port/legacy'))
import legacy_targets as targets

spec = importlib.util.spec_from_file_location('legacy_smoke', ROOT / 'port/legacy/smoke.py')
smoke = importlib.util.module_from_spec(spec)
spec.loader.exec_module(smoke)


class LegacyDistroDiagnostic(unittest.TestCase):
    def test_all_targets_include_source_ubuntu22_control(self):
        rows = targets.select('all')
        self.assertEqual(rows, json.loads((ROOT/'port/ci/targets.json').read_text()))
        self.assertEqual(len(rows), 11)
        self.assertIn('ubuntu22.04', {r['id'] for r in rows})

    def test_selected_targets_cannot_silently_fall_back(self):
        self.assertEqual([r['id'] for r in targets.select('ubuntu22.04,el8')], ['el8', 'ubuntu22.04'])
        self.assertEqual([r['id'] for r in targets.select('el7')], ['el7'])
        for value in ('', 'el6', 'el8,', 'el8,el8', 'all,el8', 'el8;whoami', 'ubuntu22'):
            with self.subTest(value=value), self.assertRaises(ValueError):
                targets.select(value)

    def test_ubuntu26_uses_matrix_xwayland_backend(self):
        for name in ('el10', 'ubuntu26.04'):
            command = targets.display_command(targets.target(name))
            self.assertEqual(command[0], 'xwfb-run')
            self.assertIn('mutter', command)
        self.assertEqual(targets.display_command(targets.target('ubuntu22.04'))[0], 'xvfb-run')

    def test_ubuntu_and_debian_do_not_require_rpm(self):
        for name in ('ubuntu20.04', 'ubuntu22.04', 'ubuntu24.04', 'ubuntu26.04', 'debian11', 'debian12', 'debian13'):
            self.assertEqual(targets.package_command(targets.target(name)),
                             ['dpkg-query', '-W', '-f=${binary:Package}\t${Version}\n', 'libc6', 'libstdc++6'])
        self.assertEqual(targets.package_command(targets.target('el8')), ['rpm', '-q', 'glibc', 'libstdc++'])

    def test_wrong_distribution_or_architecture_is_rejected(self):
        row = targets.target('ubuntu22.04')
        for release in ('ID=ubuntu\nVERSION_ID="24.04"', 'ID=debian\nVERSION_ID=12', 'ID=ubuntu'):
            with self.assertRaises(ValueError):
                targets.validate_system(row, release, 'x86_64')
        with self.assertRaises(ValueError):
            targets.validate_system(row, 'ID=ubuntu\nVERSION_ID="22.04"', 'aarch64')

    def test_minor_versions_do_not_change_el_or_debian_target(self):
        for name, release in (('el7', 'ID=ol\nVERSION_ID="7.9"'),
                              ('el8', 'ID=rocky\nVERSION_ID="8.10"'),
                              ('el9', 'ID=almalinux\nVERSION_ID="9.6"'),
                              ('debian12', 'ID=debian\nVERSION_ID="12.12"'),
                              ('ubuntu22.04', 'ID=ubuntu\nVERSION_ID="22.04"')):
            targets.validate_system(targets.target(name), release, 'x86_64')

    def test_cli_emits_only_requested_matrix_and_rejects_unknown_id(self):
        command = [sys.executable, str(ROOT/'port/legacy/legacy_targets.py'), '--select']
        result = subprocess.run(command+['debian13,ubuntu22.04'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual({r['id'] for r in json.loads(result.stdout)['include']}, {'debian13', 'ubuntu22.04'})
        failed = subprocess.run(command+['unsupported'], capture_output=True, text=True)
        self.assertNotEqual(failed.returncode, 0)
        self.assertEqual(failed.stdout, '')

    def test_dialog_dwell_does_not_pass_new_main_window(self):
        status, seen, stable = smoke.observe_windows([dict(title='Error')], None, None, 0)
        self.assertFalse(stable)
        status, seen, stable = smoke.observe_windows([dict(title='Work Tool')], status, seen, 4.9)
        self.assertFalse(stable)
        status, seen, stable = smoke.observe_windows([dict(title='Work Tool')], status, seen, 5.1)
        self.assertFalse(stable)
        self.assertTrue(smoke.observe_windows([dict(title='Work Tool')], status, seen, 10)[2])

    def test_window_disappearance_resets_main_window_dwell(self):
        status, seen, stable = smoke.observe_windows([dict(title='Work Tool')], None, None, 0)
        status, seen, stable = smoke.observe_windows([], status, seen, 4)
        self.assertIsNone(seen)
        self.assertFalse(stable)
        self.assertFalse(smoke.observe_windows([dict(title='Work Tool')], status, seen, 6)[2])

    def test_unsupported_dialog_remains_a_failed_gui_status(self):
        windows = [dict(title='Error')]
        status, seen, stable = smoke.observe_windows(windows, None, None, 0)
        status, seen, stable = smoke.observe_windows(windows, status, seen, 6)
        self.assertTrue(stable)
        self.assertEqual(status, 'dialog-only')
        self.assertNotEqual(status, 'main-window')


if __name__ == '__main__':
    unittest.main()
