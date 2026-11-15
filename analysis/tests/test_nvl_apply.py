"""Full original profile callers and data-loss/error counterexamples; no hardware."""
import importlib.util
from pathlib import Path
import struct
import unittest

spec = importlib.util.spec_from_file_location('nvl_apply', Path(__file__).resolve().parents[1] / 'tools/legacy-nvl-apply.py')
apply = importlib.util.module_from_spec(spec)
spec.loader.exec_module(apply)


class NvlApplyTest(unittest.TestCase):
    def machine(self, **inputs):
        return apply.ApplyMachine(apply.load_fixture(), inputs)

    def test_both_original_callers_finish_with_explicit_boundaries(self):
        for entry, text in ((apply.profile.LOAD,'Applied!'),(apply.profile.SAVE,'Saved!')):
            with self.subTest(entry=entry):
                m = self.machine(core_count=2,logical=2)
                self.assertEqual(m.run(entry)['outcome'],'returned')
                self.assertIn(text,m.qt_texts)
                entered = [r['symbol'] for r in m.function_entries]
                self.assertIn(apply.OCT_GET_CORE,entered)
                self.assertIn(apply.OCT_DTOR,entered)
                self.assertNotIn(apply.OCT_SET_CORE,entered)
                self.assertNotIn(apply.OCT_SET_TRL,entered)

    def test_export_retains_unwritten_stack_bytes(self):
        saved = []
        for seed in (0x5a,0xa5):
            m = self.machine(core_count=2,initial_buffer_byte=seed)
            self.assertEqual(m.run(apply.profile.SAVE)['outcome'],'returned')
            self.assertEqual(len(m.saved_bytes),6386)
            self.assertEqual(m.saved_bytes[:32],bytes([seed])*32)
            self.assertEqual(len(m.saved_defined),172)
            self.assertFalse(set(range(32)) & m.saved_defined)
            saved.append(m)
        self.assertEqual(saved[0].saved_defined,saved[1].saved_defined)
        self.assertTrue(all(saved[0].saved_bytes[i]==saved[1].saved_bytes[i] for i in saved[0].saved_defined))
        untouched = set(range(6386))-saved[0].saved_defined
        self.assertTrue(all(saved[0].saved_bytes[i]==0x5a and saved[1].saved_bytes[i]==0xa5 for i in untouched))

    def test_cancel_happens_after_device_queries(self):
        m = self.machine(cancel=True)
        self.assertEqual(m.run(apply.profile.SAVE)['outcome'],'returned')
        self.assertIsNone(m.saved_bytes)
        dialog = next(r for r in m.boundary_calls if 'getSaveFileName' in r['symbol'])
        self.assertEqual(dialog['msr_writes'],28)
        self.assertEqual(len(apply.ratios.writes(m)),28)
        self.assertIn('File not saved',m.qt_texts)

    def test_stream_write_and_close_failures_still_say_saved(self):
        for inputs in (dict(save_write_error=True),dict(close_error=True)):
            with self.subTest(inputs=inputs):
                m = self.machine(**inputs)
                self.assertEqual(m.run(apply.profile.SAVE)['outcome'],'returned')
                self.assertIn('Saved!',m.qt_texts)
                self.assertIsNotNone(m.saved_bytes)
                if inputs.get('close_error'):
                    self.assertTrue(any(r.get('operation')=='ios.clear' and r['state'] & 4 for r in m.file_events))

    def test_changing_octvb_file_data_changes_only_discarded_vectors(self):
        machines = []
        for seed in (1,113):
            m = self.machine(oct_seed=seed,logical=2)
            self.assertEqual(m.run(apply.profile.LOAD)['outcome'],'returned')
            self.assertIn('Applied!',m.qt_texts)
            machines.append(m)
        first,second = machines
        self.assertEqual(apply.effect_sequence(first),apply.effect_sequence(second))
        self.assertEqual(first.oct_snapshots[0],second.oct_snapshots[0])
        self.assertNotEqual(first.oct_snapshots[1],second.oct_snapshots[1])
        self.assertEqual(first.oct_snapshots[1]['fields']['0x78'],[1])
        self.assertEqual(second.oct_snapshots[1]['fields']['0x78'],[113])

    def test_original_sixteen_point_query_roundtrip_overlaps_adjacent_fields(self):
        saved = self.machine(query_vf_count=16,core_count=2,query_vf_words={'0':0,'1':0x400000})
        self.assertEqual(saved.run(apply.profile.SAVE)['outcome'],'returned')
        self.assertEqual(saved.saved_bytes[0x1693],16)
        self.assertEqual(struct.unpack_from('<h',saved.saved_bytes,0x16b2)[0],86)
        loaded = self.machine(core_count=2,logical=2)
        loaded.source_payload = saved.saved_bytes
        self.assertEqual(loaded.run(apply.profile.LOAD)['outcome'],'returned')
        self.assertEqual(loaded.vf_calls[15]['offset'],2)
        self.assertEqual(loaded.global_vf_calls[-1],dict(point=16,offset=86,domain=2))

    def test_ufs_failed_read_preserves_controlled_stale_bytes(self):
        m = self.machine(io_mode='read-error',minimum=11,maximum=41)
        self.assertEqual(m.run(apply.UFS_SET)['outcome'],'returned')
        write, = apply.ratios.writes(m)
        self.assertEqual((write['requested_msr'],write['low'],write['high']),(0x620,0xa5a50b29,0xa5a5a5a5))
        self.assertTrue(any(r['op']=='read' and r['result']==-1 for r in m.io))

    def test_ufs_routes_selector_and_truncates_without_order_validation(self):
        for selector,cpu in ((-1,3),(0,3),(1,9),(2,9)):
            with self.subTest(selector=selector):
                m = self.machine(ufs_selector=selector,topology_count=2,ufs_cpus=[3,9],minimum=257,maximum=-1)
                self.assertEqual(m.run(apply.UFS_SET)['outcome'],'returned')
                write, = apply.ratios.writes(m)
                self.assertEqual((write['path'],write['low'],write['high']),('/dev/cpu/{}/msr'.format(cpu),0xaabb01ff,0x11223344))

    def test_clock_save_overflow_and_load_external_routing(self):
        saved = self.machine(save_clocks=[655.36,-1,1e12])
        self.assertEqual(saved.run(apply.profile.SAVE)['outcome'],'returned')
        self.assertEqual(struct.unpack_from('<3H',saved.saved_bytes,0x20),(0,65436,0))
        for external in (False,True):
            m = self.machine(external_clock=external,clocks=[10001,10002,10003],logical=2)
            self.assertEqual(m.run(apply.profile.LOAD)['outcome'],'returned')
            calls=[r for r in m.boundary_calls if r['symbol'] in (apply.CPU_CLK,apply.PCIE_CLK)]
            self.assertEqual(len(calls),2 if external else 0)
            if external:
                self.assertEqual({r['binary32_hex'] for r in calls},{'0x42c80a3d','0x42c80f5c'})

    def test_failed_final_writes_and_empty_read_still_say_applied(self):
        for inputs in (dict(io_mode='write-error',fault_phase='wr199'),dict(actual_read=0,initial_buffer_byte=0)):
            with self.subTest(inputs=inputs):
                m = self.machine(logical=2,**inputs)
                self.assertEqual(m.run(apply.profile.LOAD)['outcome'],'returned')
                self.assertIn('Applied!',m.qt_texts)
                if inputs.get('fault_phase'):
                    self.assertEqual([r['result'] for r in apply.ratios.writes(m)[-2:]],[-1,-1])

    def test_topology_overrun_is_harness_boundary_not_original_validation(self):
        m = self.machine(core_count=0,core_ids=list(range(130)),topology_count=130,logical=0)
        self.assertEqual(m.run(apply.profile.LOAD)['outcome'],'profile-access-boundary')
        self.assertGreaterEqual(m.events[-1]['offset'],6386)
        self.assertNotIn('Applied!',m.qt_texts)


if __name__ == '__main__':
    unittest.main()
