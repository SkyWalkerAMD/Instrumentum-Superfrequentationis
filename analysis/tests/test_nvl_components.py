"""Porting counterexamples from original NVL subobjects; no hardware access."""
import importlib.util
from pathlib import Path
import struct
import unittest

spec=importlib.util.spec_from_file_location('nvl_components',Path(__file__).resolve().parents[1]/'tools/legacy-nvl-components.py')
c=importlib.util.module_from_spec(spec);spec.loader.exec_module(c)


class NvlComponentsTest(unittest.TestCase):
    def machine(self,entry=c.TIMING_CTOR,**inputs):
        m=c.ComponentMachine(c.load_fixture(),inputs)
        self.assertEqual(m.run(entry)['outcome'],'returned')
        return m

    def test_compiler_clone_is_selected_by_call_address(self):
        m=self.machine()
        self.assertEqual(m.entries[c.HELPERS[-2]],0x22eeb0)
        self.assertIn(c.HELPERS[-2],m.component_entries)
        self.assertEqual(m.timing_state()['vectors']['0x48']['values'],['tCL','tRCD','tRCD WR','tRP','tRAS','CR'])

    def test_all_descriptors_are_separate_from_unverified_label_binding(self):
        contract=c.portable_contract(c.load_fixture())
        self.assertEqual(len(contract['timing']['descriptors']),125)
        self.assertEqual(len(contract['timing']['constant_vectors']['0x218']['values']),44)
        self.assertIn('Unresolved',contract['timing']['label_bindings'])

    def test_getter_reads_with_default_offsets_even_when_all_flags_are_zero(self):
        m=self.machine()
        self.assertEqual(m.timing_state()['flags'],[0]*22)
        r=m.invoke(c.GET_REG,dict(index=0,mmio_default=0xffffffff))
        self.assertEqual(r['return_int'],127)
        self.assertEqual(m.component_reads[-1]['address'],0x123450000+0x10800+0xe070)

    def test_second_controller_empty_rank_fallback_keeps_channel_offset(self):
        m=self.machine(mmio={'0x12904':2})
        state=m.timing_state()
        self.assertEqual(state['flags'][11:15],[1,1,1,1])
        self.assertEqual(state['base_offsets'],[0x10000,0x800])

    def test_invalid_descriptor_index_precedes_io(self):
        m=self.machine();before=len(m.component_reads)
        self.assertEqual(m.invoke(c.GET_REG,dict(index=-1))['outcome'],'range-error-boundary')
        self.assertEqual(len(m.component_reads),before)

    def test_short_descriptor_performs_read_before_range_error(self):
        m=self.machine();row=m.u64(m.timing_object+0x198)
        m.put64(row+8,m.u64(row)+8);before=len(m.component_reads)
        self.assertEqual(m.invoke(c.GET_REG)['outcome'],'range-error-boundary')
        self.assertEqual(len(m.component_reads),before+1)

    def test_timing_destructor_uses_valid_allocated_buffers(self):
        m=self.machine();before=len(m.frees)
        self.assertEqual(m.invoke(c.TIMING_DTOR)['outcome'],'returned')
        freed=m.frees[before:]
        self.assertGreater(len(freed),125)
        self.assertEqual(len(freed),len({r['pointer'] for r in freed}))

    def test_encoded_mailbox_error_never_reaches_completion(self):
        m=c.ComponentMachine(c.load_fixture(),dict(mmio_mode='encoded-error'))
        self.assertEqual(m.run(c.TIMING_CTOR,instruction_limit=50000)['outcome'],'instruction-limit')
        self.assertEqual(len(m.component_reads),1)

    def test_nova_constructor_queries_but_overwrites_first_result(self):
        for reply in (0,1):
            m=self.machine(c.NOVA_CTOR,reply_low=reply,mmio={'0x5f58':0})
            self.assertEqual(m.nova_state()['flags'],[0,1,1])
            self.assertEqual([r['high'] for r in m.io if r['op']=='write'],[0x80000205,0x80000005])

    def test_nova_read_error_keeps_polling_first_command(self):
        m=c.ComponentMachine(c.load_fixture(),dict(io_mode='read-error'))
        self.assertEqual(m.run(c.NOVA_CTOR,instruction_limit=20000)['outcome'],'instruction-limit')
        self.assertEqual([r['high'] for r in m.io if r['op']=='write'],[0x80000205])

    def test_mem2_busy_exhaustion_returns_data_without_timeout(self):
        m=self.machine(c.MEM2,io_mode='busy-forever',reply_low=0x89abcdef,mask=0x1fffff0ff,shift=36)
        self.assertEqual(len([r for r in m.io if r['op']=='read']),101)
        self.assertEqual(m.reg('rax'),0x089abc0e)

    def test_status_and_ipu_keep_high_half_of_64_bit_reply(self):
        m=self.machine(c.NOVA_CTOR)
        self.assertEqual(m.invoke(c.NOVA+'18get_sa_perf_statusEv',dict(mmio_default=1<<34))['return_u64'],1<<34)
        self.assertEqual(m.invoke(c.NOVA+'13get_ipu_ratioEv')['return_int'],128)

    def test_bandgap_restores_base_only_after_read_returns(self):
        m=self.machine(c.NOVA_CTOR);original=m.u64(m.rw+0x18)
        self.assertEqual(m.invoke(c.NOVA+'14bandgap_bypassEv',dict(mmio_default=2))['return_int'],1)
        self.assertEqual(m.u64(m.rw+0x18),original)
        self.assertEqual(m.component_reads[-1]['address'],0xfe001f64)
        self.assertEqual(m.invoke(c.NOVA+'14bandgap_bypassEv',dict(mmio_mode='no-completion'),budget=10000)['outcome'],'instruction-limit')
        self.assertEqual(m.u64(m.rw+0x18),0xfe000000)

    def test_dll_outputs_and_lvr_rounding(self):
        m=self.machine(c.NOVA_CTOR)
        m.invoke(c.NOVA+'13get_dll_bw_cbERiS0_S0_',dict(mmio_default=(9<<23)|(2<<27)|(3<<21)))
        self.assertEqual(struct.unpack('<3I',m.uc.mem_read(m.outputs,12)),(9,2,3))
        self.assertEqual(m.invoke(c.NOVA+'12GetLvrTargetEijj',dict(raw=511,rail=3))['return_u64'],1995)

    def test_descending_fused_values_wrap_to_large_selected_value(self):
        m=self.machine(c.NOVA_CTOR)
        m.invoke(c.FUSED,dict(mmio={'0x40b0':511|(200<<9),'0x40b4':400|(100<<9)},selector=3201))
        self.assertLess(max(m.flat(m.outputs,4)),1200)
        self.assertEqual(m.flat(m.outputs+24,4),[2098350,2098176])

    def test_fused_replaces_selected_vector(self):
        m=self.machine(c.NOVA_CTOR)
        m.invoke(c.FUSED,dict(mmio={'0x40b0':(200<<18),'0x40b4':(511<<18)},selector=9600,previous_selected=[9]*10))
        self.assertEqual(m.flat(m.outputs+24,4),[712,1198])

    def test_rail_flags_append_across_bool_word_boundary_and_use_special_bit(self):
        m=self.machine(c.NOVA_CTOR)
        m.invoke(c.RAILS,dict(mmio_default=1<<12,previous_flags=[True]*63))
        flags=[True]*4+[False]+[True]*5
        self.assertEqual(m.bools(m.rail_bits),[True]*63+flags)
        m.invoke(c.RAILS,dict(reuse_rail_flags=True,mmio_default=1<<21))
        self.assertEqual(m.bools(m.rail_bits),[True]*63+flags+[False]*4+[True]+[False]*5)

    def test_unknown_fault_modes_are_rejected(self):
        for inputs in (dict(io_mode='typo'),dict(mmio_mode='typo')):
            with self.assertRaises(ValueError):c.ComponentMachine(c.load_fixture(),inputs)

    def test_exported_porting_contract_matches_original_construction(self):
        path=Path(__file__).resolve().parents[1]/'contracts/nvl-components.json'
        self.assertEqual(path.read_bytes(),c.profile.encoded(c.portable_contract(c.load_fixture())))


if __name__=='__main__':unittest.main()
