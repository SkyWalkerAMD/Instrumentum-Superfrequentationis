#!/usr/bin/env python3
"""Execute the original CPU topology constructor with synthetic OS/CPUID/MSR leaves."""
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

spec=importlib.util.spec_from_file_location('cpu_nvl_topology',Path(__file__).with_name('legacy-nvl-topology.py'))
topology=importlib.util.module_from_spec(spec);spec.loader.exec_module(topology)
apply,profile,cores,base=topology.apply,topology.profile,topology.cores,topology.base
CTOR='_ZN18My_Processor_CoresC2Ev'
DTOR='_ZN18My_Processor_CoresD2Ev'
CORE_TYPE='_Z18get_intel_coretypei'
CACHE='_Z14get_cache_sizePmS_S_S_m'
IS_INTEL='_Z7isIntelv'
CPUID_TX='_Z7CpuidTxjPjS_S_S_m'
AFFINITY='_Z20set_process_affinityi'
HELPERS=(CTOR,DTOR,CORE_TYPE,CACHE,IS_INTEL,CPUID_TX,AFFINITY,'_Z13getlogicalcpuv','_Z13thread_reveali')
FIXTURE=Path(__file__).resolve().parents[1]/'fixtures/legacy-cpu-topology.json'
FIXTURE_SHA='a6e5146ff69ea30fe6151ef8c7de37d1ea4812ffe862a89080515fd2c3147b51'
FIELDS=((0x10,2),(0x28,2),(0x40,1),(0x80,4),(0xa0,4),(0xb8,4),(0xd8,4),(0xf0,4),(0x108,1),(0x150,4))


def extract(path):
    previous=apply.HELPERS
    try:
        apply.HELPERS=HELPERS
        result=apply.extract(path)
    finally:
        apply.HELPERS=previous
    result['topology_fixture_sha256']=topology.FIXTURE_SHA
    result['scope']='Complete original My_Processor_Cores constructor/destructor, logical-count and core-type helpers, vendor/cache decoding, CpuidTx and affinity-mask wrapper, with exact-address vector helper closure. sysconf/hwloc/sched_setaffinity, CPUID leaf and libc/MSR leaves are synthetic; no host affinity or hardware execution. Original NVL instance fallback and routing slice reuse the constructed object.'
    return result


def load_fixture(path=FIXTURE):
    raw=path.read_bytes()
    if hashlib.sha256(raw).hexdigest()!=FIXTURE_SHA:
        raise ValueError('CPU topology fixture hash mismatch')
    result=json.loads(raw)
    if result['source_elf_sha256']!=base.SOURCE_SHA or result['topology_fixture_sha256']!=topology.FIXTURE_SHA:
        raise ValueError('CPU topology dependency mismatch')
    return result


class CpuTopologyMachine(topology.TopologyMachine):
    def __init__(self,fixture,inputs):
        inputs=copy.deepcopy(inputs)
        inputs.setdefault('instance_vectors',[[],[],[]])
        if inputs.get('io_mode','success') not in ('success','open-error','seek-error','read-error','read-eof','short-read-4','short-read-7','close-error'):
            raise ValueError('unsupported CPU topology I/O mode')
        apply.ApplyMachine.__init__(self,apply.load_fixture(),inputs,
                                    extra_fixtures=(topology.load_fixture(),fixture))
        self.pm_index=0;self.pm_calls=[];self.constructor_frame=base.STACK+0x8000
        self.affinity_calls=[];self.cpuid_calls=[];self.frees=[];self.topology_objects=[]
        self.effective_cpu=inputs.get('initial_cpu',0)
        self.cpu_entries=[]
        self.cpu_addresses={self.entries[n]:n for n in HELPERS}

    def prepare(self,symbol):
        topology.TopologyMachine.prepare(self,topology.INSTANCE)
        self.uc.mem_write(base.STACK,bytes([self.inputs.get('stack_seed',0xa5)])*0xfff8)
        self.reg('rsp',base.STACK+0xfff8);self.put64(self.reg('rsp'),base.STOP)
        self.uc.reg_write(unicorn.x86_const.UC_X86_REG_R12,self.inputs.get('incoming_r12',0))
        self.uc.mem_write(self.objects['GLOBAL_IS_NVL'],bytes([int(self.inputs.get('nvl',True))]))
        self.entry=symbol;self.phase='cpu-topology'
        self.cpu_object=self.config+0x30
        if symbol==CTOR:
            self.reg('rdi',self.cpu_object)
        elif symbol==topology.INSTANCE:
            self.reg('rdi',self.config);self.reg('rsi',self.inputs.get('index',0))
        elif symbol==CACHE:
            self.cache_output=self.alloc(32)
            for register,offset in zip(('rdi','rsi','rdx','rcx'),range(0,32,8)):
                self.reg(register,self.cache_output+offset)
            self.reg('r8',self.inputs.get('cpu',0))
        elif symbol==CORE_TYPE:
            self.reg('rdi',self.inputs.get('cpu',0))
        elif symbol==AFFINITY:
            self.reg('rdi',self.inputs.get('cpu',0))
        elif symbol==IS_INTEL:
            pass
        elif symbol==CPUID_TX:
            self.reg('rsp',base.STACK+0xff80);self.put64(self.reg('rsp'),base.STOP)
            self.cpuid_output=self.alloc(16)
            self.put32(self.cpuid_output+8,self.inputs.get('subleaf',0))
            self.reg('rcx',self.inputs.get('leaf',0x1a))
            self.reg('rdx',self.cpuid_output);self.reg('r8',self.cpuid_output+4);self.reg('r9',self.cpuid_output+8)
            self.put64(self.reg('rsp')+40,self.cpuid_output+12)
            self.put64(self.reg('rsp')+48,self.inputs.get('cpu',0))
        else:
            raise ValueError('unsupported original CPU topology entry')

    def hook(self,uc,pc,size,unused):
        if pc in self.cpu_addresses:
            name=self.cpu_addresses[pc];self.cpu_entries.append(name)
            if name==CTOR:
                self.cpu_object=self.reg('rdi');self.topology_objects.append(self.cpu_object)
        return super().hook(uc,pc,size,unused)

    def cpu_value(self,name,cpu,default):
        values=self.inputs.get(name)
        if values is None:return default
        if isinstance(values,dict):return values.get(str(cpu),values.get(cpu,default))
        return values[cpu] if 0<=cpu<len(values) else default

    def external(self,name):
        if name=='sysconf@plt':
            if self.reg('rdi')!=0x54:raise ValueError('unexpected sysconf key')
            self.calls.append(name);self.ret(self.inputs.get('logical',4));return
        if name=='hwloc_get_nbobjs_by_depth@plt':
            # The base dispatch fixture defaults to zero; constructor scenarios
            # instead default to the supplied logical count.
            self.calls.append(name)
            if self.reg('rsi')&0xffffffff!=self.inputs.get('depth',3):raise ValueError('unexpected hwloc depth')
            self.ret(self.inputs.get('cores',self.inputs.get('logical',4)));return
        if name=='sched_setaffinity@plt':
            if (self.reg('rdi'),self.reg('rsi'))!=(0,128):raise ValueError('unexpected affinity arguments')
            bits=int.from_bytes(self.uc.mem_read(self.reg('rdx'),128),'little')
            mask=[i for i in range(1024) if bits>>i&1]
            result=self.inputs.get('affinity_result',0)
            if len(mask)!=1 or mask[0] in self.inputs.get('unavailable_cpus',[]):result=-1
            if result==0:self.effective_cpu=mask[0]
            self.affinity_calls.append(dict(mask=mask,result=result,effective_cpu=self.effective_cpu))
            self.ret(result);return
        if name=='_Z5CpuidjPjS_S_S_':
            leaf=self.reg('rcx')&0xffffffff
            pointers=[self.reg('rdx'),self.reg('r8'),self.reg('r9'),self.u64(self.reg('rsp')+40)]
            subleaf=int.from_bytes(self.uc.mem_read(pointers[2],4),'little')
            cpu=self.effective_cpu
            if leaf==0:
                vendor=self.inputs.get('vendor','GenuineIntel').encode('ascii')
                if len(vendor)!=12:raise ValueError('vendor must be exactly twelve bytes')
                b,d,c=struct.unpack('<3I',vendor);values=[0x1f,b,c,d]
            elif leaf==0x1a:
                values=[self.cpu_value('cpu_types',cpu,0x40)<<24,0,0,0]
            elif leaf==0x1f:
                levels=self.cpu_value('levels',cpu,[[0,2,0x200, cpu]])
                values=levels[subleaf] if subleaf<len(levels) else [0,0,0,cpu]
                if self.inputs.get('endless_levels'):values=[0,2,0x200,cpu]
            elif leaf==4:
                caches=self.cpu_value('caches',cpu,[[0x63,63,15,0]])
                values=caches[subleaf] if subleaf<len(caches) else [0,0,0,0]
                if self.inputs.get('endless_caches'):values=[0x23,63,15,0]
            else:
                raise ValueError('unexpected synthetic CPUID leaf '+hex(leaf))
            self.cpuid_calls.append(dict(cpu=cpu,leaf=leaf,subleaf=subleaf,values=values))
            for pointer,value in zip(pointers,values):self.put32(pointer,value)
            self.ret(1);return
        if name=='strcmp@plt':
            left,right=self.cstring(self.reg('rdi')),self.cstring(self.reg('rsi'))
            self.ret((left>right)-(left<right));return
        if name=='read@plt' and self.requested_msr==0x54:
            cpu=int(self.device_path.split('/')[3])
            before=self.inputs.get('reply_low',0),self.inputs.get('reply_high',0)
            self.inputs['reply_low']=self.cpu_value('pm_words',cpu,0)
            self.inputs['reply_high']=self.inputs.get('pm_high',0)
            try:return cores.CoreMachine.external(self,name)
            finally:self.inputs['reply_low'],self.inputs['reply_high']=before
        if name=='_ZdlPvm@plt':
            ptr,size=self.reg('rdi'),self.reg('rsi')
            if ptr not in self.allocations or ptr in self.deleted:raise ValueError('invalid topology deallocation')
            self.deleted.append(ptr);self.frees.append(dict(pointer=ptr,size=size))
            self.ret();return
        return super().external(name)

    def cpu_state(self):
        obj=self.cpu_object
        result=dict(scalars={hex(o):int.from_bytes(self.uc.mem_read(obj+o,4),'little')
                            for o in (0,4,8,0x98,0xd0,0x148,0x14c)},vectors={},bits={})
        for offset,width in FIELDS:
            first,last=self.u64(obj+offset),self.u64(obj+offset+8)
            if not 0<=last-first<=8192 or (last-first)%width:raise ValueError('invalid topology vector')
            raw=bytes(self.uc.mem_read(first,last-first)) if last>first else b''
            result['vectors'][hex(offset)]=[int.from_bytes(raw[i:i+width],'little') for i in range(0,len(raw),width)]
        for offset in (0x58,0x120):
            first,last=self.u64(obj+offset),self.u64(obj+offset+16)
            count=(last-first)*8+int.from_bytes(self.uc.mem_read(obj+offset+24,4),'little')
            if not 0<=count<=8192:raise ValueError('invalid topology bitvector')
            raw=int.from_bytes(self.uc.mem_read(first,(count+7)//8),'little') if count else 0
            result['bits'][hex(offset)]=[raw>>i&1 for i in range(count)]
        return result

    def resume(self,symbol,budget=400000):
        self.entry=symbol;self.outcome=None
        before=self.steps
        self.uc.emu_start(self.entries[symbol],base.STOP+1,timeout=15000000,count=budget)
        if self.outcome is None:
            if self.steps-before!=budget:raise ValueError('unexpected CPU emulation timeout')
            self.outcome='instruction-limit'
        return dict(outcome=self.outcome,steps=self.steps-before)

    def destroy(self):
        before=len(self.frees)
        self.reg('rsp',base.STACK+0xfff8);self.put64(self.reg('rsp'),base.STOP)
        self.reg('rdi',self.cpu_object)
        result=self.resume(DTOR)
        result['frees']=self.frees[before:]
        return result

    def route_existing_topology(self):
        """Continue the previous NVL slice without replacing the CPU object."""
        self.uc.mem_write(self.config+0xae8,bytes(0x34))
        self.uc.mem_write(self.config+0xc28,bytes(0x1c8))
        stack=self.constructor_frame
        self.uc.mem_write(stack,bytes([self.inputs.get('stack_seed',0xa5)])*0x3000)
        self.reg('rsp',stack);self.uc.reg_write(unicorn.x86_const.UC_X86_REG_R12,self.config)
        self.put64(stack,self.cpu_object)
        for offset,field in zip(range(0x1030,0x1068,8),topology.VECTORS[:7]):self.put64(stack+offset,self.config+field)
        self.put64(stack+0xf28,self.config+0xcd0);self.put64(stack+0xf30,self.config+0xce8)
        result=self.resume(topology.SLICE)
        result['fields']=self.result()
        return result


def investigate(fixture):
    rows=[];executed=set()

    def trace(values):
        return dict(count=len(values),sha256=hashlib.sha256(profile.encoded(values)).hexdigest(),
                    samples=values if len(values)<=24 else values[:12]+values[-12:])

    def case(label,inputs,entry=CTOR,expected='returned',budget=400000,routing=False):
        m=CpuTopologyMachine(fixture,inputs);result=m.run(entry,instruction_limit=budget)
        assert result['outcome']==expected,(label,inputs,result)
        row=dict(label=label,entry=entry,inputs=inputs,**result,return_int=m.reg('rax')&0xffffffff,
                 range_errors=list(m.range_errors),hwloc_calls=[n for n in m.calls if n.startswith('hwloc_')])
        if entry in (CTOR,topology.INSTANCE):row['cpu_state']=m.cpu_state()
        if entry==topology.INSTANCE:row['fields']=m.result()
        if entry==CACHE:row['cache_bytes']=list(struct.unpack('<4Q',m.uc.mem_read(m.cache_output,32)))
        if entry==CPUID_TX:row['cpuid_outputs']=list(struct.unpack('<4I',m.uc.mem_read(m.cpuid_output,16)))
        if routing:
            row['nvl_routing']=m.route_existing_topology()
            assert row['nvl_routing']['outcome']=='topology-routing-complete'
            row['setters']=[dict(selector=i,operations=m.apply_existing_config(i)) for i in (0,1)]
        if entry==CTOR and expected=='returned':
            row['destructor']=m.destroy();assert row['destructor']['outcome']=='returned'
        executed.update(m.cpu_entries)
        row.update(cpuid=trace(m.cpuid_calls),affinity=trace(m.affinity_calls),msr_io=m.io,
                   final_effective_cpu=m.effective_cpu,executed_functions=sorted(set(m.cpu_entries)))
        rows.append(row)
        return row

    # Counts and C++ bit-vector boundaries; non-NVL grouping takes another path.
    for count,nvl in itertools.product((0,1,2,3,4,8,63,64,65),(False,True)):
        r=case('equal-logical-and-hwloc-count',dict(logical=count,cores=count,nvl=nvl))
        state=r['cpu_state']
        assert state['vectors']['0x80']==list(range(count))
        assert state['bits']['0x58']==[0]*count and state['bits']['0x120']==[0]*count
        assert state['scalars']['0xd0']==count
        assert 'hwloc_topology_destroy@plt' in r['hwloc_calls']
    for types,nvl in itertools.product(([64,64,64,64,32,32],[64,64,32,32,64,64],[32,32,64,64,64,64]),(False,True)):
        expected='range-error-boundary' if types[0]==32 else 'returned'
        r=case('smt-mapping-depends-on-core-order',dict(logical=6,cores=4,cpu_types=types,nvl=nvl),expected=expected)
        assert r['cpu_state']['vectors']['0x80']==([0,2,3,4] if types[0]==32 else [0,2,3,4] if types[2]==32 else [0,2,4,5])
    for count in (0,1,2,3,4,5,8):
        r=case('hwloc-count-mismatch',dict(logical=4,cores=count),expected='returned' if count in (2,4) else 'range-error-boundary')
        if count in (2,4):assert r['cpu_state']['vectors']['0x80']==([0,2] if count==2 else [0,1,2,3])
    for incoming in (-1,0,1,2,3,4,5,8):
        r=case('hwloc-init-failure-uses-incoming-r12',dict(topology_init=-1,incoming_r12=incoming),
               expected='returned' if incoming in (2,4) else 'range-error-boundary')
        assert r['hwloc_calls']==['hwloc_topology_init@plt']
    for inputs in (dict(topology_load=-1),dict(depth=-1),dict(depth=-2)):
        r=case('hwloc-failure-without-usable-mask',inputs,expected='range-error-boundary')
        assert ('hwloc_topology_destroy@plt' in r['hwloc_calls'])==('topology_load' not in inputs)
    r=case('negative-sysconf-count',dict(logical=-1,cores=0))
    assert r['cpu_state']['scalars']['0x0']==0xffffffff and r['cpu_state']['vectors']['0x80']==[]

    for cpu,result in itertools.product((-1,0,1,63,64,1023,1024),(0,-1)):
        r=case('original-affinity-mask-width',dict(cpu=cpu,affinity_result=result),AFFINITY)
        request=r['affinity']['samples'][0]
        assert request['mask']==([cpu] if 0<=cpu<1024 else [])
        assert request['result']==(result if 0<=cpu<1024 else -1)
    for cpu in (-1,0,1,1023,1024):
        r=case('cpuidtx-returns-success-after-affinity-failure',dict(cpu=cpu,initial_cpu=0,affinity_result=-1,cpu_types=[32,64]),CPUID_TX)
        assert r['return_int']==1 and r['cpuid_outputs'][0]==0x20000000
        assert r['final_effective_cpu']==0
    for failed in (False,True):
        r=case('failed-affinity-repeats-current-core-type',dict(cpu_types=[32,64,64,64],affinity_result=-1 if failed else 0))
        assert r['cpu_state']['vectors']['0x108']==([32]*4 if failed else [32,64,64,64])
    for cpu in (0,1,2,3):
        r=case('core-type-high-byte-and-thread-reveal',dict(cpu=cpu,cpu_types=[0,32,64,255]),CORE_TYPE)
        assert r['return_int']==[0,32,64,255][cpu] and r['final_effective_cpu']==cpu
    for vendor in ('GenuineIntel','AuthenticAMD','GenuineInteL'):
        r=case('vendor-check-always-selects-cpu1',dict(vendor=vendor),IS_INTEL)
        assert (r['return_int']&255)==int(vendor=='GenuineIntel') and r['final_effective_cpu']==1

    levels_by_cpu=[[[0,i+1,0x200,i]] for i in range(6)]
    r=case('cpuid-level-count-and-mapped-cpu-use-different-indices',dict(logical=6,cores=4,cpu_types=[64,64,64,64,32,32],levels=levels_by_cpu))
    assert r['cpu_state']['vectors']['0x80']==[0,2,4,5] and r['cpu_state']['vectors']['0xf0']==[1,2,3,4]
    for level,count in itertools.product((0,1,2,10,11),(0,1,2,0x10003)):
        r=case('cpuid-level-filter-and-ebx-truncation',dict(levels=[[[0,count,level<<8,0]]]*4))
        assert r['cpu_state']['vectors']['0xf0']==[count&0xffff if level==2 else 0]*4
    r=case('last-type2-cpuid-level-wins',dict(levels=[[[0,3,0x200,0],[0,5,0x200,0]]]*4))
    assert r['cpu_state']['vectors']['0xf0']==[5]*4
    case('cpuid-level-enumeration-has-no-retry-bound',dict(endless_levels=True),expected='instruction-limit',budget=12000)

    # Deterministic cache geometry and the E-core/no-L3 classification branch.
    for level in range(8):
        r=case('cache-level-accumulator',dict(caches=[[[3|(level<<5),63,15,0]]]),CACHE)
        expected=[0]*4
        if level<4:expected[level]=1024
        assert r['cache_bytes']==expected
    for entry,expected in (([0x10,63,15,0],[0,0,0,0]),([0x63,63,0xffffffff,0],[0,0,0,0]),
                           ([0x63,0xffffffff,0xfffffffe,0],[0,0,0,((1<<32)-1)*(1<<32)])):
        r=case('cache-termination-and-geometry-width',dict(caches=[[entry]]),CACHE)
        assert r['cache_bytes']==expected
    r=case('cache-stops-at-first-level3',dict(caches=[[[0x23,63,15,0],[0x23,63,15,0],[0x43,63,31,0],[0x63,63,63,0],[0x63,63,127,0]]]),CACHE)
    assert r['cache_bytes']==[0,2048,2048,4096] and r['cpuid']['count']==4
    case('cache-enumeration-has-no-retry-bound',dict(endless_caches=True),CACHE,'instruction-limit',12000)
    for nvl,has_l3 in itertools.product((False,True),(False,True)):
        r=case('e-core-without-l3-enters-special-grouping',dict(cpu_types=[64,64,32,32],nvl=nvl,caches=[[[0x63,63,15,0]]] *4 if has_l3 else [[],[],[],[]]))
        assert r['cpu_state']['bits']['0x120']==([0]*4 if has_l3 else [0,0,1,1])
        assert r['cpu_state']['scalars']['0x148']==(0 if has_l3 else 2)

    for words,groups in (([0,1,2,3],[0,0,1,1]),([0,0,0,0],[0,0,1,1]),([0,8,16,24],[0,1,2,3]),([0,0x800,0,0x800],[0,1,2,3])):
        r=case('msr54-changes-original-cluster-grouping',dict(pm_words=words))
        assert r['cpu_state']['vectors']['0xd8']==groups
    for mode in ('read-error','read-eof','short-read-4','short-read-7'):
        r=case('failed-or-short-second-msr54-read',dict(pm_words=[0,0x800,0,0x800],io_mode=mode,fault_read_ordinal=2))
        assert r['cpu_state']['vectors']['0xd8']==([0,0,1,2] if mode in ('read-error','read-eof') else [0,1,2,3])
    for mode in ('open-error','seek-error','close-error'):
        case('unchecked-msr54-libc-failure',dict(io_mode=mode))
    for nvl in (False,True):
        r=case('non-nvl-group-id-skips-after-four-entries',dict(logical=9,cores=9,nvl=nvl))
        assert r['cpu_state']['vectors']['0xd8']==([0,0,1,1,2,2,3,3,4] if nvl else [0,0,0,0,2,2,2,2,3])

    for index in (0,1,2,3,4,-1):
        expected='returned' if 0<=index<4 else 'range-error-boundary'
        r=case('nvl-empty-instance-original-rebuild',dict(pm_words=[0,0x800,0x808,0x809],index=index),topology.INSTANCE,expected)
        assert DTOR in r['executed_functions']
        assert r['fields']['vectors']['0xc28']==[0,1,1,1]
        if expected=='returned':assert r['return_int']==[0,256,260,261][index]
    case('nvl-empty-instance-rebuild-of-empty-machine',dict(logical=0,cores=0),topology.INSTANCE,'range-error-boundary')
    for seed in (0,0x5a,0xa5):
        r=case('constructed-cpu-to-nvl-config-and-original-setters',dict(logical=6,cores=4,cpu_types=[64,64,64,64,32,32],pm_words=[0,1,2,3,0x800,0x801],stack_seed=seed),routing=True)
        assert r['nvl_routing']['fields']['vectors']['0xdd8']==[0,2,256,257]
        assert r['nvl_routing']['fields']['ufs_indices']==[1,2]
        paths=[r['setters'][i]['operations'][1]['writes'][0]['path'] for i in (0,1)]
        assert paths==['/dev/cpu/2/msr','/dev/cpu/4/msr']
    assert executed==set(HELPERS),(set(HELPERS)-executed)
    return dict(schema=1,source_elf_sha256=base.SOURCE_SHA,fixture_sha256=FIXTURE_SHA,
                environment=dict(system=platform.system(),python=platform.python_version()),
                fixture_functions=len(fixture['functions']),fixture_code_bytes=sum(f['size'] for f in fixture['functions']),
                cases_characterized=len(rows),outcomes=dict(Counter(r['outcome'] for r in rows)),
                executed_functions=sorted(executed),
                scope=fixture['scope'],limitations=[
                    'Unchanged original instructions characterize behavior; defects in the original executable are not patched.',
                    'OS topology, CPU availability, affinity results, CPUID registers and MSR/libc results are synthetic.',
                    'Failed synthetic affinity preserves a chosen current CPU; real scheduling and migration are not modeled.',
                    'Exceptions stop at the original throw call; unwinding and bad_alloc paths are not executed.',
                    'Two original enumeration loops are stopped by the harness instruction budget, not claimed to terminate.',
                    'NVL integration continues a prepared constructor slice and two original setters, not the entire NVL constructor.',
                    'Raw fields and injected bit patterns do not establish real hardware legal domains or register meanings.'],cases=rows)


def main():
    parser=argparse.ArgumentParser(__doc__)
    parser.add_argument('--binary',type=Path);parser.add_argument('--export-fixture',type=Path)
    parser.add_argument('--fixture',type=Path,default=FIXTURE);parser.add_argument('--output',type=Path)
    args=parser.parse_args()
    if args.binary:
        if not args.export_fixture:parser.error('--binary requires --export-fixture')
        fixture=extract(args.binary);raw=profile.encoded(fixture);args.export_fixture.write_bytes(raw)
        print('fixture SHA '+hashlib.sha256(raw).hexdigest(),flush=True)
    else:fixture=load_fixture(args.fixture)
    if args.output:
        report=investigate(fixture);args.output.write_bytes(profile.encoded(report))
        print(str(report['cases_characterized'])+' original CPU topology cases; synthetic OS/CPUID/MSR only')
    elif not args.binary:parser.error('provide --output')


if __name__=='__main__':main()
