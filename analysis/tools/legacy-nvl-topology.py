#!/usr/bin/env python3
"""Original NVL topology-routing constructor slice and MSR54 decoding."""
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

from capstone import Cs,CS_ARCH_X86,CS_MODE_64
from capstone.x86 import X86_OP_MEM,X86_REG_RIP
import unicorn

spec=importlib.util.spec_from_file_location('topology_apply',Path(__file__).with_name('legacy-nvl-apply.py'))
apply=importlib.util.module_from_spec(spec);spec.loader.exec_module(apply)
profile,cores,base=apply.profile,apply.cores,apply.base
CTOR='_ZN11NVL_MEM_CFGC2Ev'
PM='_ZN11NVL_MEM_CFG17get_pm_logical_idER18My_Processor_CoresiRiS2_S2_'
GNR_PM='_ZN14GNR_SP_MEM_CFG17get_pm_logical_idER18My_Processor_CoresiRiS2_S2_'
CHA='_ZN11NVL_MEM_CFG15get_cha_mesh_idER18My_Processor_CoresiRiS2_S2_'
COUNT='_ZN11NVL_MEM_CFG14get_numccd_iodEv'
INSTANCE='_ZN11NVL_MEM_CFG15get_instance_idEi'
GROUP='_ZN18My_Processor_Cores9get_GroupEi'
MAX_BITS='_Z17max_valuefrombitsm'
SLICE='nvl-constructor-topology-routing'
SMALL=(PM,GNR_PM,CHA,COUNT,INSTANCE,GROUP,MAX_BITS)
SPANS=((SLICE,0x2bc5e0,0x2bcbbc),('nvl-constructor-topology-branches',0x2bd001,0x2bd03e),
       ('nvl-constructor-topology-range-error',0x2bd078,0x2bd089),
       ('nvl-constructor-instance-emplace',0x29f500,0x29f525))
ENDS=(0x2bcbbc,)
VECTORS=(0xc28,0xc40,0xc58,0xc70,0xc88,0xca0,0xcb8,0xcd0,0xce8,0xdd8)
FIXTURE=Path(__file__).resolve().parents[1]/'fixtures/legacy-nvl-topology.json'
FIXTURE_SHA='488ab3874cf9a711723af22264575cd928849f829d3e520c46ca9ace4680dd2a'


def extract(path):
    previous=apply.HELPERS
    try:
        apply.HELPERS=SMALL+(CTOR,)
        source=apply.extract(path)
    finally:
        apply.HELPERS=previous
    functions=[f for f in source['functions'] if f['symbol'] in SMALL]
    for name,start,end in SPANS:
        fn=next(f for f in source['functions'] if f['address']<=start<end<=f['address']+f['size'])
        code=bytes.fromhex(fn['code_hex'])[start-fn['address']:end-fn['address']]
        functions.append(dict(symbol=name,address=start,size=len(code),code_hex=code.hex(),
            code_sha256=hashlib.sha256(code).hexdigest(),calls=[r for r in fn['calls'] if start<=r['instruction']<end]))
    # Include the exact-address standard-vector helper closure, never a
    # same-named .isra clone from another compilation unit.
    for fn in functions:
        for call in fn['calls']:
            target=next((f for f in source['functions'] if f['address']==call.get('target') and f['symbol'].startswith('_ZNSt6vector')),None)
            if target is not None and target['address'] not in {f['address'] for f in functions}:
                functions.append(target)
    referenced=set();decoder=Cs(CS_ARCH_X86,CS_MODE_64);decoder.detail=True
    for fn in functions:
        for instruction in decoder.disasm(bytes.fromhex(fn['code_hex']),fn['address']):
            for operand in instruction.operands:
                if operand.type==X86_OP_MEM and operand.mem.base==X86_REG_RIP:
                    referenced.add(instruction.address+instruction.size+operand.mem.disp)
    return dict(schema=1,source_elf_sha256=base.SOURCE_SHA,apply_fixture_sha256=apply.FIXTURE_SHA,
        functions=functions,literals=[r for r in source['literals'] if r['address'] in referenced],
        objects={k:v for k,v in source['objects'].items() if v['address'] in referenced},
        data=[r for r in source['data'] if r['address'] in referenced],
        relocations=[r for r in source['relocations'] if r['address'] in referenced],
        scope='Original NVL constructor topology-routing slice 0x2bc5e0..0x2bcbbc with out-of-line branches, '
          'PM/GNR decoding, empty CHA/count stubs, instance-ID calculation and original vector growth. '
          'Prepared constructor frame/zero-initialized fields and hwloc-derived topology are synthetic. '
          'Timing/nova_lake subconstructors and empty-vector topology rebuild are explicit boundaries. '
          'Stops before remaining core/mask tables, not a full configuration constructor.')


def load_fixture(path=FIXTURE):
    raw=path.read_bytes()
    if hashlib.sha256(raw).hexdigest()!=FIXTURE_SHA:
        raise ValueError('NVL topology fixture hash mismatch')
    fixture=json.loads(raw)
    if fixture['source_elf_sha256']!=base.SOURCE_SHA or fixture['apply_fixture_sha256']!=apply.FIXTURE_SHA:
        raise ValueError('NVL topology dependency mismatch')
    return fixture


class TopologyMachine(apply.ApplyMachine):
    def __init__(self, fixture, inputs):
        super().__init__(apply.load_fixture(),copy.deepcopy(inputs),extra_fixtures=(fixture,))
        self.pm_index=0
        self.pm_calls=[]
        self.constructor_frame=base.STACK+0x8000

    def prepare(self,symbol):
        super().prepare(profile.LOAD)
        self.entry=symbol;self.phase='topology'
        words=self.inputs.get('pm_words',[0,0x800])
        count=len(words)
        self.put_vector(self.config+0x70,self.inputs.get('active_flags',[1]*count),1)
        self.put_vector(self.config+0x40,self.inputs.get('processor_groups',[0]*count),2)
        self.put_vector(self.config+0xb0,self.inputs.get('cpus',list(range(count))))
        self.uc.mem_write(self.config+0xae8,bytes(0x34))
        self.uc.mem_write(self.config+0xc28,bytes(0x1c8))
        mask=self.alloc(max(8,8*((count+63)//64)))
        self.put64(self.config+0x150,mask)
        self.outputs=self.alloc(12)
        self.uc.mem_write(self.outputs,struct.pack('<3I',*self.inputs.get('output_seed',[0x11111111,0x22222222,0x33333333])))
        if symbol==SLICE:
            stack=self.constructor_frame
            self.uc.mem_write(stack,bytes([self.inputs.get('stack_seed',0xa5)])*0x3000)
            self.reg('rsp',stack)
            self.uc.reg_write(unicorn.x86_const.UC_X86_REG_R12,self.config)
            self.put64(stack,self.config+0x30)
            for offset,field in zip(range(0x1030,0x1068,8),VECTORS[:7]):
                self.put64(stack+offset,self.config+field)
            self.put64(stack+0xf28,self.config+0xcd0)
            self.put64(stack+0xf30,self.config+0xce8)
        elif symbol in (PM,CHA,COUNT):
            self.reg('rdi',self.config)
            self.reg('rsi',self.config+0x30)
            self.reg('rdx',self.inputs.get('index',0))
            self.reg('rcx',self.outputs);self.reg('r8',self.outputs+4);self.reg('r9',self.outputs+8)
        elif symbol==INSTANCE:
            for offset,values in zip(VECTORS[:3],self.inputs.get('instance_vectors',[[0],[0],[0]])):
                self.put_vector(self.config+offset,values)
            self.reg('rdi',self.config);self.reg('rsi',self.inputs.get('index',0))
        else:
            raise ValueError('unsupported topology experiment')

    def hook(self,uc,pc,size,unused):
        if self.entry==SLICE and pc in ENDS:
            self.stop('topology-routing-complete')
            return
        if pc==self.entries[PM]:
            self.pm_index=cores.signed(self.reg('rdx'))
            self.pm_calls.append(dict(index=self.pm_index))
        return super().hook(uc,pc,size,unused)

    def external(self,name):
        if name=='lseek@plt' and self.reg('rsi')==0x54:
            if self.reg('rdx'):
                raise ValueError('unexpected topology seek mode')
            self.requested_msr=0x54
            value=-1 if self.inputs.get('io_mode')=='seek-error' else 0x54
            self.io.append(dict(op='lseek',offset=0x54,result=value,path=self.device_path))
            self.ret(value)
            return
        if name=='read@plt' and self.requested_msr==0x54:
            old_low,old_high=self.inputs.get('reply_low',0),self.inputs.get('reply_high',0)
            self.inputs['reply_low']=self.inputs.get('pm_words',[0,0x800])[self.pm_index]
            self.inputs['reply_high']=self.inputs.get('pm_high',0)
            try:
                return cores.CoreMachine.external(self,name)
            finally:
                self.inputs['reply_low'],self.inputs['reply_high']=old_low,old_high
        if name in ('_ZN22NVL_MEMTWEAKIT_TimingsC1EP7RW_MMIO','_ZN22NVL_MEMTWEAKIT_TimingsC2EP7RW_MMIO',
                    '_ZN13nova_lake_cpuC1EP7RW_MMIO','_ZN13nova_lake_cpuC2EP7RW_MMIO'):
            self.boundary_calls.append(dict(symbol=name,scope='synthetic subconstructor boundary'))
            self.ret()
            return
        if name in ('_ZN18My_Processor_CoresC1Ev','_ZN18My_Processor_CoresC2Ev'):
            self.stop('topology-rebuild-boundary')
            return
        return super().external(name)

    def result(self):
        return dict(flags=list(self.uc.mem_read(self.config+0xb10,3)),
            ufs_indices=list(struct.unpack('<2I',self.uc.mem_read(self.config+0xb14,8))),
            shift=self.u64(self.config+0xe18),groups=int.from_bytes(self.uc.mem_read(self.config+0xb08,4),'little'),
            vectors={hex(offset):self.vector_values(self.config+offset) for offset in VECTORS},
            direct_outputs=list(struct.unpack('<3I',self.uc.mem_read(self.outputs,12))),
            return_int=self.reg('rax')&0xffffffff)

    def apply_existing_config(self,selector):
        """Execute original ratio/UFS setters on the constructor's own object."""
        rows=[]
        for symbol in (apply.ratios.SET,apply.UFS_SET):
            self.entry=symbol;self.outcome=None
            self.phase='ratio' if symbol==apply.ratios.SET else 'ufs'
            self.reg('rsp',base.STACK+0xfff8);self.put64(self.reg('rsp'),base.STOP)
            self.reg('rdi',self.config);self.reg('rsi',0);self.reg('rdx',selector)
            if symbol==apply.ratios.SET:
                self.vector_ptrs=[self.flat_vector([30]*8),self.flat_vector([40]*8)]
                self.reg('rcx',self.vector_ptrs[0]);self.reg('r8',self.vector_ptrs[1])
            else:
                self.reg('rcx',11);self.reg('r8',41)
            before=len(apply.ratios.writes(self));steps=self.steps
            self.uc.emu_start(self.entries[symbol],base.STOP+1,timeout=5000000,count=20000)
            if self.outcome!='returned':raise ValueError('constructed routing did not return')
            rows.append(dict(entry=symbol,steps=self.steps-steps,writes=apply.ratios.writes(self)[before:]))
        return rows


def main():
    parser=argparse.ArgumentParser(__doc__)
    parser.add_argument('--binary',type=Path)
    parser.add_argument('--export-fixture',type=Path)
    parser.add_argument('--fixture',type=Path,default=FIXTURE)
    parser.add_argument('--output',type=Path)
    args=parser.parse_args()
    if args.binary:
        if not args.export_fixture:parser.error('--binary requires --export-fixture')
        fixture=extract(args.binary);raw=profile.encoded(fixture);args.export_fixture.write_bytes(raw)
        print('fixture SHA '+hashlib.sha256(raw).hexdigest(),flush=True)
    else:fixture=load_fixture(args.fixture)
    if args.output:
        report=investigate(fixture)
        args.output.write_bytes(profile.encoded(report))
        print(str(report['cases_characterized'])+' original NVL topology cases; synthetic topology/MSR replies only')
    elif not args.binary:parser.error('provide --output')


def investigate(fixture):
    rows=[]

    def case(label,inputs,entry=SLICE,outcome=None,routing=False):
        m=TopologyMachine(fixture,inputs)
        result=m.run(entry)
        expected=outcome or ('topology-routing-complete' if entry==SLICE else 'returned')
        assert result['outcome']==expected,(label,inputs,result)
        row=dict(label=label,entry=entry,inputs=inputs,**result,fields=m.result(),pm_calls=m.pm_calls,
            io=list(m.io),range_errors=m.range_errors,callee_boundaries=m.boundary_calls)
        if routing:
            row['constructed_config_setters']=[dict(selector=i,operations=m.apply_existing_config(i)) for i in (0,1)]
        rows.append(row)
        return m

    for kind,middle,last in itertools.product((0,1,2,31),(0,63,64,255),(0,3,4,7)):
        word=(kind<<11)|(middle<<3)|last
        m=case('msr54-exact-bit-fields',dict(pm_words=[word],pm_high=0xffffffff),PM)
        assert m.result()['direct_outputs']==[kind,middle,last]
        assert [r['offset'] for r in m.io if r['op']=='lseek']==[0x54]
        assert not apply.ratios.writes(m)
    for entry,seed in itertools.product((CHA,COUNT),(0,0xdeadbeef)):
        m=case('empty-original-query-body',dict(output_seed=[seed]*3),entry)
        assert m.result()['direct_outputs']==[seed]*3 and not m.io
    sequences=([],[0],[1],[2],[0,0],[0,1],[1,0],[1,1],[0,1,0],[0,0,1],[1,1,0],[2,0,1])
    for types,seed in itertools.product(sequences,(0,0x5a,0xa5)):
        m=case('constructor-routing-and-untouched-cha',dict(pm_words=[v<<11 for v in types],stack_seed=seed))
        state=m.result()
        assert state['shift']==8 and state['flags']==[int(0 in types),int(1 in types),int(any(v>1 for v in types))]
        assert state['vectors']['0xc28']==types and state['vectors']['0xdd8']==[v<<8 for v in types]
        for field in ('0xc70','0xc88','0xca0'):
            assert state['vectors'][field]==[cores.signed(seed*0x01010101)]*len(types)
    for words,expected in (([0x800,0x200],[256,256]),([0,4],[0,0]),([0xffff],[8191])):
        m=case('instance-id-overlap-and-low-bit-loss',dict(pm_words=words))
        assert m.result()['vectors']['0xdd8']==expected
    for types,indices in (([0,0,1],[1,2]),([1,1,0],[2,1]),([0,1,0],[2,1])):
        m=case('constructed-config-to-original-setters',dict(pm_words=[v<<11 for v in types],cpus=[3,9,15]),routing=True)
        assert m.result()['ufs_indices']==indices
        route=rows[-1]['constructed_config_setters']
        assert [r['operations'][0]['writes'][0]['high'] for r in route]==[0x8000002b,0x8020002b]
        assert [r['operations'][1]['writes'][0]['path'] for r in route]==['/dev/cpu/{}/msr'.format([3,9,15][i]) for i in indices]
    m=case('type-counter-counts-transitions',dict(pm_words=[0,0x800,0]))
    assert m.result()['groups']==3
    for flags in ([0,0,0],[1,1,1],[1,0,1]):
        case('active-flags-affect-representative-vectors',dict(pm_words=[0,0x800,0],active_flags=flags))
    for group in (0,1,0xffff):
        m=case('group-return-does-not-change-cpu-path',dict(pm_words=[0x1234],processor_groups=[group],cpus=[19]),PM)
        assert {r['path'] for r in m.io}=={'/dev/cpu/19/msr'}
    for mode in ('read-error','read-eof','short-read-4','short-read-7','seek-error','close-error'):
        inputs=dict(pm_words=[0x800,0],io_mode=mode)
        if mode.startswith(('read-','short-read')):
            inputs['fault_read_ordinal']=2
        m=case('topology-ignores-io-result',inputs)
        if mode in ('read-error','read-eof'):
            assert m.result()['vectors']['0xc28']==[1,1]
            assert m.result()['vectors']['0xdd8']==[256,256]
    for inputs in (dict(index=-1),dict(index=2),dict(index=1,processor_groups=[0]),dict(index=1,cpus=[0])):
        m=case('topology-vector-range-check',inputs,PM,'range-error-boundary')
        assert not m.io
    for values in ([[1],[2],[]],[[1],[],[3]]):
        case('partial-instance-vectors-throw',dict(instance_vectors=values),INSTANCE,'range-error-boundary')
    case('empty-instance-enters-unrecovered-topology-constructor',dict(instance_vectors=[[],[],[]]),INSTANCE,'topology-rebuild-boundary')
    return dict(schema=1,source_elf_sha256=base.SOURCE_SHA,fixture_sha256=FIXTURE_SHA,
        apply_fixture_sha256=apply.FIXTURE_SHA,fixture_code_bytes=sum(f['size'] for f in fixture['functions']),scope=fixture['scope'],
        environment=dict(system=platform.system(),python=platform.python_version(),unicorn=unicorn.__version__),
        cases_characterized=len(rows),outcomes=dict(Counter(r['outcome'] for r in rows)),observations=rows)


if __name__=='__main__':main()
