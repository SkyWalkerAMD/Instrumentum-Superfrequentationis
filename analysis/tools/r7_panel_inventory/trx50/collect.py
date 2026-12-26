"""Offline inventory of the two TR5 Qt setup functions and meta dispatch."""
from collections import Counter
from hashlib import sha256
import json
import struct
import os
from pathlib import Path

import unicorn as uc
from unicorn import x86_const as x
import probe as img


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
PTR = struct.Struct("<Q")
PANEL, UI, HEAP, ST, STOP = (0x50000000,0x50100000,0x50200000,0x50500000,0x50600000)
G = {name: getattr(x,'UC_X86_REG_'+name.upper()) for name in ('rax','rdi','rsi','rdx','rcx','r8','r9','rsp','rip')}
POS = {
    "tr5_mb": {"elf":[0x9c1a50,0x9c0520,0xa797a0,0x9c7100,0x9c63d0,0x9c7460,0x9c8480,0x9c6140],
               "pe":[0xce2820,0xce1bc0,0xd9db40,0xce0000,0xce1390,0xce0b10,0xce03c0,0xce09a0]},
    "tr5_mb2": {"elf":[0x9c9ee0,0x9c8ee0,0xa79950,0x9ce260,0x9cd670,0x9ce3e0,0x9cf6d0],
                "pe":[0xce7e00,0xce74b0,0xd9dcc0,0xce5520,0xce67a0,0xce5c90,0xce5750,0xce5a30]}}
CLASSES = ('QLabel','QLineEdit','QPushButton','QCheckBox','QFrame','QWidget','QVBoxLayout')
def external(k,i):
    return (img.sym_by_va.get(img.dest(i),'') if k=='elf' else img.dllimports.get(img.rip(i),'')) or i.op_str
def stamp(kind,addr,size=None):
    if size is None:size=img.pefuncs[addr]-addr if kind=='pe' else img.syms[img.sym_by_va[addr]][1]
    return dict(rva=hex(addr),size=size,sha256=sha256(img.read(kind,addr,size)).hexdigest())
def fbytes(kind,addr):
    s=stamp(kind,addr)
    return img.read(kind,addr,s['size'])
class UIProbe:
    def __init__(self,k,which):
        self.k=k
        self.pe=k=='pe'
        self.m=uc.Uc(uc.UC_ARCH_X86,uc.UC_MODE_64)
        self.pages=set()
        self.latest=HEAP
        self.qstrings={}
        self.objects={PANEL:{'type':'QWidget','parent':None}}
        self.layouts={}
        self.autoconnect=[]
        self.source_anchors={}
        setup,translate = POS[which][k][:2]
        self.captured={}
        self.setters={}
        self.called={}
        self.counter=0
        for fn in (setup,translate):
            self.put(fn, fbytes(k,fn))
            for i in img.decode(k,fn):
                if i.mnemonic=='call' and img.dest(i)!=translate or (i.mnemonic=='jmp' and self.pe and 'connectSlotsByName' in external(k,i)):
                    self.called[i.address]=i
        self.put(ST,bytes(0x4000))
        self.put(UI,bytes(4096))
        self.put(PANEL,bytes(4096))
        self.put(STOP,b'\xc3')
        self.m.reg_write(x.UC_X86_REG_FS_BASE, ST)
        self.qempty=self.qdata('')
        self.m.hook_add(uc.UC_HOOK_CODE,self.op)
        self.m.hook_add(uc.UC_HOOK_MEM_READ_UNMAPPED,self.page)
        self.set('rcx' if self.pe else 'rdi', UI)
        self.set('rdx' if self.pe else 'rsi', PANEL)
        self.set('rsp',ST+0x3008)
        self.put(ST+0x3008,PTR.pack(STOP))
        self.m.emu_start(setup,STOP,count=20000)
        assert self.r('rip')==STOP and len(self.autoconnect)==1
        self.captured={obj['object']:obj for obj in self.objects.values()}
        assert self.captured[which]['title']=='Form'
        member_count=len(self.objects)-1
        for offset in range(0,member_count*8,8):
            member=self.ptr(UI+offset)
            self.objects[member]['offset']=hex(offset)
        assert len(self.captured)==len(self.objects) and all('offset' in a for a in self.objects.values() if a is not self.objects[PANEL])
        for layout,items in self.layouts.items():
            for at,item in enumerate(items):
                record=self.objects[item]
                record['layout_row']=[self.objects[layout]['object'],at]
        for obj in self.objects.values():
            obj['parent']=self.objects[obj['parent']]['object'] if obj['parent'] else None
    def put(self,addr,data):
        for page in range(addr&~4095,(addr+len(data)+4095)&~4095,4096):
            if page not in self.pages:
                self.m.mem_map(page,4096)
                self.pages.add(page)
        self.m.mem_write(addr,data)
    def page(self,m,access,addr,size,value,data):
        base=addr&~4095
        self.put(base,img.read(self.k,base,4096))
        return True
    def r(self,reg):
        return self.m.reg_read(G[reg])
    def set(self,reg,val):
        self.m.reg_write(G[reg],val)
    def ptr(self,addr):
        return PTR.unpack(bytes(self.m.mem_read(addr,8)))[0]
    def alloc(self):
        self.latest+=256
        self.put(self.latest,bytes(256))
        return self.latest
    def qdata(self,txt):
        ptr=self.alloc()
        self.qstrings[ptr]=txt
        self.put(ptr,struct.pack('<iiQQ',-1,len(txt),0,24))
        return ptr
    def op(self,m,where,size,data):
        self.counter+=1
        i=self.called.get(where)
        if not i:return
        k=self.k
        name=external(k,i)
        a,b,c,d=[self.r(n) for n in (('rcx','rdx','r8','r9') if self.pe else ('rdi','rsi','rdx','rcx'))]
        widget=None
        target=where+size
        if name in ('0x14c6b0','0xe51c2c'):
            self.set('rax',self.alloc())
        elif 'objectName' in name:
            out=b if self.pe else a
            self.put(out,PTR.pack(self.qempty))
            self.set('rax',out)
        elif 'fromUtf8' in name or 'translate' in name:
            addr=c if 'translate' in name else b
            text=img.literal(k,addr)
            assert text is not None,(hex(where),hex(addr),name)
            self.put(a,PTR.pack(self.qdata(text)))
            self.set('rax',a)
        elif 'setObjectName' in name:
            self.objects[a].update(object=self.qstrings[self.ptr(b)],name_call=hex(where))
        elif 'setText' in name:
            self.objects[a].update(caption=self.qstrings[self.ptr(b)],caption_call=hex(where))
        elif 'setWindowTitle' in name:
            self.objects[a].update(title=self.qstrings[self.ptr(b)])
        elif 'addWidget' in name:
            self.layouts.setdefault(a,[]).append(b)
        elif 'connectSlotsByName' in name:
            assert a==PANEL
            self.autoconnect.append(hex(where))
            if i.mnemonic=='jmp':
                sp=self.r('rsp')
                target=self.ptr(sp)
                self.set('rsp',sp+8)
        elif '??0QRect' in name:
            height=struct.unpack('<i',bytes(m.mem_read(self.r('rsp')+0x20,4)))[0]
            self.put(a,struct.pack('<IIII',b,c,b+d-1,c+height-1))
            self.set('rax',a)
        elif 'setGeometry' in name:
            l,t,r,bot=struct.unpack('<iiii',bytes(m.mem_read(b,16)))
            self.objects[a]['geometry']=[l,t,r-l+1,bot-t+1]
        elif 'resize' in name:
            self.objects[a]['size']=([b,c] if self.pe else list(struct.unpack('<ii',bytes(m.mem_read(b,8)))))
        elif any(('??0'+klass+'@' in name if self.pe else re_ctor(name,klass)) for klass in CLASSES):
            klass=next(klass for klass in CLASSES if ('??0'+klass+'@' in name if self.pe else re_ctor(name,klass)))
            assert a not in self.objects and b in self.objects,(hex(where),a,b,name)
            self.objects[a]=dict(type=klass,parent=b)
            self.set('rax',a)
        elif any(tag in name for tag in ('setBaseSize','setFont','QFont','setLineWidth','setContentsMargins','setFrameShape','setFrameShadow','??1QString','??0QSize')):
            self.set('rax',a)
        else:raise ValueError((hex(where),name))
        self.set('rip',target)
def re_ctor(symbol,cls):
    return any(prefix in symbol for prefix in (cls+'C1',cls+'C2'))
def extract():
    collected={}
    for which,platforms in POS.items():
        collected[which]={}
        for k,coords in platforms.items():
            probe=UIProbe(k,which)
            collected[which][k]=dict(objects=probe.captured,connect=probe.autoconnect,original_instructions=probe.counter)
    return collected
if __name__=='__main__':
    res=extract()
    for which,platforms in res.items():
        for k,d in platforms.items():
            print(which,k,len(d['objects']),d['original_instructions'],Counter(o['type'] for o in d['objects'].values()))
    (Path(os.environ['OCTOOL_R7_INVENTORY_WORK']) / 'ui.json').write_text(json.dumps(res,indent=2)+'\n',encoding='utf-8')
