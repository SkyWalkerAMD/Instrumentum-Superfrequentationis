"""Original NVL ratio bytes and failure counterexamples, without hardware or Qt."""
import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location('ratios', Path(__file__).resolve().parents[1] / 'tools/legacy-nvl-ratios.py')
ratios = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ratios)


class NvlRatiosTest(unittest.TestCase):
    def machine(self, **inputs):
        return ratios.RatioMachine(ratios.load_fixture(), inputs)

    def test_four_file_groups_reach_32_cpu_zero_commands(self):
        m = self.machine(core_count=1)
        self.assertEqual(m.run(ratios.profile.LOAD)['outcome'], 'ratio-load-complete')
        writes = ratios.writes(m)[-32:]
        self.assertEqual(len(ratios.writes(m)), 39)
        self.assertEqual([writes[i]['high'] for i in (0,7,8,15,16,23,24,31)],
                         [0x8000202b,0x9000272b,0x8000402b,0x9000472b,
                          0x8400202b,0x9400272b,0x8400402b,0x9400472b])
        self.assertEqual([r['low'] for r in writes],
                         [g['first'][i] | (g['second'][i] << 8) for g in ratios.groups() for i in range(8)])
        self.assertTrue(all(r['path'] == '/dev/cpu/0/msr' and r['requested_msr'] == 0x150 for r in writes))
        self.assertEqual(sorted(r['offset'] for r in m.ratio_accesses), list(range(0x1638,0x1678)))

    def test_set_truncates_both_columns_and_ignores_ninth_entry(self):
        m = self.machine(first=[-1,256,257,511,512,0x12345,-256,-257,999], second=[256,-1,257,0,511,512,-256,-257,888])
        self.assertEqual(m.run(ratios.SET)['outcome'], 'returned')
        self.assertEqual([r['low'] for r in ratios.writes(m)],
                         [0xff,0xff00,0x0101,0xff,0xff00,0x45,0,0xffff])

    def test_short_vector_throws_after_prior_writes(self):
        for key in ('first','second'):
            with self.subTest(key=key):
                m = self.machine(**{key:[3]*3})
                self.assertEqual(m.run(ratios.SET)['outcome'], 'range-error-boundary')
                self.assertEqual(len(ratios.writes(m)), 3)
                self.assertEqual((m.range_errors[0]['index'],m.range_errors[0]['length']), (3,3))
                self.assertFalse(any(r['high'] & 0x10000000 for r in ratios.writes(m)))

    def test_current_config_changes_routing_and_shift_32_aliases_zero(self):
        observed = []
        for flags in (dict(),dict(flag_b10=1),dict(flag_b10=255),dict(shift_e18=1),dict(shift_e18=32)):
            m = self.machine(**flags)
            m.run(ratios.SET)
            observed.append(ratios.writes(m)[0]['high'])
        self.assertEqual(observed, [0x8000202b,0x8000002b,0x801fc02b,0x8000402b,0x8000202b])

    def test_get_clears_existing_vectors_and_executes_original_growth(self):
        for values in ([],[999]*16):
            with self.subTest(length=len(values)):
                m = self.machine(first=values,second=values)
                self.assertEqual(m.run(ratios.GET)['outcome'], 'returned')
                self.assertEqual([m.vector_values(p) for p in m.vector_ptrs],
                                 [list(range(0x30,0x38)),list(range(0x70,0x78))])
                self.assertEqual([r['low'] for r in ratios.writes(m)], [0]*8)
                self.assertEqual(ratios.writes(m)[-1]['high'], 0x8000272a)

    def test_failed_extra_read_returns_poll_data_and_stall_leaves_partial_vectors(self):
        m = self.machine(io_mode='read-error',fault_read=2,poll_replies=[0x1122]*8,final_replies=[0x3344]*8)
        self.assertEqual(m.run(ratios.GET)['outcome'], 'returned')
        self.assertEqual([m.vector_values(p) for p in m.vector_ptrs], [[0x22]*8,[0x11]*8])
        self.assertEqual([r['result'] for r in m.io if r['op']=='read'], [8,-1]*8)
        m = self.machine(io_mode='read-error',fault_slot=3)
        self.assertEqual(m.run(ratios.GET,instruction_limit=8000)['outcome'], 'instruction-limit')
        self.assertEqual([m.vector_values(p) for p in m.vector_ptrs], [[0x30,0x31,0x32],[0x70,0x71,0x72]])

    def test_save_prefix_writes_before_parsing_and_roundtrip_loses_high_bytes(self):
        saved = self.machine(save_values=[i*257 for i in range(64)],qt_refcount=1,initial_buffer_byte=0)
        self.assertEqual(saved.run(ratios.SAVE_RATIO)['outcome'], 'ratio-save-prefix-complete')
        self.assertEqual([r['high'] for r in ratios.writes(saved)], [0x80000014,0x80000015])
        self.assertEqual(len(saved.qt_parses), 64)
        self.assertTrue(all(p['ok_pointer']==0 and p['msr_writes_before']==2 for p in saved.qt_parses))
        self.assertEqual(bytes(saved.uc.mem_read(saved.profile_buffer+0x1638,64)), bytes(range(64)))
        loaded = self.machine(core_count=0)
        loaded.source_payload = bytes(saved.uc.mem_read(saved.profile_buffer,ratios.profile.PROFILE_SIZE))
        self.assertEqual(loaded.run(ratios.profile.LOAD)['outcome'], 'ratio-load-complete')
        self.assertEqual([r['low'] for r in ratios.writes(loaded)[-32:]],
                         [(16*g+i) | ((16*g+8+i) << 8) for g in range(4) for i in range(8)])

    def test_missing_file_bytes_and_write_errors_still_reach_last_ratio_slot(self):
        for inputs in (dict(actual_read=0,initial_buffer_byte=0),dict(io_mode='write-error',fault_stage='ratio-set')):
            with self.subTest(inputs=inputs):
                m = self.machine(core_count=0,**inputs)
                self.assertEqual(m.run(ratios.profile.LOAD)['outcome'], 'ratio-load-complete')
                self.assertEqual(len(ratios.writes(m)),36)
                if inputs.get('actual_read') == 0:
                    self.assertEqual([r['low'] for r in ratios.writes(m)[-32:]], [0]*32)
                else:
                    self.assertEqual([r['result'] for r in ratios.writes(m)[-32:]], [-1]*32)

    def test_late_ratio_poll_stalls_after_all_32_write_attempts(self):
        m = self.machine(core_count=0,io_mode='read-error',fault_stage='ratio-set',fault_group=4,fault_slot=7)
        self.assertEqual(m.run(ratios.profile.LOAD,instruction_limit=20000)['outcome'], 'instruction-limit')
        self.assertEqual(len(ratios.writes(m)),36)
        self.assertEqual(ratios.writes(m)[-1]['high'],0x9400472b)


if __name__ == '__main__':
    unittest.main()
