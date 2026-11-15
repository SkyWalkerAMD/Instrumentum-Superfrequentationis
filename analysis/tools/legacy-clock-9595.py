#!/usr/bin/env python3
"""Original 9595 clock arithmetic, SMB routing and detached worker sequencing."""
import argparse
from collections import Counter
import copy
import hashlib
import importlib.util
import itertools
import json
from pathlib import Path
import platform
import struct

import unicorn

spec = importlib.util.spec_from_file_location('clock_apply',Path(__file__).with_name('legacy-nvl-apply.py'))
apply = importlib.util.module_from_spec(spec)
spec.loader.exec_module(apply)
profile,base = apply.profile,apply.base
PREFIX = '_ZN11clkgen_9595'
WRITE,READ = PREFIX+'6wrbyteEth',PREFIX+'6rdbyteEt'
UPDATE,WORKER = PREFIX+'12update_fodivEf',PREFIX+'16switch_to_buttonEmh15clkgen_9595_R20'
GET_CPU,GET_PCIE = PREFIX+'7get_cpuEv',PREFIX+'8get_pcieEv'
GET_STEP,SET_STEP = PREFIX+'15get_button_stepEv',PREFIX+'15set_button_stepEf'
CTOR,DTOR = PREFIX+'C2Eh',PREFIX+'D2Ev'
THREAD = '_ZNSt6thread11_State_implINS_8_InvokerISt5tupleIJM11clkgen_9595Fvmh15clkgen_9595_R20EPS3_diS4_EEEEE6_M_runEv'
FUNCTIONS = (WRITE,READ,UPDATE,WORKER,GET_CPU,GET_PCIE,GET_STEP,SET_STEP,
             PREFIX+'8prologueEv',apply.CPU_CLK,apply.PCIE_CLK,CTOR,DTOR,THREAD)
FIXTURE = Path(__file__).resolve().parents[1]/'fixtures/legacy-clock-9595.json'
FIXTURE_SHA = 'f234f4cad41b7b0b453e62cd4ef850c4358a682b595ff71e87458fca1f354f65'
START_THREAD = '_ZNSt6thread15_M_start_threadESt10unique_ptrINS_6_StateESt14default_deleteIS1_EEPFvvE@plt'
DETACH = '_ZNSt6thread6detachEv@plt'
BUSES = {
    '_Z13Wr_ECSMB_Wordhht':('ec','select'), '_Z13Wr_ECSMB_Bytehhh':('ec','write'), '_Z13Rd_ECSMB_Bytehh':('ec','read'),
    '_ZN6MB_SMB11SMB_WR_WORDEhit':('mb','select'), '_ZN6MB_SMB11SMB_WR_ByteEhih':('mb','write'), '_ZN6MB_SMB11SMB_RD_ByteEhiRh':('mb','read'),
    '_ZN11RW_MMIO_AMD11SMB_WR_WORDEhit':('amd','select'), '_ZN11RW_MMIO_AMD11SMB_WR_ByteEhih':('amd','write'), '_ZN11RW_MMIO_AMD11SMB_RD_ByteEhiRh':('amd','read')}


def extract(path):
    previous = apply.HELPERS
    try:
        apply.HELPERS = FUNCTIONS
        fixture = apply.extract(path)
    finally:
        apply.HELPERS = previous
    fixture['apply_fixture_sha256'] = apply.FIXTURE_SHA
    fixture['scope'] = ('Original 9595 constructor/destructor, register transport routing, numeric conversion, CPU/PCIe apply, '
        'detached thread thunk and worker; standalone and inside original NVL Load caller. SMB/EC backends and '
        'their constructors, scheduler, usleep, Qt/streams and final refresh are synthetic boundaries. '
        'Worker executes after caller under a deterministic schedule, not a real race/lifetime proof.')
    return fixture


def load_fixture(path=FIXTURE):
    raw = path.read_bytes()
    if hashlib.sha256(raw).hexdigest() != FIXTURE_SHA:
        raise ValueError('9595 fixture hash mismatch')
    fixture = json.loads(raw)
    if fixture['source_elf_sha256'] != base.SOURCE_SHA or fixture['apply_fixture_sha256'] != apply.FIXTURE_SHA:
        raise ValueError('9595 source/dependency mismatch')
    return fixture


class ClockMachine(apply.ApplyMachine):
    def __init__(self, fixture, inputs):
        super().__init__(apply.load_fixture(),copy.deepcopy(inputs),extra_fixtures=(fixture,))
        self.bus_io,self.register_io,self.thread_events,self.sleeps = [],[],[],[]
        self.worker_states = []
        self.clock_entries = {self.entries[name]:name for name in FUNCTIONS}
        self.registers = {int(k,0):v for k,v in inputs.get('registers',{}).items()}
        self.selected = None
        self.clock_object = None
        self.is_worker = False
        self.success_before_workers = []
        self.executed_functions = set()

    def float_bits(self, value):
        return int.from_bytes(struct.pack('<f',value),'little')

    def prepare(self, symbol):
        super().prepare(profile.LOAD)
        self.entry = symbol
        self.clock_object = self.u64(self.control+0x300)
        self.uc.mem_write(self.clock_object,bytes([self.inputs.get('device_address',0xd2),self.inputs.get('backend',0)]))
        self.put32(self.clock_object+4,self.float_bits(self.inputs.get('cached_cpu',100.0)))
        self.put32(self.clock_object+8,self.float_bits(self.inputs.get('cached_pcie',100.0)))
        self.put64(self.clock_object+0x10,self.alloc(0x30))
        self.put64(self.clock_object+0x18,self.alloc(0x98))
        if symbol == profile.LOAD:
            return
        self.phase = 'clock-9595'
        self.reg('rdi',self.clock_object)
        self.uc.reg_write(unicorn.x86_const.UC_X86_REG_XMM0,self.float_bits(self.inputs.get('value',100.0)))
        if symbol in (WRITE,READ):
            self.reg('rsi',self.inputs.get('register',0x1234))
            self.reg('rdx',self.inputs.get('byte',0xa5))
        elif symbol == CTOR:
            self.reg('rsi',self.inputs.get('backend',0))
        elif symbol not in FUNCTIONS:
            raise ValueError('unsupported clock entry')

    def hook(self, uc, pc, size, unused):
        if pc in self.clock_entries:
            name = self.clock_entries[pc]
            self.executed_functions.add(name)
            if name in (READ,WRITE):
                self.register_io.append(dict(operation='read' if name==READ else 'write',
                    register=self.reg('rsi')&0xffff,byte=self.reg('rdx')&255 if name==WRITE else None,
                    worker=self.is_worker))
            if name == WORKER:
                self.thread_events.append(dict(operation='worker-enter',delay=self.reg('rsi'),
                    intermediate=self.reg('rdx')&255,final=self.reg('rcx')&255))
        return super().hook(uc,pc,size,unused)

    def external(self, name):
        if name=='_ZN7QString16fromAscii_helperEPKci' and self.cstring(self.reg('rdi'))=='Applied!':
            self.success_before_workers.append(dict(queued_workers=len(self.worker_states),
                ready_byte=int.from_bytes(self.uc.mem_read(self.clock_object+0x20,1),'little'),
                worker_executed=self.is_worker))
        if name in BUSES:
            bus,operation = BUSES[name]
            device = self.reg('rdi' if bus=='ec' else 'rsi')&255
            command = self.reg('rsi' if bus=='ec' else 'rdx')&255
            value = self.reg('rdx' if bus=='ec' else 'rcx')
            expected = 0xd0 if operation=='select' else 0xd2
            if command != expected:
                raise ValueError('unexpected clock transport command')
            row = dict(bus=bus,operation=operation,device=device,command=command,worker=self.is_worker)
            if bus != 'ec':
                row['backend_pointer'] = self.reg('rdi')
            failure = self.inputs.get('bus_fail',False)
            if operation=='select':
                # Record requested selection even when the synthetic backend
                # returns failure; this models ready data after a failed call.
                self.selected = ((value&255)<<8)|((value>>8)&255)
                row.update(word=value&0xffff,register=self.selected)
            elif operation=='write':
                self.registers[self.selected] = value&255
                row.update(register=self.selected,byte=value&255)
            else:
                reply = self.registers.get(self.selected,self.inputs.get('read_byte',0))&255
                row.update(register=self.selected,byte=reply,delivered=not self.inputs.get('omit_read',False))
                if bus!='ec' and not self.inputs.get('omit_read',False):
                    self.uc.mem_write(value,bytes([reply]))
                if bus=='ec':
                    self.bus_io.append(row)
                    self.ret(reply if not failure else -1)
                    return
            row['result'] = -1 if failure else 0
            self.bus_io.append(row)
            self.ret(row['result'])
            return
        if name == START_THREAD:
            state = self.u64(self.reg('rsi'))
            vt = self.u64(state)
            target = self.u64(vt+16)
            if target != self.entries[THREAD] or self.u64(state+0x20)!=self.entries[WORKER]:
                raise ValueError('unrecognized original detached worker')
            self.worker_states.append(state)
            self.thread_events.append(dict(operation='start-boundary',state_hex=bytes(self.uc.mem_read(state,0x30)).hex(),
                sleep_double=struct.unpack('<d',self.uc.mem_read(state+0x10,8))[0],
                instruction=self.reg('rip'),ready_byte=int.from_bytes(self.uc.mem_read(self.clock_object+0x20,1),'little')))
            # std::thread takes ownership of the unique_ptr; synthetic handle.
            self.put64(self.reg('rsi'),0)
            self.put64(self.reg('rdi'),99)
            self.ret()
            return
        if name == DETACH:
            self.thread_events.append(dict(operation='detach-boundary'))
            self.put64(self.reg('rdi'),0)
            self.ret()
            return
        if name == 'usleep@plt' and self.is_worker:
            self.sleeps.append(self.reg('rdi')&0xffffffff)
            self.ret(-1 if self.inputs.get('sleep_error') else 0)
            return
        if name in ('_ZN6MB_SMBC1Ev','_ZN6MB_SMBC2Ev','_ZN11RW_MMIO_AMDC1Ev','_ZN11RW_MMIO_AMDC2Ev',
                    '_ZN6MB_SMBD1Ev','_ZN6MB_SMBD2Ev','_ZN11RW_MMIO_AMDD1Ev','_ZN11RW_MMIO_AMDD2Ev'):
            self.boundary_calls.append(dict(symbol=name,scope='synthetic backend lifetime boundary'))
            self.ret()
            return
        return super().external(name)

    def run_workers(self):
        results = []
        for state in self.worker_states:
            self.is_worker = True
            self.outcome = None
            before = self.steps
            self.reg('rsp',base.STACK+0xfff8)
            self.put64(self.reg('rsp'),base.STOP)
            self.reg('rdi',state)
            self.uc.emu_start(self.entries[THREAD],base.STOP+1,timeout=5000000,count=10000)
            if self.outcome != 'returned':
                raise ValueError('original detached worker did not return')
            results.append(dict(outcome=self.outcome,steps=self.steps-before))
        self.is_worker = False
        return results

    def destroy_clock(self):
        """Run the original destructor on the object a constructor just made."""
        self.outcome=None
        before=self.steps
        self.reg('rsp',base.STACK+0xfff8)
        self.put64(self.reg('rsp'),base.STOP)
        self.reg('rdi',self.clock_object)
        self.uc.emu_start(self.entries[DTOR],base.STOP+1,timeout=5000000,count=10000)
        if self.outcome!='returned':
            raise ValueError('original clock destructor did not return')
        return dict(outcome=self.outcome,steps=self.steps-before)


def result_float(machine):
    bits=machine.uc.reg_read(unicorn.x86_const.UC_X86_REG_XMM0)&0xffffffff
    return dict(bits=hex(bits),value=struct.unpack('<f',bits.to_bytes(4,'little'))[0])


def observe(machine, result, label, inputs, entry, workers):
    return dict(label=label,inputs=inputs,entry=entry,**result,workers=workers,
        register_operations=machine.register_io,bus_boundaries=machine.bus_io,
        thread_events=machine.thread_events,synthetic_usleep=machine.sleeps,
        object_hex=bytes(machine.uc.mem_read(machine.clock_object,0x21)).hex(),
        float_result=result_float(machine) if entry in (GET_CPU,GET_PCIE,GET_STEP) else None,
        texts=machine.qt_texts,success_before_workers=machine.success_before_workers,
        callee_boundaries=machine.boundary_calls,executed_functions=sorted(machine.executed_functions))


def investigate(fixture):
    rows=[]

    def case(label,inputs,entry,workers=False,destroy=False):
        m=ClockMachine(fixture,inputs)
        result=m.run(entry)
        assert result['outcome']=='returned',(label,inputs,result)
        runs=m.run_workers() if workers else []
        destructor=m.destroy_clock() if destroy else None
        rows.append(observe(m,result,label,inputs,entry,runs))
        rows[-1]['destructor']=destructor
        return m

    for backend in (0,1,2,3,255):
        m=case('constructor-backend-selection',dict(backend=backend),CTOR,destroy=True)
        assert len(m.boundary_calls)==2*int(backend in (1,2))
        assert bytes(m.uc.mem_read(m.clock_object,2))==bytes([0xd2,backend])
    for backend,entry,register in itertools.product((0,1,2),(WRITE,READ),(0x20,0x1234,0xabcd)):
        m=case('byte-transport-routing',dict(backend=backend,register=register,byte=0x1a5,read_byte=0x5a),entry)
        assert [r['operation'] for r in m.bus_io]==['select','write' if entry==WRITE else 'read']
        assert [r['bus'] for r in m.bus_io]==[('ec','mb','amd')[backend]]*2
        assert m.bus_io[0]['word']==((register&255)<<8)|(register>>8)
        assert m.bus_io[1]['byte']==(0xa5 if entry==WRITE else 0x5a)
    dividers = {0:[136,0,0,0],100:[50,0,0,0],100.01:[49,254,184,64],
                -1:[120,0,0,0],655.35:[7,161,39,168],1e12:[0,0,0,0]}
    for backend,value in itertools.product((0,1,2),dividers):
        m=case('divider-mixed-float-arithmetic',dict(backend=backend,value=value),UPDATE)
        assert [(r['register'],r['byte']) for r in m.register_io]==list(zip((0x1e,0x1d,0x1c,0x1b),dividers[value]))
    for entry,addresses in ((GET_CPU,(0x438,0x437,0x436,0x435)),(GET_PCIE,(0x433,0x432,0x431,0x430))):
        for values,expected in (([0,0,0,0],5000.0),([50,0,0,0],100.0),([49,254,184,64],100.01000213623047)):
            inputs=dict(registers={hex(a):v for a,v in zip(addresses,values)})
            m=case('get-clock-fractional-divisor',inputs,entry)
            assert result_float(m)['value']==expected
            assert len([r for r in m.register_io if r['operation']=='write'])==4
    for value in (-1,0,0.099,100,156.2,156.21,200,312.4,312.41,400,624.9,624.91,800,
                  1249,1249.01,1600,2499,2499.01,3200,4999,4999.01,6400,10000,1e12):
        m=case('button-step-quantization',dict(value=value),SET_STEP)
        result=case('button-step-readback',dict(registers={hex(k):v for k,v in m.registers.items()}),GET_STEP)
        assert [r['register'] for r in m.register_io if r['operation']=='write']==[0x40b,0x41b,0x700,0x706,0x20,0x14,0x15,0x1a]
        if value==-1:
            assert m.registers[0x14]==0x5d and m.registers[0x15]==0xfe
            assert result_float(result)['value']>0
    for backend,entry,value in itertools.product((0,1,2),(apply.CPU_CLK,apply.PCIE_CLK),(0,100,101)):
        m=case('apply-original-detached-worker',dict(backend=backend,value=value),entry,True)
        assert m.sleeps==[2620 if value==0 else 0 if value==100 else 26]
        assert [r['byte'] for r in m.register_io if r['worker']]==([125,200] if entry==apply.CPU_CLK else [61,125,200])
        assert bytes(m.uc.mem_read(m.clock_object+0x20,1))==b'\1'
    for entry,key in ((apply.CPU_CLK,'cached_cpu'),(apply.PCIE_CLK,'cached_pcie')):
        m=case('zero-cache-triggers-original-get',dict(value=100,**{key:0}),entry,True)
        assert m.sleeps==[128380]
        assert len([r for r in m.register_io if r['operation']=='read'])==5
    for backend,entry in itertools.product((0,1,2),(apply.CPU_CLK,apply.PCIE_CLK)):
        m=case('failed-smb-and-sleep-still-ready',dict(backend=backend,bus_fail=True,sleep_error=True,value=101),entry,True)
        assert bytes(m.uc.mem_read(m.clock_object+0x20,1))==b'\1'
        assert any(r.get('result')==-1 for r in m.bus_io)
    m=case('delay-narrows-at-usleep',dict(value=1e12),apply.CPU_CLK,True)
    entered=next(r for r in m.thread_events if r['operation']=='worker-enter')
    assert entered['delay']==26199999892684 and m.sleeps==[699387084]
    for backend in (0,1,2):
        m=case('nvl-load-applied-before-clock-workers',dict(backend=backend,external_clock=True,
            clocks=[10001,10002,10003],logical=2),profile.LOAD,True)
        assert m.success_before_workers==[dict(queued_workers=2,ready_byte=0,worker_executed=False)]
        assert len(m.worker_states)==2 and 'Applied!' in m.qt_texts
        assert not any(r['symbol'] in (apply.CPU_CLK,apply.PCIE_CLK) for r in m.boundary_calls)
    return dict(schema=1,source_elf_sha256=base.SOURCE_SHA,fixture_sha256=FIXTURE_SHA,
        apply_fixture_sha256=apply.FIXTURE_SHA,fixture_code_bytes=sum(f['size'] for f in fixture['functions']),
        scope=fixture['scope'],environment=dict(system=platform.system(),python=platform.python_version(),unicorn=unicorn.__version__),
        cases_characterized=len(rows),outcomes=dict(Counter(r['outcome'] for r in rows)),observations=rows)


def main():
    parser=argparse.ArgumentParser(__doc__)
    parser.add_argument('--binary',type=Path)
    parser.add_argument('--export-fixture',type=Path)
    parser.add_argument('--fixture',type=Path,default=FIXTURE)
    parser.add_argument('--output',type=Path)
    args=parser.parse_args()
    if args.binary:
        if not args.export_fixture:
            parser.error('--binary requires --export-fixture')
        fixture=extract(args.binary)
        raw=profile.encoded(fixture)
        args.export_fixture.write_bytes(raw)
        print('fixture SHA '+hashlib.sha256(raw).hexdigest(),flush=True)
    else:
        fixture=load_fixture(args.fixture)
    if args.output:
        report=investigate(fixture)
        args.output.write_bytes(profile.encoded(report))
        print(str(report['cases_characterized'])+' original 9595 clock cases; synthetic transports/scheduling only')
    elif not args.binary:
        parser.error('provide --output')


if __name__=='__main__':
    main()
