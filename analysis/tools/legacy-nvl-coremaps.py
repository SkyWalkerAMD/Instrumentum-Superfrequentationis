#!/usr/bin/env python3
"""Original final NVL constructor tables, including adjacent-table writes."""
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

spec=importlib.util.spec_from_file_location('coremap_cpu',Path(__file__).with_name('legacy-cpu-topology.py'))
cpu=importlib.util.module_from_spec(spec);spec.loader.exec_module(cpu)
topology,apply,profile,base=cpu.topology,cpu.apply,cpu.profile,cpu.base
SLICE='nvl-constructor-final-core-tables'
SPANS=((SLICE,0x2bcbbc,0x2bcfac),('nvl-constructor-final-count-branch',0x2bcff3,0x2bd001),
       ('nvl-constructor-final-empty-branch',0x2bd03e,0x2bd073))
# Table starts follow the original destination displacements. The spacing
# between starts defines the adjacent region. A write into it is recorded even
# when still inside the overall C++ object.
TABLES=((0x1e8,64),(0x3e8,64),(0x5e8,64),(0x7e8,16),(0x868,16),
        (0x8e8,16),(0x968,16),(0x9e8,16),(0xa68,16))
DESTINATIONS={0x2bcdbc:0x1e8,0x2bcdc8:0x1e8,0x2bcf02:0x3e8,0x2bcf0a:0x3e8,
              0x2bcded:0x5e8,0x2bcdf5:0x5e8,0x2bce27:0x868,0x2bce2f:0x868,
              0x2bce3f:0xa68,0x2bce4f:0xa68,0x2bcea9:0x7e8,0x2bceb1:0x7e8,
              0x2bcec3:0x9e8,0x2bcecb:0x9e8,0x2bcf30:0x868,0x2bcf38:0x868,
              0x2bcf48:0x968,0x2bcf58:0x968,0x2bcf6a:0x7e8,0x2bcf72:0x7e8,
              0x2bcf84:0x8e8,0x2bcf8c:0x8e8}
FIXTURE=Path(__file__).resolve().parents[1]/'fixtures/legacy-nvl-coremaps.json'
FIXTURE_SHA='fe8476d51d26c0529d51059b5693c51e4a0612a7a5c2b310b4e0b29e50171e06'


def extract(path):
    previous=topology.SMALL,topology.SPANS
    try:
        topology.SMALL=();topology.SPANS=SPANS
        result=topology.extract(path)
    finally:topology.SMALL,topology.SPANS=previous
    result['cpu_fixture_sha256']=cpu.FIXTURE_SHA
    result['scope']='Original final NVL constructor slice 0x2bcbbc..0x2bcfac and two branches. Stops before the full-constructor stack epilogue. Prepared fields or original CPU construction plus preceding NVL routing slice; calloc/libc/OS/hardware leaves synthetic. Records every table store and adjacent-region overlap; not the entire NVL constructor.'
    return result


def load_fixture(path=FIXTURE):
    raw=path.read_bytes()
    if hashlib.sha256(raw).hexdigest()!=FIXTURE_SHA:raise ValueError('NVL core-table fixture hash mismatch')
    result=json.loads(raw)
    if result['source_elf_sha256']!=base.SOURCE_SHA or result['cpu_fixture_sha256']!=cpu.FIXTURE_SHA:
        raise ValueError('NVL core-table dependency mismatch')
    return result


class CoreMapMachine(cpu.CpuTopologyMachine):
    def __init__(self,fixture,inputs):
        combined=copy.deepcopy(cpu.load_fixture())
        combined['functions'].extend(fixture['functions'])
        combined['literals'].extend(fixture['literals'])
        combined['data'].extend(fixture['data'])
        combined['objects'].update(fixture['objects'])
        if fixture['relocations']:raise ValueError('unexpected core-table relocation')
        super().__init__(combined,inputs)
        self.table_writes=[];self.overlaps=[];self.calloc_calls=[]
        self.uc.hook_add(unicorn.UC_HOOK_MEM_WRITE,self.table_store)

    def table_store(self,uc,access,address,size,value,unused):
        pc=self.reg('rip')
        if pc not in DESTINATIONS:return
        field=DESTINATIONS[pc];offset=address-self.config
        row=dict(pc=pc,table=field,index=(offset-field)//8,offset=offset,size=size,value=value)
        if size!=4:raise ValueError('unexpected table store width')
        self.table_writes.append(row)
        if not field<=offset<field+dict(TABLES)[field]*8:self.overlaps.append(row)

    def prepare(self,symbol):
        super().prepare(cpu.CTOR if symbol==SLICE else symbol)
        if symbol!=SLICE:return
        self.entry=symbol;self.phase='core-tables'
        flags=self.inputs.get('flags',[1,1,0,0]);count=len(flags)
        self.put_vector(self.config+0x70,flags,1)
        self.put_vector(self.config+0xc28,self.inputs.get('types',[0]*count))
        self.put_vector(self.config+0x108,self.inputs.get('group_ids',list(range(count))))
        bits=self.alloc(max(8,8*((count+63)//64)))
        mask=sum(1<<i for i in self.inputs.get('excluded',[]))
        self.uc.mem_write(bits,mask.to_bytes(max(8,8*((count+63)//64)),'little'))
        self.put64(self.config+0x150,bits)
        self.uc.mem_write(self.config+0xae8,bytes(0x34))
        self.put32(self.config+0xb08,self.inputs.get('type_groups',1))
        self.reg('rsp',self.constructor_frame)
        self.uc.reg_write(unicorn.x86_const.UC_X86_REG_R12,self.config)
        self.uc.reg_write(unicorn.x86_const.UC_X86_REG_R13,self.u64(self.config+0xc28))

    def hook(self,uc,pc,size,unused):
        if pc==0x2bcbbc and self.entry==topology.SLICE:self.entry=SLICE
        if pc==0x2bcfac:
            self.stop('core-tables-complete');return
        return super().hook(uc,pc,size,unused)

    def external(self,name):
        if name=='calloc@plt':
            count,size=self.reg('rdi'),self.reg('rsi')
            if (count,size)!=(0x350,1):raise ValueError('unexpected core-table allocation')
            value=0 if self.inputs.get('calloc_failure') else self.alloc(count*size)
            if value:self.uc.mem_write(value,bytes(count*size))
            self.calloc_calls.append(dict(count=count,size=size,returned_null=value==0))
            self.ret(value);return
        return super().external(name)

    def tables(self):
        # Report only rows actually written by the original instructions.
        rows={}
        for field,_ in TABLES:
            count=max((r['index']+1 for r in self.table_writes if r['table']==field),default=0)
            rows[hex(field)]=[list(struct.unpack('<2I',self.uc.mem_read(self.config+field+8*i,8))) for i in range(count)]
        return dict(counters={hex(o):int.from_bytes(self.uc.mem_read(self.config+o,4),'little')
                              for o in (0x1e0,0x1e4,*range(0xae8,0xb10,4))},rows=rows,
                    overlaps=self.overlaps,writes=self.table_writes,calloc=self.calloc_calls)


def investigate(fixture):
    rows=[]

    def case(label,inputs,constructed=False):
        m=CoreMapMachine(fixture,inputs)
        if constructed:
            ctor=m.run(cpu.CTOR);assert ctor['outcome']=='returned'
            state=m.cpu_state();result=m.route_existing_topology()
        else:result=m.run(SLICE)
        assert result['outcome']=='core-tables-complete',(label,inputs,result)
        row=dict(label=label,inputs=inputs,constructed=constructed,**result,tables=m.tables())
        if constructed:row.update(cpu_constructor=ctor,cpu_state=state)
        rows.append(row)
        return row

    for flag,kind,groups in itertools.product((0,1),(0,1,2),(1,2)):
        r=case('flag-type-and-type-group-classification',dict(flags=[flag]*4,types=[kind]*4,type_groups=groups))
        assert not r['tables']['overlaps']
        assert r['tables']['rows']['0x1e8']==[[i,i] for i in range(4)]
    for flags,group_ids in (([1,1,1,1],[0,0,1,1]),([0,0,0,0],[0,1,0,1]),
                           ([1,0,1,0],[0,0,0,0]),([1,1,0,0],[0,0,0,0])):
        case('adjacent-group-deduplication-and-class-change',dict(flags=flags,group_ids=group_ids))
    for excluded in ([],[0],[1],[0,2],[0,1,2,3]):
        r=case('exclude-mask-filters-table-entries',dict(excluded=excluded))
        assert [v[0] for v in r['tables']['rows']['0x1e8']]==[i for i in range(4) if i not in excluded]
    for count in (0,1,16,17,32,33,64,65):
        r=case('prepared-table-region-boundaries',dict(flags=[1]*count))
        assert bool(r['tables']['overlaps'])==(count>16)
        if count==17:
            assert {(x['table'],x['index'],x['offset']) for x in r['tables']['overlaps']}=={
                (0x7e8,16,0x868),(0x7e8,16,0x86c),(0x8e8,16,0x968),(0x8e8,16,0x96c)}
        if count==65:
            assert r['tables']['counters']['0xae8']==64 and r['tables']['counters']['0xaec']==64
            assert any(x['table']==0x1e8 and x['offset']==0x3e8 for x in r['tables']['overlaps'])
    for flag in (0,1):
        r=case('type1-table-overwrites-adjacent-counters',dict(flags=[flag]*17,types=[1]*17,type_groups=2))
        if flag==0:
            assert r['tables']['counters']['0xae8']==16 and r['tables']['counters']['0xaec']==16
            assert any(x['table']==0xa68 and x['offset']==0xae8 for x in r['tables']['overlaps'])
    for count in (63,64,65):
        excluded=[count-1]
        r=case('exclusion-bits-across-word-boundary',dict(flags=[1]*count,group_ids=[0]*count,excluded=excluded))
        assert len(r['tables']['rows']['0x1e8'])==count-1
        assert r['tables']['rows']['0x1e8'][-1][0]==count-2
        assert not r['tables']['overlaps']
    for failure in (False,True):
        r=case('allocation-result-stored-without-error',dict(calloc_failure=failure))
        assert r['tables']['calloc'][0]['returned_null']==failure
        assert r['tables']['counters']['0xb0c']==1
    for count in (0,4,16,17,32,33,64,65):
        r=case('original-cpu-construct-route-and-final-tables',dict(logical=count,cores=count),True)
        assert bool(r['tables']['overlaps'])==(count>32)
        if count==33:
            assert r['tables']['rows']['0x7e8'][-1]==[32,16]
            assert len(r['tables']['overlaps'])==4
    r=case('original-hybrid-cpu-construct-route-and-final-tables',dict(logical=6,cores=4,
           cpu_types=[64,64,64,64,32,32],pm_words=[0,1,2,3,0x800,0x801]),True)
    assert r['fields']['vectors']['0xdd8']==[0,2,256,257] and not r['tables']['overlaps']
    return dict(schema=1,source_elf_sha256=base.SOURCE_SHA,fixture_sha256=FIXTURE_SHA,
                environment=dict(system=platform.system(),python=platform.python_version()),
                fixture_functions=len(fixture['functions']),fixture_code_bytes=sum(f['size'] for f in fixture['functions']),
                cases_characterized=len(rows),outcomes=dict(Counter(r['outcome'] for r in rows)),
                cases_with_adjacent_region_writes=sum(bool(r['tables']['overlaps']) for r in rows),scope=fixture['scope'],
                limitations=['Table region limits follow successive original store bases, not recovered C++ type declarations.',
                             'Constructed scenarios execute the original CPU constructor and NVL routing/tables on the same object.',
                             'The large NVL constructor preamble, two subconstructors and its final stack epilogue are not executed.',
                             'OS/CPUID/MSR/libc leaves and allocation results are synthetic; no hardware legal-domain claim.',
                             'Overlapping stores execute unchanged in emulated memory; the original executable is not patched.'],cases=rows)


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
        print(str(report['cases_characterized'])+' original NVL core-table cases; synthetic OS/CPUID/MSR only')
    elif not args.binary:parser.error('provide --output')


if __name__=='__main__':main()
