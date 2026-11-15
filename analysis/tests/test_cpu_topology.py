"""Regression evidence for original topology construction and its NVL consumers."""
import importlib.util
from pathlib import Path
import struct
import unittest

spec=importlib.util.spec_from_file_location('cpu_topology',Path(__file__).resolve().parents[1]/'tools/legacy-cpu-topology.py')
cpu=importlib.util.module_from_spec(spec);spec.loader.exec_module(cpu)


class CpuTopologyTest(unittest.TestCase):
    def machine(self,**inputs):return cpu.CpuTopologyMachine(cpu.load_fixture(),inputs)

    def test_full_constructor_grows_bitvectors_past_one_word_and_destructs(self):
        m=self.machine(logical=65,cores=65)
        self.assertEqual(m.run(cpu.CTOR)['outcome'],'returned')
        state=m.cpu_state()
        self.assertEqual(state['vectors']['0x80'],list(range(65)))
        self.assertEqual(state['bits']['0x58'],[0]*65)
        self.assertEqual(state['bits']['0x120'],[0]*65)
        result=m.destroy()
        self.assertEqual(result['outcome'],'returned')
        self.assertEqual(len(result['frees']),11)
        self.assertEqual(len({r['pointer'] for r in result['frees']}),11)

    def test_smt_mapping_uses_first_core_type_and_assumes_number_order(self):
        m=self.machine(logical=6,cores=4,cpu_types=[64,64,64,64,32,32])
        self.assertEqual(m.run(cpu.CTOR)['outcome'],'returned')
        self.assertEqual(m.cpu_state()['vectors']['0x80'],[0,2,4,5])
        self.assertEqual(m.cpu_state()['bits']['0x58'],[1,1,0,0])
        m=self.machine(logical=6,cores=4,cpu_types=[32,32,64,64,64,64])
        self.assertEqual(m.run(cpu.CTOR)['outcome'],'range-error-boundary')
        self.assertEqual((m.range_errors[0]['index'],m.range_errors[0]['length']),(4,4))

    def test_hwloc_init_failure_depends_on_incoming_register(self):
        for value,mapping in ((2,[0,2]),(4,[0,1,2,3])):
            with self.subTest(value=value):
                m=self.machine(topology_init=-1,incoming_r12=value)
                self.assertEqual(m.run(cpu.CTOR)['outcome'],'returned')
                self.assertEqual(m.cpu_state()['vectors']['0x80'],mapping)
                self.assertNotIn('hwloc_topology_load@plt',m.calls)
        m=self.machine(topology_init=-1,incoming_r12=0)
        self.assertEqual(m.run(cpu.CTOR)['outcome'],'range-error-boundary')

    def test_load_failure_does_not_destroy_hwloc_object(self):
        m=self.machine(topology_load=-1)
        self.assertEqual(m.run(cpu.CTOR)['outcome'],'range-error-boundary')
        self.assertNotIn('hwloc_topology_destroy@plt',m.calls)
        m=self.machine(depth=-1)
        self.assertEqual(m.run(cpu.CTOR)['outcome'],'range-error-boundary')
        self.assertIn('hwloc_topology_destroy@plt',m.calls)

    def test_affinity_failure_still_returns_cpuid_success_on_current_cpu(self):
        m=self.machine(cpu=1,affinity_result=-1,cpu_types=[32,64])
        self.assertEqual(m.run(cpu.CPUID_TX)['outcome'],'returned')
        self.assertEqual(m.reg('rax'),1)
        self.assertEqual(struct.unpack('<4I',m.uc.mem_read(m.cpuid_output,16))[0],0x20000000)
        self.assertEqual(m.affinity_calls,[dict(mask=[1],result=-1,effective_cpu=0)])
        m=self.machine(affinity_result=-1,cpu_types=[32,64,64,64])
        self.assertEqual(m.run(cpu.CTOR)['outcome'],'returned')
        self.assertEqual(m.cpu_state()['vectors']['0x108'],[32]*4)

    def test_affinity_fixed_mask_rejects_negative_and_cpu1024(self):
        for value,mask in ((-1,[]),(1023,[1023]),(1024,[])):
            m=self.machine(cpu=value)
            self.assertEqual(m.run(cpu.AFFINITY)['outcome'],'returned')
            self.assertEqual(m.affinity_calls[0]['mask'],mask)

    def test_cpuid_level_count_is_not_queried_on_mapped_cpu(self):
        m=self.machine(logical=6,cores=4,cpu_types=[64,64,64,64,32,32],
                       levels=[[[0,i+1,0x200,i]] for i in range(6)])
        self.assertEqual(m.run(cpu.CTOR)['outcome'],'returned')
        state=m.cpu_state()
        self.assertEqual(state['vectors']['0x80'],[0,2,4,5])
        self.assertEqual(state['vectors']['0xf0'],[1,2,3,4])

    def test_e_core_without_l3_sets_low_power_mask_and_special_groups(self):
        m=self.machine(nvl=False,cpu_types=[64,64,32,32],caches=[[],[],[],[]])
        self.assertEqual(m.run(cpu.CTOR)['outcome'],'returned')
        state=m.cpu_state()
        self.assertEqual(state['bits']['0x120'],[0,0,1,1])
        self.assertEqual(state['scalars']['0x148'],2)
        self.assertEqual(state['vectors']['0xd8'],[0,0,1,1])
        self.assertFalse(m.io)

    def test_cache_geometry_accumulates_then_stops_at_first_l3(self):
        m=self.machine(caches=[[[0x23,63,15,0],[0x23,63,15,0],[0x43,63,31,0],
                               [0x63,63,63,0],[0x63,63,127,0]]])
        self.assertEqual(m.run(cpu.CACHE)['outcome'],'returned')
        self.assertEqual(struct.unpack('<4Q',m.uc.mem_read(m.cache_output,32)),(0,2048,2048,4096))
        self.assertEqual(len(m.cpuid_calls),4)

    def test_cpuid_and_cache_enumerations_need_harness_budget(self):
        for entry,inputs in ((cpu.CTOR,dict(endless_levels=True)),(cpu.CACHE,dict(endless_caches=True))):
            m=self.machine(**inputs)
            self.assertEqual(m.run(entry,instruction_limit=12000),dict(outcome='instruction-limit',steps=12000))

    def test_failed_msr_read_changes_cluster_boundaries_without_error(self):
        for mode,groups in (('success',[0,1,2,3]),('read-error',[0,0,1,2]),('read-eof',[0,0,1,2])):
            m=self.machine(pm_words=[0,0x800,0,0x800],io_mode=mode,fault_read_ordinal=2)
            self.assertEqual(m.run(cpu.CTOR)['outcome'],'returned')
            self.assertEqual(m.cpu_state()['vectors']['0xd8'],groups)

    def test_empty_nvl_instance_rebuild_reaches_return_and_destructor(self):
        m=self.machine(pm_words=[0,0x800,0x808,0x809],index=2)
        self.assertEqual(m.run(cpu.topology.INSTANCE)['outcome'],'returned')
        self.assertEqual(m.reg('rax'),260)
        self.assertEqual(m.result()['vectors']['0xc28'],[0,1,1,1])
        self.assertIn(cpu.DTOR,m.cpu_entries)
        m=self.machine(logical=0,cores=0)
        self.assertEqual(m.run(cpu.topology.INSTANCE)['outcome'],'range-error-boundary')
        self.assertIn(cpu.DTOR,m.cpu_entries)

    def test_same_cpu_object_routes_nvl_profile_setters(self):
        m=self.machine(logical=6,cores=4,cpu_types=[64,64,64,64,32,32],pm_words=[0,1,2,3,0x800,0x801])
        self.assertEqual(m.run(cpu.CTOR)['outcome'],'returned')
        route=m.route_existing_topology()
        self.assertEqual(route['outcome'],'topology-routing-complete')
        self.assertEqual(route['fields']['vectors']['0xdd8'],[0,2,256,257])
        self.assertEqual(route['fields']['ufs_indices'],[1,2])
        writes=[m.apply_existing_config(i)[1]['writes'][0] for i in (0,1)]
        self.assertEqual([r['path'] for r in writes],['/dev/cpu/2/msr','/dev/cpu/4/msr'])


if __name__=='__main__':unittest.main()
