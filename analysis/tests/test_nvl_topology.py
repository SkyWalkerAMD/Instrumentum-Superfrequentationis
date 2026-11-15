"""Original topology fields, constructor routing and failure-dependent identities."""
import importlib.util
from pathlib import Path
import unittest

spec=importlib.util.spec_from_file_location('nvl_topology',Path(__file__).resolve().parents[1]/'tools/legacy-nvl-topology.py')
topology=importlib.util.module_from_spec(spec);spec.loader.exec_module(topology)


class NvlTopologyTest(unittest.TestCase):
    def machine(self, **inputs):
        return topology.TopologyMachine(topology.load_fixture(),inputs)

    def test_pm_decodes_msr54_and_discards_processor_group_return(self):
        for group in (0,0xffff):
            with self.subTest(group=group):
                m=self.machine(pm_words=[0xffff],pm_high=0xffffffff,processor_groups=[group],cpus=[19])
                self.assertEqual(m.run(topology.PM)['outcome'],'returned')
                self.assertEqual(m.result()['direct_outputs'],[31,255,7])
                self.assertEqual({r['path'] for r in m.io},{'/dev/cpu/19/msr'})
                self.assertEqual([r['offset'] for r in m.io if r['op']=='lseek'],[0x54])
                self.assertFalse(topology.apply.ratios.writes(m))

    def test_empty_cha_function_leaves_outputs_untouched(self):
        for entry in (topology.CHA,topology.COUNT):
            m=self.machine(output_seed=[0x12345678,0x87654321,0xffffffff])
            self.assertEqual(m.run(entry)['outcome'],'returned')
            self.assertEqual(m.result()['direct_outputs'],[0x12345678,0x87654321,0xffffffff])
            self.assertFalse(m.io)

    def test_constructor_stores_stack_seed_in_three_cha_vectors(self):
        for seed in (0x5a,0xa5):
            m=self.machine(pm_words=[0,0x800],stack_seed=seed)
            self.assertEqual(m.run(topology.SLICE)['outcome'],'topology-routing-complete')
            state=m.result()
            self.assertEqual((state['flags'],state['shift']),([1,1,0],8))
            self.assertEqual(state['vectors']['0xdd8'],[0,256])
            for field in ('0xc70','0xc88','0xca0'):
                self.assertEqual(state['vectors'][field],[topology.cores.signed(seed*0x01010101)]*2)

    def test_zero_index_sentinel_changes_ufs_destination(self):
        m=self.machine(pm_words=[0,0,0x800],cpus=[3,9,15])
        self.assertEqual(m.run(topology.SLICE)['outcome'],'topology-routing-complete')
        self.assertEqual(m.result()['ufs_indices'],[1,2])
        observed=[]
        for selector in (0,1):
            ratio,ufs=m.apply_existing_config(selector)
            observed.append((ratio['writes'][0]['high'],ufs['writes'][0]['path']))
        self.assertEqual(observed,[(0x8000002b,'/dev/cpu/9/msr'),(0x8020002b,'/dev/cpu/15/msr')])

    def test_counter_tracks_type_transitions_and_empty_topology_is_allowed(self):
        m=self.machine(pm_words=[0,0x800,0])
        self.assertEqual(m.run(topology.SLICE)['outcome'],'topology-routing-complete')
        self.assertEqual(m.result()['groups'],3)
        m=self.machine(pm_words=[])
        self.assertEqual(m.run(topology.SLICE)['outcome'],'topology-routing-complete')
        self.assertEqual(m.result()['vectors']['0xdd8'],[])
        self.assertEqual(m.result()['shift'],8)

    def test_instance_id_collisions_follow_original_or_and_two_bit_mask(self):
        m=self.machine(pm_words=[0x800,0x200,0,4])
        self.assertEqual(m.run(topology.SLICE)['outcome'],'topology-routing-complete')
        state=m.result()
        self.assertEqual(state['vectors']['0xc28'],[1,0,0,0])
        self.assertEqual(state['vectors']['0xc40'],[0,64,0,0])
        self.assertEqual(state['vectors']['0xc58'],[0,0,0,4])
        self.assertEqual(state['vectors']['0xdd8'],[256,256,0,0])

    def test_failed_later_read_duplicates_previous_cpu_identity(self):
        m=self.machine(pm_words=[0x800,0],io_mode='read-error',fault_read_ordinal=2)
        self.assertEqual(m.run(topology.SLICE)['outcome'],'topology-routing-complete')
        self.assertEqual([r['result'] for r in m.io if r['op']=='read'],[8,-1])
        self.assertEqual(m.result()['vectors']['0xdd8'],[256,256])
        self.assertEqual(m.result()['flags'],[0,1,0])

    def test_short_vectors_throw_and_empty_instance_requires_new_topology(self):
        m=self.machine(index=1,processor_groups=[0])
        self.assertEqual(m.run(topology.PM)['outcome'],'range-error-boundary')
        self.assertFalse(m.io)
        m=self.machine(instance_vectors=[[1],[2],[]])
        self.assertEqual(m.run(topology.INSTANCE)['outcome'],'range-error-boundary')
        m=self.machine(instance_vectors=[[],[],[]])
        self.assertEqual(m.run(topology.INSTANCE)['outcome'],'topology-rebuild-boundary')


if __name__=='__main__':unittest.main()
