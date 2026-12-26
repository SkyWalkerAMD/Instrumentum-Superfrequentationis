import os
from pathlib import Path
import hashlib,runpy,json,struct
from types import SimpleNamespace
from qtreplay import *
from peimage import PEFile
ELF_META={'w790_mb':(0x1c2ce00,0x168d8c0,0x168d800,0xa7c570,0x1c2cbf8),
          'w790_vrm_module':(0x1c2d060,0x168db20,0x168da40,0xa7c720,0x1c2ce58)}
PE_META={'w790_mb':(0x451ca80,0x451c950,0x10a3e50,0xda2770,0x10901e8),
         'w790_vrm_module':(0x451cc18,0x451cab0,0x10a3f10,0xda28a0,0x1090460)}
EXPECTED_DISPATCH={
    'w790_mb':([0xa2c390,0xa2d180,0xa2da80,0xa2ce90,0xa2d170],[0xd5b990,0xd5b490,0xd5aed0,0xd5b2f0,0x1d1bc0]),
    'w790_vrm_module':([0xa34860,0xa37160,0xa375c0,0xa37a10,0xa37e80,0xa34850],[0xd61090,0xd60db0,0xd60520,0xd60ad0,0xd607f0,0x1d1bc0])}
def elf_read(blob):
    off=struct.unpack_from('<Q',blob,32)[0]
    stride,count=struct.unpack_from('<HH',blob,54)
    segs=[struct.unpack_from('<IIQQQQQQ',blob,off+i*stride) for i in range(count)]
    def access(addr,size):
        for kind,_,fileoffset,va,_,length,*_ in segs:
            if kind==1 and va<=addr<=addr+size<=va+length:
                pos=fileoffset+addr-va
                return blob[pos:pos+size]
        raise ValueError(hex(addr))
    return access
def scanmeta(read,addresses,base):
    obj,strings,meta,dispatch,vt=addresses
    pointers=struct.unpack('<6Q',read(obj,48))
    assert [v-base for v in pointers[1:4]]==[strings,meta,dispatch]
    data=struct.unpack('<14I',read(meta,56))
    assert data[0]==8 and data[5]==14
    count=data[4]
    def text(idx):
        pos=strings+idx*24
        ref,length,flags,_,offset=struct.unpack('<iIIIq',read(pos,24))
        assert ref==-1 and flags==0
        return read(pos+offset,length).decode()
    rows=[]
    for index in range(count):
        name,argc,args,_,flags=struct.unpack('<5I',read(meta+4*(data[5]+index*5),20))
        argtypes=struct.unpack('<'+'I'*(argc+1),read(meta+4*args,4*(argc+1)))
        assert argtypes[0]==43
        rows.append({'index':index,'slot':text(name),'arguments':[text(t&0x7fffffff) for t in argtypes[1:]],'qt_access':('private','protected','public')[flags&3]})
    close=struct.unpack('<Q',read(vt+(0xf0 if base else 0x108),8))[0]-base
    return rows,close
def replaymeta(read,addresses,name,win):
    rows,close=scanmeta(read,addresses,0x140000000 if win else 0)
    base=0x140000000 if win else 0
    expected=EXPECTED_DISPATCH[name][win]
    assert expected[-1]==close and len(expected)==len(rows)
    u=Uc(UC_ARCH_X86,UC_MODE_64);done=[]
    for addr,length in ((SENTINEL,0x1000),(PANEL,0x1000),(UI,0x1000),(STACK-0x10000,0x20000)):
        u.mem_map(addr,length)
    mapped=set()
    def chunk(addr,sz):
        for pg in range((base+addr)&~4095,(base+addr+sz+4095)&~4095,4096):
            if pg not in mapped:u.mem_map(pg,4096);mapped.add(pg)
        u.mem_write(base+addr,read(addr,sz))
    meta=addresses[3];vt=addresses[4]
    chunk(meta,0x66 if not win or name=='w790_vrm_module' else 0x47)
    if not win:
        jump_start=meta+(0x14 if name=='w790_mb' else 0x14)
        lea=read(meta+13,7)
        assert lea[:3]==b'\x48\x8d\x35'
        table=jump_start+struct.unpack('<i',lea[-4:])[0]
        chunk(table,len(rows)*4)
    chunk(vt+(0xf0 if win else 0x108),8)
    def p(n,v):u.reg_write(getattr(xr,'UC_X86_REG_'+n.upper()),v)
    def q(a,v):u.mem_write(a,struct.pack('<Q',v))
    q(PANEL,base+vt);q(UI+8,UI+0x40);q(UI+0x40,UI+0x80)
    def capture(uc,adr,size,target):
        done.append(target)
        if target!=close:uc.emu_stop()
    for target in expected:
        chunk(target,8);u.hook_add(UC_HOOK_CODE,capture,target,begin=base+target,end=base+target)
    def once(index,call):
        done.clear()
        if win:p('rcx',PANEL);p('rdx',call);p('r8',index);p('r9',UI)
        else:p('rdi',PANEL);p('rsi',call);p('rdx',index);p('rcx',UI)
        p('rsp',STACK-8);q(STACK-8,SENTINEL)
        u.emu_start(base+meta,SENTINEL,count=64)
        return done.copy(),u.reg_read(xr.UC_X86_REG_RIP)
    for index,(row,target) in enumerate(zip(rows,expected,strict=True)):
        actual,stop=once(index,0)
        assert actual==[target] and stop==(SENTINEL if target==close else base+target)
        row['target_rva']=hex(target)
        row['dispatch_result']='closeEvent returned' if target==close else 'first instruction of slot'
    probes=[(len(rows),0),(0,1)]
    for i,c in probes:
        observed,end=once(i,c);assert not observed and end==SENTINEL
    return {'static_metaobject_rva':hex(addresses[0]),'qt_string_data_rva':hex(addresses[1]),'qt_method_data_rva':hex(addresses[2]),'metacall_rva':hex(meta),'close_vtable_rva':hex(vt+(0xf0 if win else 0x108)),'methods':rows,'non_dispatch_controls':[{'method_index':i,'qt_call':c,'returned':True} for i,c in probes]}
def routes(elf,pe):
    previous=runpy.run_path('analysis/tools/check-r5-workstation-boundaries.py')
    sm=previous['MENU']; fixture=sm['load_fixture']();read=elf_read(elf)
    for f in fixture['functions']:
        assert read(f['address'],f['size'])==bytes.fromhex(f['code_hex'])
    adapter=SimpleNamespace(read=lambda a,s:pe.read(a-pe.base,s))
    rows=[]
    for vendor,flag,board in ((0x8086,False,'unmatched'),(0x8086,False,'W790 / W890'),(0x8086,True,'W790'),
                              (0x1002,False,'W790'),(0x1022,True,'W790 / W890'),(0x1af4,False,'WRX90E')):
        machine=sm['MenuMachine'](fixture,dict(vendor=vendor,gnr=flag,board=board))
        result=machine.run(sm['W790'])
        assert result['outcome']=='returned' and not result['searches']
        panels=[w['panel'] for w in machine.panels]
        windows,qt_text=previous['windows_routes'](adapter,vendor,int(flag))
        for w in machine.panels:assert w['show_calls']==1 and w['attributes']==[[76,1],[55,1]]
        allowed=vendor not in (0x1002,0x1022)
        prefix='w890' if flag else 'w790'
        expect=[prefix+'_mb',prefix+'_vrm_module'] if allowed else []
        assert panels==expect and windows==expect+(['GNR Tuners'] if flag and allowed else [])
        assert ('Not Supported!' in result['qt_texts'])==(not allowed)
        assert qt_text==([] if allowed else ['Not Supported!','Error'])
        rows.append(dict(vendor=hex(vendor),gnr_sp=flag,dmi=board,elf_windows=panels,pe_windows=windows,
                         elf_warning_and_pe_warning=[] if allowed else ['Error','Not Supported!'],
                         elf_dmi_lookups=len(result['searches'])))
    return rows
if __name__=='__main__':
    blob=load();pe=PEFile();r={}
    for name in ELF_META:
        r[name]={key:replaymeta(read,ad,name,w) for key,w,read,ad in [('elf',False,elf_read(blob),ELF_META[name]),('windows',True,pe.read,PE_META[name])]}
    r['menu_cases']=routes(blob,pe)
    (Path(os.environ["OCTOOL_R7_INVENTORY_WORK"])/'routes.json').write_text(json.dumps(r,indent=2)+'\n',encoding='utf8')
    print('22 class-relative Qt methods reached their original slot, including four close returns; 8 non-dispatch controls returned; 6 menu inputs on both originals')
