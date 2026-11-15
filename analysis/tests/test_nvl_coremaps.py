"""Original NVL inline-table construction and adjacent-region counterexamples."""
import importlib.util
from pathlib import Path
import unittest

spec=importlib.util.spec_from_file_location('nvl_coremaps',Path(__file__).resolve().parents[1]/'tools/legacy-nvl-coremaps.py')
maps=importlib.util.module_from_spec(spec);spec.loader.exec_module(maps)


class NvlCoreMapsTest(unittest.TestCase):
    def machine(self,**inputs):return maps.CoreMapMachine(maps.load_fixture(),inputs)

    def test_seventeenth_group_writes_into_neighboring_tables(self):
        m=self.machine(flags=[1]*17)
        self.assertEqual(m.run(maps.SLICE)['outcome'],'core-tables-complete')
        self.assertEqual({(r['table'],r['index'],r['offset']) for r in m.overlaps},
                         {(0x7e8,16,0x868),(0x7e8,16,0x86c),(0x8e8,16,0x968),(0x8e8,16,0x96c)})

    def test_full_original_cpu_object_reproduces_neighboring_writes(self):
        m=self.machine(logical=33,cores=33)
        self.assertEqual(m.run(maps.cpu.CTOR)['outcome'],'returned')
        self.assertEqual(m.route_existing_topology()['outcome'],'core-tables-complete')
        self.assertEqual(m.tables()['rows']['0x7e8'][-1],[32,16])
        self.assertEqual(len(m.overlaps),4)

    def test_sixty_fifth_entry_overlaps_main_table_and_counters(self):
        m=self.machine(flags=[1]*65)
        self.assertEqual(m.run(maps.SLICE)['outcome'],'core-tables-complete')
        self.assertTrue(any(r['table']==0x1e8 and r['offset']==0x3e8 for r in m.overlaps))
        self.assertEqual(m.tables()['counters']['0xae8'],64)
        self.assertEqual(m.tables()['counters']['0xaec'],64)

    def test_type1_seventeenth_group_overwrites_counter_fields(self):
        m=self.machine(flags=[0]*17,types=[1]*17,type_groups=2)
        self.assertEqual(m.run(maps.SLICE)['outcome'],'core-tables-complete')
        self.assertEqual(m.tables()['counters']['0xae8'],16)
        self.assertEqual(m.tables()['counters']['0xaec'],16)
        self.assertTrue(any(r['table']==0xa68 and r['offset']==0xae8 for r in m.overlaps))

    def test_exclusion_mask_at_bit64_avoids_adjacent_store(self):
        m=self.machine(flags=[1]*65,group_ids=[0]*65,excluded=[64])
        self.assertEqual(m.run(maps.SLICE)['outcome'],'core-tables-complete')
        self.assertEqual(len(m.tables()['rows']['0x1e8']),64)
        self.assertEqual(m.tables()['rows']['0x1e8'][-1],[63,0])
        self.assertFalse(m.overlaps)

    def test_null_allocation_is_stored_and_slice_finishes(self):
        m=self.machine(calloc_failure=True)
        self.assertEqual(m.run(maps.SLICE)['outcome'],'core-tables-complete')
        self.assertEqual(m.u64(m.config+0x198),0)
        self.assertEqual(m.tables()['counters']['0xb0c'],1)


if __name__=='__main__':unittest.main()
