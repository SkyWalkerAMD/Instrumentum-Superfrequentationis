"""Normal constructor, Qt selection and read-only text/formatting witnesses."""
from source import *
from types import SimpleNamespace
from functools import partial
import re
import runpy
import unicorn
from unicorn import x86_const as reg
from capstone.x86 import X86_OP_MEM, X86_REG_RIP

class Win:
    def __init__(self, im, start, end):
        self.im=im
        self.u=unicorn.Uc(unicorn.UC_ARCH_X86,unicorn.UC_MODE_64)
        self.pages=set()
        self.mapped(start,end-start)
        for i in im.dis.disasm(im.raw('pe',start,end-start),start):
            for operand in i.operands:
                if operand.type==X86_OP_MEM and operand.mem.base==X86_REG_RIP:
                    self.mapped(i.address+i.size+operand.mem.disp,24)
        self.u.mem_map(0x40000000,0x20000)
        self.set('rsp',0x4000fff0)
        self.set('rbp',0x40005000)
        self.heap=0x40010000
    def mapped(self,at,count):
        for p in range(at & ~4095,(at+count+4095)& ~4095,4096):
            if p in self.pages:continue
            self.pages.add(p)
            self.u.mem_map(p,4096)
            self.u.mem_write(p,self.im.raw('pe',p,4096))
    def get(self,r): return self.u.reg_read(getattr(reg,'UC_X86_REG_'+r.upper()))
    def set(self,r,v): self.u.reg_write(getattr(reg,'UC_X86_REG_'+r.upper()),v)
    def q(self,p): return struct.unpack('<Q',self.u.mem_read(p,8))[0]
    def put(self,p,v): self.u.mem_write(p,struct.pack('<Q',v))
    def alloc(self,n):
        p=self.heap;self.heap+=((n+31)//32)*32
        assert self.heap<=0x40020000
        return p
    def steps(self,start,end,hook):
        self.u.hook_add(unicorn.UC_HOOK_CODE,hook)
        self.u.emu_start(start,end,count=1200)
        assert self.get('rip')==end

def pe_constructor(im):
    start,end=0x7eb89b,0x7ebd1b
    w=Win(im,start,end)
    def intercept(u,pc,sz,unused):
        op=bytes(u.mem_read(pc,1))
        if op!=b'\xe8':return
        target=pc+5+struct.unpack('<i',u.mem_read(pc+1,4))[0]
        if target==0xe51c2c:
            assert w.get('ecx')==32
            w.set('rax',w.alloc(32))
        elif target==0x5c390:
            dest,src,n=(w.get(r) for r in ('rcx','rdx','r8'))
            assert 1<=n<=31
            buf=dest if n<=15 else w.alloc(n+1)
            raw=bytes(u.mem_read(src,n+1))
            assert raw[-1]==0
            u.mem_write(buf,raw)
            if n>15:w.put(dest,buf)
            w.put(dest+16,n);w.put(dest+24,15 if n<=15 else 31)
            w.set('rax',dest)
        else: raise AssertionError(hex(target))
        w.set('rip',pc+sz)
    w.steps(start,end,intercept)
    rows=[]
    for idx in range(19):
        dest=w.get('rbp')+0x1d0+32*idx
        n,cap=w.q(dest+16),w.q(dest+24)
        ptr=dest if cap<=15 else w.q(dest)
        rows.append(bytes(w.u.mem_read(ptr,n)).decode())
    return rows

def pe_selection(im,index):
    w=Win(im,0x7eeb70,0x7eebbb)
    obj,ui,edit,label,stop=0x40000100,0x40001000,0x40008000,0x40008100,0x400000f0
    w.put(obj+0x2f8,ui);w.put(ui+0x720,edit);w.put(ui+0x718,label)
    w.set('rcx',obj);w.set('edx',index);w.put(w.get('rsp'),stop)
    out=[]
    def boundary(u,pc,sz,_):
        if pc not in (0x7eeb8e,0x7eeb9a,0x7eebb5):return
        assert w.get('rcx') in (edit,label)
        out.append([('edit' if w.get('rcx')==edit else 'label'),bool(w.get('dl'))])
        w.set('rip',stop if pc==0x7eebb5 else pc+sz)
    w.steps(0x7eeb70,stop,boundary)
    assert out==[['edit',index!=5],['label',index!=5]]
    return out

def run(im):
    tools=ROOT/'analysis/tools'
    image=SimpleNamespace(read=partial(im.raw,'elf'),data=im.elf)
    r6b=runpy.run_path(str(tools/'replay-r6-z790-b.py'))
    elf_menu=r6b['constructor'](image)
    win_menu=pe_constructor(im)
    r6a=runpy.run_path(str(tools/'replay-r6-z790-a.py'))
    assert elf_menu==win_menu and len(win_menu)==19
    selections=[]
    for idx in range(19):
        el=r6b['selection'](image,idx)['set_hidden'];pe=pe_selection(im,idx)
        assert [a[1] for a in el]==[a[1] for a in pe]
        selections.append(pe[0][1])
    inventory=[]
    for bank in (0,1):
        harness=r6a['PageHarness'](image)
        output=[]
        old_put=harness.harness.put_string
        def capture(m,obj,raw):
            if len(raw)>1000:output.append(raw)
            old_put(m,obj,raw)
        harness.harness.put_string=capture
        page=harness.run(bank,'mapped',r6a['good_inputs']([0]*6,'mapped'))
        assert len(output)==1 and sha(output[0])==page['widget_sha256']
        lines=output[0].decode().splitlines()
        inventory.append({'bank':bank,'widget_sha256':page['widget_sha256'], 'mmio_requests':page['mmio_requests'], 'text':lines})
    mb=[]
    for target in (1,2,3,4):
        fields,complete,names=r6a['mailbox'](image,target,[0])
        assert len(fields)==44 and len(names)==41 and complete
        mb.append({'target':target,'names':names,'fields':[{k:f[k] for k in ('field','index','low','high','request_site')} for f in fields]})
    return {'menu':elf_menu,'set_hidden':selections,'mmio':inventory,'mailbox':mb}

if __name__=='__main__':
    import json
    path=Path(os.environ['OCTOOL_R7_INVENTORY_WORK']) / 'witness.json'
    path.write_text(json.dumps(run(Images()),indent=2)+'\n',encoding='utf-8')
    print('Normal dual-edition constructor and 38 selectors; two ELF MMIO pages and four ELF mailbox formatters.')
