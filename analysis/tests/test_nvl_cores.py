"""Original per-core profile counterexamples; all topology and device I/O are synthetic."""
import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location('cores', Path(__file__).resolve().parents[1] / 'tools/legacy-nvl-cores.py')
cores = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cores)


class NvlCoresTest(unittest.TestCase):
    def machine(self, **inputs):
        return cores.CoreMachine(cores.load_fixture(), inputs)

    @staticmethod
    def writes(machine):
        return [row for row in machine.io if row['op'] == 'write']

    def test_core_command_identity_and_cpu_path_are_distinct_maps(self):
        machine = self.machine(core_count=2, core_ids=[0x2001, 0x123], cpu_indices=[7, 11], vf_counts=[1, 1])
        self.assertEqual(machine.run(cores.profile.LOAD)['outcome'], 'core-loop-complete')
        writes = self.writes(machine)
        tx = [r for r in writes if r['wrapper'] == 'tx']
        self.assertEqual([r['path'] for r in tx], ['/dev/cpu/7/msr']*3+['/dev/cpu/11/msr']*3)
        self.assertEqual([r['high'] for r in tx[:3]], [0x80002011, 0x80002211, 0x80002027])
        self.assertEqual([r['low'] for r in tx[:3]], [0x30, 0x40000000, 0x20000000])
        self.assertTrue(all(r['path'] == '/dev/cpu/0/msr' for r in writes if r['wrapper'] == 'cpu0'))

    def test_sixteenth_vf_point_reads_next_row_and_wraps_command_index(self):
        machine = self.machine(vf_counts=[16])
        machine.run(cores.profile.LOAD)
        self.assertEqual(machine.vf_calls[-1], dict(point=16, offset=25, core=0))
        crossing = [r for r in machine.accesses if r.get('beyond_row')]
        self.assertEqual([(r['offset'],r['size']) for r in crossing], [(0x6c4, 2)])
        self.assertEqual(self.writes(machine)[-1]['high'], 0x84000033)

    def test_export_import_exposes_overlapping_vf_rows(self):
        saved = self.machine(core_count=2, save_vf_count=16)
        self.assertEqual(saved.run(cores.SAVE_CORE)['outcome'], 'core-loop-complete')
        first = [r for r in saved.accesses if r['kind'] == 'vf_value' and r['core'] == 0][-1]
        second = [r for r in saved.accesses if r['kind'] == 'vf_value' and r['core'] == 1][0]
        self.assertEqual(first['offset'], second['offset'])
        self.assertEqual(first['value'], 8)
        self.assertEqual(second['value'], (-7) & 0xffff)
        loaded = self.machine(core_count=2)
        loaded.source_payload = bytes(saved.uc.mem_read(saved.profile_buffer, cores.profile.PROFILE_SIZE))
        self.assertEqual(loaded.run(cores.profile.LOAD)['outcome'], 'core-loop-complete')
        self.assertEqual(loaded.vf_calls[15]['offset'], -7)

    def test_save_query_fields_and_truncated_vf_value_reach_load_requests(self):
        saved = self.machine(save_vf_count=1, save_vf_value=0x12345)
        saved.run(cores.SAVE_CORE)
        self.assertEqual(saved.u32(saved.profile_buffer+0xa6), 0x12345678)
        loaded = self.machine()
        loaded.source_payload = bytes(saved.uc.mem_read(saved.profile_buffer, cores.profile.PROFILE_SIZE))
        loaded.run(cores.profile.LOAD)
        tx = [r for r in self.writes(loaded) if r['wrapper'] == 'tx']
        self.assertEqual([r['low'] for r in tx], [0x30, 0x87654321, 0x0abcdef0])
        self.assertEqual(loaded.vf_calls, [dict(point=1, offset=0x2345, core=0)])
        self.assertFalse(any(0xa6 <= r['offset'] < 0x2a6 for r in loaded.accesses))

    def test_original_offset_encoding_wraps_before_sign_selection(self):
        expected = {-2098:0x0c200000, -2097:0xf3800000, -1:0xffc00000,
                    0:0, 1:0, 2097:0x0c400000, 2098:0xf3a00000}
        for offset, word in expected.items():
            with self.subTest(offset=offset):
                machine = self.machine(offset=offset)
                self.assertEqual(machine.run(cores.VF)['outcome'], 'returned')
                self.assertEqual(self.writes(machine)[-1]['low'], word)

    def test_current_core_count_overrides_saved_count_and_range_failure_is_late(self):
        machine = self.machine(core_count=2, saved_core_count=0, core_ids=[0])
        self.assertEqual(machine.run(cores.profile.LOAD)['outcome'], 'range-error-boundary')
        self.assertEqual(machine.range_errors[0]['index'], 1)
        self.assertEqual(machine.range_errors[0]['length'], 1)
        self.assertEqual(len(self.writes(machine)), 7)  # four prefix plus first core's three
        self.assertFalse(any(r['offset'] == 0x168c for r in machine.accesses))

    def test_short_read_and_write_errors_do_not_prevent_per_core_side_effects(self):
        for inputs in (dict(actual_read=0, initial_buffer_byte=0), dict(io_mode='write-error')):
            with self.subTest(inputs=inputs):
                machine = self.machine(**inputs)
                self.assertEqual(machine.run(cores.profile.LOAD)['outcome'], 'core-loop-complete')
                writes = self.writes(machine)
                self.assertEqual(len(writes), 7)
                if inputs.get('actual_read') == 0:
                    self.assertEqual([r['low'] for r in writes[-3:]], [0,0,0])
                else:
                    self.assertEqual([r['result'] for r in writes[-3:]], [-1,-1,-1])

    def test_each_core_poll_can_stall_before_the_next_command(self):
        for index, stage in enumerate(('core-0x11','core-0x211','core-0x27'), 1):
            with self.subTest(stage=stage):
                machine = self.machine(io_mode='read-error', fault_stage=stage)
                self.assertEqual(machine.run(cores.profile.LOAD, instruction_limit=5000)['outcome'], 'instruction-limit')
                self.assertEqual(len(self.writes(machine)), 4+index)
                self.assertGreater(sum(r['op'] == 'read' and r['result'] == -1 for r in machine.io), 1)


if __name__ == '__main__':
    unittest.main()
