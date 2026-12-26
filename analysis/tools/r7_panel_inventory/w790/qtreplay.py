from collections import Counter,defaultdict
import json,hashlib,re
import os
from pathlib import Path
from symbols import load,symtab
import struct
from capstone import *
from capstone.x86 import *
from unicorn import Uc,UC_ARCH_X86,UC_MODE_64,UC_HOOK_CODE
from unicorn import x86_const as xr

CLASS_DEF={
'w790_mb':(0xa28390,0x3ef9,0xa27220,0x1165,0xa7c570,0x5d,0x248),
'w790_vrm_module':(0xa2f370,0x53c4,0xa2e2a0,0x10c5,0xa7c720,0x65,0x318)}
SENTINEL,STACK,UI,PANEL,HEAP,QS,TLS=0x61000000,0x62010000,0x63000000,0x64000000,0x65000000,0x66000000,0x67000000
def dumpqt(elf,symbols,name):
    set_start,set_size,tr_start,tr_size,metacall,mc_size,_=CLASS_DEF[name]
    md=Cs(CS_ARCH_X86,CS_MODE_64);md.detail=True
    uc=Uc(UC_ARCH_X86,UC_MODE_64)
    for st,sz in ((SENTINEL,4096),(STACK-0x10000,0x20000),(UI,0x20000),(PANEL,0x20000),
                  (HEAP,0x100000),(QS,0x10000),(TLS,4096)):
        uc.mem_map(st,sz)
    uc.mem_map(0,(len(elf)+4095)&~4095)
    uc.mem_write(0,elf)
    uc.mem_write(QS,struct.pack('<ii',-1,0))
    def g(n):
        return uc.reg_read(getattr(xr,'UC_X86_REG_'+n.upper()))
    def p(n,v):
        uc.reg_write(getattr(xr,'UC_X86_REG_'+n.upper()),v)
    def q(a):
        return struct.unpack('<Q',uc.mem_read(a,8))[0]
    def putq(a,v):
        uc.mem_write(a,struct.pack('<Q',v))
    def string(a):
        return elf[a:a+512].split(b'\0')[0].decode('utf8')
    obj={PANEL:{'class':'QWidget','parent':None}}
    strings={}
    next_heap=HEAP
    layout=defaultdict(list)
    starts={}
    links=[]
    def cb(uc,address,size,tag):
        nonlocal next_heap
        ra=q(g('rsp'));args=[g(k) for k in ('rdi','rsi','rdx','rcx','r8','r9')]
        a,b,c,d,e,f=args
        site=ra-5
        if address==0x14c6b0:
            p('rax',next_heap);next_heap+=0x100;return
        if 'objectNameEv' in tag:
            strings[a]=('',site);putq(a,QS);return
        if 'fromUtf8_helper' in tag or '9translate' in tag:
            strings[a]=(string(c if '9translate' in tag else b),site);putq(a,QS);return
        if '13setObjectName' in tag:
            obj[a]['name'],_=strings[b]
            obj[a]['set_name_call_rva']=hex(site);return
        if '7setText' in tag or '14setWindowTitle' in tag:
            obj[a]['text'],_=strings[b]
            obj[a]['set_text_call_rva']=hex(site);return
        if '11setGeometry' in tag:
            x,y,xx,yy=struct.unpack('<4i',uc.mem_read(b,16))
            obj[a]['geometry']=[x,y,xx-x+1,yy-y+1];return
        if '6resize' in tag:
            obj[a]['size']=list(struct.unpack('<ii',uc.mem_read(b,8)));return
        if 'addWidget' in tag or 'addLayout' in tag:
            idx=len(layout[a]);layout[a].append(b)
            if 'GridLayout' in tag: obj[b]['grid_cell']=[c,d,e,f]
            else: obj[b]['layout_index']=idx
            obj[b]['layout_object']=a;return
        if 'connectSlotsByName' in tag:
            links.append(hex(site));return
        ctor=re.match(r'_ZN\d+(Q(?:H|V)BoxLayout|QGridLayout|QWidget|QFrame|QLabel|QLineEdit|QPushButton|QComboBox)C[12]E',tag)
        if ctor:
            obj[a]={'class':ctor.group(1),'parent':b if b in obj and ctor.group(1)!='QHBoxLayout' else None}
    for st,sz in ((set_start,set_size),(tr_start,tr_size)):
        for ins in md.disasm(elf[st:st+sz],st):
            if ins.mnemonic not in ('call','jmp') or ins.operands[0].type!=X86_OP_IMM:continue
            tgt=ins.operands[0].imm
            if any(lo<=tgt<lo+size for lo,size in ((set_start,set_size),(tr_start,tr_size))):continue
            if tgt in starts:continue
            starts[tgt]=symbols.get(tgt,'')
            uc.mem_write(tgt,b'\xc3');uc.hook_add(UC_HOOK_CODE,cb,starts[tgt],begin=tgt,end=tgt)
    p('rdi',UI);p('rsi',PANEL);p('rsp',STACK-8);putq(STACK-8,SENTINEL);p('fs_base',TLS)
    uc.emu_start(set_start,SENTINEL,count=32000)
    assert g('rip')==SENTINEL,(hex(g('rip')),name)
    offsets={q(UI+i):i for i in range(0,0x400,8) if q(UI+i)}
    for address,record in obj.items():
        if record['parent']:record['parent']=obj[record['parent']]['name']
        if record.get('layout_object'): record['layout_object']=obj[record['layout_object']]['name']
        if address!=PANEL: record['ui_offset']=hex(offsets[address])
    for address,items in layout.items():
        obj[address]['children_in_order']=[obj[x]['name'] for x in items]
    assert len(obj)==1+len(offsets)
    assert len({x['name'] for x in obj.values()})==len(obj)
    return list(obj.values()),links
if __name__=='__main__':
    elf=load();sym={v:n for v,s,n,*_ in symtab(elf) if s};r={}
    for name in CLASS_DEF:
        rows,connections=dumpqt(elf,sym,name)
        print(name,len(rows),connections)
        for w in rows:
            print(w['name'],w.get('text',''),w.get('geometry',''),w.get('layout_object',''),w.get('layout_index',w.get('grid_cell','')),w.get('ui_offset',''))
        r[name]={'objects':rows,'connectSlotsByName':connections}
    (Path(os.environ["OCTOOL_R7_INVENTORY_WORK"])/'widgets.json').write_text(json.dumps(r,indent=2)+'\n',encoding='utf8')
