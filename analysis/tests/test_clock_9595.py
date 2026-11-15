"""Original external-clock byte encoding and asynchronous completion boundaries."""
import importlib.util
from pathlib import Path
import struct
import unittest

spec=importlib.util.spec_from_file_location('clock_9595',Path(__file__).resolve().parents[1]/'tools/legacy-clock-9595.py')
clock=importlib.util.module_from_spec(spec)
spec.loader.exec_module(clock)


class Clock9595Test(unittest.TestCase):
    def machine(self, **inputs):
        return clock.ClockMachine(clock.load_fixture(),inputs)

    def test_three_transport_routes_swap_register_bytes(self):
        for backend,bus in enumerate(('ec','mb','amd')):
            with self.subTest(bus=bus):
                m=self.machine(backend=backend,register=0xabcd,byte=0x1a5)
                self.assertEqual(m.run(clock.WRITE)['outcome'],'returned')
                self.assertEqual([(r['bus'],r['operation'],r['command']) for r in m.bus_io],[(bus,'select',0xd0),(bus,'write',0xd2)])
                self.assertEqual(m.bus_io[0]['word'],0xcdab)
                self.assertEqual(m.bus_io[1]['byte'],0xa5)

    def test_divider_fractional_bytes_and_zero_special_case(self):
        for value,expected in ((0,[136,0,0,0]),(100.01,[49,254,184,64]),(-1,[120,0,0,0])):
            with self.subTest(value=value):
                m=self.machine(value=value)
                self.assertEqual(m.run(clock.UPDATE)['outcome'],'returned')
                self.assertEqual([(r['register'],r['byte']) for r in m.register_io],list(zip((0x1e,0x1d,0x1c,0x1b),expected)))

    def test_query_writes_prologue_and_reconstructs_fractional_divisor(self):
        for entry,addresses in ((clock.GET_CPU,(0x438,0x437,0x436,0x435)),(clock.GET_PCIE,(0x433,0x432,0x431,0x430))):
            with self.subTest(entry=entry):
                m=self.machine(registers={hex(a):v for a,v in zip(addresses,(49,254,184,64))})
                self.assertEqual(m.run(entry)['outcome'],'returned')
                self.assertEqual(clock.result_float(m)['bits'],'0x42c8051f')
                self.assertEqual([(r['register'],r['byte']) for r in m.register_io[:4]],[(0x40b,16),(0x41b,16),(0x700,254),(0x706,110)])

    def test_negative_button_step_wraps_to_positive_readback(self):
        m=self.machine(value=-1)
        self.assertEqual(m.run(clock.SET_STEP)['outcome'],'returned')
        self.assertEqual((m.registers[0x20],m.registers[0x14],m.registers[0x15]),(0xc9,0x5d,0xfe))
        read=self.machine(registers={hex(k):v for k,v in m.registers.items()})
        self.assertEqual(read.run(clock.GET_STEP)['outcome'],'returned')
        self.assertGreater(clock.result_float(read)['value'],0)

    def test_original_thunk_and_workers_have_distinct_final_sequences(self):
        for entry,expected in ((clock.apply.CPU_CLK,[0x7d,0xc8]),(clock.apply.PCIE_CLK,[0x3d,0x7d,0xc8])):
            with self.subTest(entry=entry):
                m=self.machine(value=101)
                self.assertEqual(m.run(entry)['outcome'],'returned')
                self.assertEqual(bytes(m.uc.mem_read(m.clock_object+0x20,1)),b'\0')
                self.assertFalse(any(r['worker'] for r in m.register_io))
                self.assertEqual(len(m.run_workers()),1)
                self.assertEqual([r['byte'] for r in m.register_io if r['worker']],expected)
                self.assertEqual(m.sleeps,[26])
                self.assertEqual(bytes(m.uc.mem_read(m.clock_object+0x20,1)),b'\1')
                self.assertEqual(struct.unpack('<f',m.uc.mem_read(m.clock_object+(4 if entry==clock.apply.CPU_CLK else 8),4))[0],100.0)

    def test_sleep_and_smb_failures_do_not_prevent_ready_flag(self):
        m=self.machine(backend=1,bus_fail=True,sleep_error=True,value=101)
        self.assertEqual(m.run(clock.apply.CPU_CLK)['outcome'],'returned')
        m.run_workers()
        self.assertEqual(bytes(m.uc.mem_read(m.clock_object+0x20,1)),b'\1')
        self.assertTrue(all(r['result']==-1 for r in m.bus_io))
        self.assertEqual(m.sleeps,[26])

    def test_worker_delay_is_narrowed_to_32_bits(self):
        m=self.machine(value=1e12)
        self.assertEqual(m.run(clock.apply.CPU_CLK)['outcome'],'returned')
        m.run_workers()
        worker=next(r for r in m.thread_events if r['operation']=='worker-enter')
        self.assertEqual(worker['delay'],26199999892684)
        self.assertEqual(m.sleeps,[699387084])

    def test_full_load_can_report_success_while_both_workers_are_queued(self):
        m=self.machine(external_clock=True,clocks=[10001,10002,10003],logical=2)
        self.assertEqual(m.run(clock.profile.LOAD)['outcome'],'returned')
        self.assertIn('Applied!',m.qt_texts)
        self.assertEqual(m.success_before_workers,[dict(queued_workers=2,ready_byte=0,worker_executed=False)])
        self.assertFalse(any(r['symbol'] in (clock.apply.CPU_CLK,clock.apply.PCIE_CLK) for r in m.boundary_calls))
        self.assertEqual(len(m.run_workers()),2)


if __name__=='__main__':
    unittest.main()
