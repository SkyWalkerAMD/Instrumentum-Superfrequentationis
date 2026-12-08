"""Rebuild the W890 original UI inventory. All external calls stop at a fake object boundary."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import struct

from capstone.x86 import X86_OP_MEM, X86_OP_IMM
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UC_HOOK_CODE
from unicorn import x86_const as reg

from originals import ROOT, Image, SHA, digest


PANELS = {
    'w890_mb': dict(setup=(0xa39770,18417), base='rbx', translate=(0xa382f0,5236),
                    meta=0x168dce0, strings=0x168ddc0, router=0xa7c910, elf_table=0x168dc88,
                    pe_obj=0x451cdb0, pe_table=0xda2a3c, pe_vtable=0x1090630,
                    pe_setup=0xd67820,pe_setup_base='r14',pe_translate=0xd66c20,refresh=(0xa3e080,2565)),
    'w890_vrm_module': dict(setup=(0xa41950,24423), base='rbp', translate=(0xa401d0,6005),
                    meta=0x168df60, strings=0x168e080, router=0xa7cb70, elf_table=0x168df20,
                    pe_obj=0x451cfa8, pe_table=0xda2b98, pe_vtable=0x1090828,
                    pe_setup=0xd6efd0,pe_setup_base='rsi',refresh=(0xa479d0,4635)),
}
STOP=0x62000000
STACK=0x60000000
HEAP=0x61000000


def widgets(elf, name, config):
    code=elf.dis(*config['setup'])
    rows={}
    named={}
    for i,call in enumerate(code):
        if call.mnemonic!='call' or call.op_str!='0x1532bc0':
            continue
        before=code[max(0,i-22):i]
        literal=next(o for o in reversed(before) if o.mnemonic=='lea' and elf.notes(o))
        text=elf.notes(literal)
        if text==name:
            continue
        store=next(o for o in reversed(before) if o.mnemonic=='mov' and o.operands[0].type==X86_OP_MEM
                   and o.reg_name(o.operands[0].mem.base)==config['base'])
        obj=store.operands[0].mem.disp
        idx=next(k for k,o in enumerate(code) if o.address==store.address)
        ctor=next(o for o in reversed(code[max(0,idx-15):idx]) if o.mnemonic=='call')
        cls=re.match(r'_ZN\d+(Q[A-Za-z0-9]+)C[12]E',elf.notes(ctor))
        assert cls, (text,elf.notes(ctor))
        assert obj%8==0 and obj not in rows and text not in named
        rows[obj]=dict(name=text,qt_class=cls[1],ui_member=hex(obj),name_literal_site=hex(literal.address),
                       name_setter_site=hex(call.address))
        named[text]=obj
    assert list(sorted(rows))==list(range(0,len(rows)*8,8))
    return rows


def iat(i):
    return i.address+i.size+i.operands[0].mem.disp if i.mnemonic=='call' and i.operands[0].type==X86_OP_MEM else None


def pe_bindings(pe,name,cfg,rows):
    code=pe.dis(cfg['pe_setup'],pe.runtime_funcs[cfg['pe_setup']]); names={r['name']:r for r in rows.values()}
    offsets={}; recognized=set();setter=0xf87978
    for k,ins in enumerate(code):
        if iat(ins)!=setter:
            continue
        before=code[max(0,k-20):k]
        lit=next(o for o in reversed(before) if o.mnemonic=='lea' and pe.notes(o))
        text=pe.notes(lit)
        if text==name:
            continue
        mem=next(o for o in reversed(before) if o.mnemonic=='mov' and o.operands[0].type==X86_OP_MEM
                 and o.reg_name(o.operands[0].mem.base)==cfg['pe_setup_base'])
        offset=mem.operands[0].mem.disp
        assert offset not in offsets and text not in recognized
        recognized.add(text); offsets[offset]=text
        names[text].update(pe_ui_member=hex(offset),pe_name_literal_site=hex(lit.address),pe_name_setter_site=hex(ins.address))
    assert recognized==set(names),(set(names)-recognized,recognized-set(names))
    assert sorted(offsets)==list(range(0,len(rows)*8,8))
    return offsets


class Replay:
    """Map only the named function and return through mocked Qt/peripheral calls."""
    def __init__(self, image, spans, external):
        self.image=image
        self.virt_base=image.base
        self.uc=Uc(UC_ARCH_X86,UC_MODE_64)
        self.pages=set()
        self.heap=HEAP
        self.count=0
        self.done=False
        self.external=external
        self.boundary=None
        self.regs={n:getattr(reg,'UC_X86_REG_'+n.upper()) for n in ('rax','rbx','rcx','rdx','rdi','rsi','r8','r9','rsp','rip')}
        self.starts=set()
        self.calls={}
        for start,size in spans:
            code=image.dis(start,size)
            assert sum(q.size for q in code)==size,(hex(start),size)
            self.put(self.virt_base+start,image.read(start,size))
            self.starts.update(self.virt_base+q.address for q in code)
            self.calls.update({self.virt_base+q.address+q.size:q.address for q in code if q.mnemonic=='call'})
        for start,size in spans:
            for ins in image.dis(start,size):
                if (ins.mnemonic in ('call','jmp') and ins.operands[0].type==X86_OP_IMM
                    and self.virt_base+ins.operands[0].imm not in self.starts):
                    self.map(self.virt_base+ins.operands[0].imm,1)
        self.map(STACK,0x20000)
        self.map(STOP,1)
        self.map(0x63000000,0x1000)
        self.uc.reg_write(reg.UC_X86_REG_FS_BASE,0x63000000)
        self.r('rsp',STACK+0x10008)
        self.put(self.r('rsp'),struct.pack('<Q',STOP))
        self.uc.hook_add(UC_HOOK_CODE,self.hook)

    def r(self,key,value=None):
        if value is None:
            return self.uc.reg_read(self.regs[key])
        self.uc.reg_write(self.regs[key],value)

    def map(self,address,size):
        for pg in range(address&~4095,(address+size+4095)&~4095,4096):
            if pg not in self.pages:
                self.uc.mem_map(pg,4096)
                self.pages.add(pg)

    def put(self,address,value):
        self.map(address,len(value)); self.uc.mem_write(address,value)

    def ptr(self,address):
        return struct.unpack('<Q',self.uc.mem_read(address,8))[0]

    def putptr(self,address,value):
        self.put(address,struct.pack('<Q',value))

    def alloc(self,n):
        out=self.heap; self.heap+=(n+15)&~15; self.map(out,n); return out

    def site(self):
        return self.calls[self.ptr(self.r('rsp'))]

    def ret(self,value=None):
        if value is not None:
            self.r('rax',value)
        rsp=self.r('rsp'); self.r('rip',self.ptr(rsp)); self.r('rsp',rsp+8)

    def hook(self,uc,address,size,_):
        if address==STOP or address==self.boundary:
            self.done=True; uc.emu_stop(); return
        if address in self.starts:
            self.count+=1
        else:
            self.external(self,address-self.virt_base)

    def run(self,rva):
        self.uc.emu_start(self.virt_base+rva,0,count=40000)
        assert self.done, 'bounded replay did not stop at return/boundary'


def retranslate(elf,config,rows):
    captures={}; strings={}; qnums={}
    def external(m,pc):
        rd=m.r('rdi'); rs=m.r('rsi')
        if pc==0x150f900:
            loc=m.r('rdx'); word=elf.literal(loc)
            assert word
            q=m.alloc(24); m.put(q,struct.pack('<ii',-1,len(word))); m.putptr(rd,q)
            strings[q]=(word,loc,m.site()); m.ret(rd)
        elif pc in (0xd33800,0xdd6610,0xdbb0c0):
            name=qnums[rd]; word,loc,translation=strings[m.ptr(rs)]
            assert name not in captures
            captures[name]=dict(text=word,literal_rva=hex(loc),translation_call=hex(translation),setter_call=hex(m.site()))
            m.ret()
        elif pc==0x4e6070:
            m.ret()
        else:
            raise ValueError(f'unexpected translation boundary {pc:#x}')
    m=Replay(elf,[config['translate']],external); ui=m.alloc(len(rows)*8); root=m.alloc(8);qnums[root]='window'
    for offset,r in rows.items():
        obj=m.alloc(8); qnums[obj]=r['name']; m.putptr(ui+offset,obj)
    m.r('rdi',ui); m.r('rsi',root); m.run(config['translate'][0])
    for row in rows.values():
        if row['name'] in captures:
            row['translation']=captures[row['name']]
    return m.count,captures['window'],len(captures)


def qt_meta(image,strings,meta):
    header=struct.unpack('<14I',image.read(meta,56))
    assert header[0]==8 and header[1]==0
    count,first=header[4:6]
    def string(i):
        ref,n,alloc,pad,delta=struct.unpack('<iIIIq',image.read(strings+24*i,24))
        assert (ref,alloc,pad)==(-1,0,0)
        return image.read(strings+24*i+delta,n).decode()
    return string(0),[string(struct.unpack('<I',image.read(meta+4*(first+5*i),4))[0]) for i in range(count)]


def slots(name,cfg,elf,pe):
    meta=cfg['meta']; string=cfg['strings']; elf_name,methods=qt_meta(elf,string,meta)
    assert elf_name==name
    ps,pm,pr=(v-pe.base for v in struct.unpack('<3Q',pe.read(cfg['pe_obj']+8,24)))
    assert qt_meta(pe,ps,pm)==(name,methods)
    e_router=cfg['router']; e_spans=[(e_router,101)] if name=='w890_mb' else [(e_router,33),(0xa7cb00,110)]
    p_table=cfg['pe_table']; p_spans=[(pr,p_table-pr)]
    result=[]
    routing_runs=0; instructions=0
    for i,method in enumerate(methods):
        row=dict(method_index=i,method=method)
        for img,spans,router,table,key in ((elf,e_spans,e_router,cfg['elf_table'],'elf'),(pe,p_spans,pr,p_table,'pe')):
            if key=='elf':
                target=table+struct.unpack('<i',img.read(table+i*4,4))[0]
            else:
                target=struct.unpack('<I',img.read(table+i*4,4))[0]
            op=img.dis(target,15)[0]
            if method=='closeEvent':
                # Both images dispatch closeEvent by the simulated object vtable.
                if key=='elf':
                    sym=next(s for s in elf.symbols if s==f'_ZN{len(name)}{name}10closeEventEP11QCloseEvent')
                    callback=elf.symbols[sym][0]
                else:
                    vt=cfg['pe_vtable']; loc=struct.unpack('<Q',pe.read(vt-8,8))[0]-pe.base
                    signature,offset,_,desc,_,loc_self=struct.unpack('<6I',pe.read(loc,24))
                    assert signature==1 and offset==0 and loc_self==loc and pe.literal(desc+16)==f'.?AV{name}@@'
                    callback=struct.unpack('<Q',pe.read(vt+0xf0,8))[0]-pe.base
            else:
                assert op.mnemonic=='jmp' and op.operands[0].type==X86_OP_IMM
                callback=op.operands[0].imm
                if key=='elf':
                    assert any(method in s and name in s for s in img.names[callback])
            def external(m,pc):
                raise ValueError(f'unexpected routing target {pc:#x}')
            m=Replay(img,spans,external); m.put(img.base+table,img.read(table,len(methods)*4))
            obj=m.alloc(16); args=m.alloc(16); ind=m.alloc(16); vt=m.alloc(0x160)
            m.putptr(obj,vt); m.putptr(args+8,ind); m.putptr(ind,m.alloc(8))
            if method=='closeEvent':
                m.putptr(vt+(0x108 if key=='elf' else 0xf0),img.base+callback if callback else STOP)
            if key=='elf':
                m.r('rdi',obj); m.r('rsi',0); m.r('rdx',i); m.r('rcx',args)
            else:
                m.r('rcx',obj); m.r('rdx',0); m.r('r8',i); m.r('r9',args)
            m.boundary=img.base+callback if callback else STOP; m.map(m.boundary,1);m.run(router)
            row[key]={'qt_jump_branch':hex(target),'body_rva':hex(callback) if callback else None,
                      'router_instruction_steps':m.count}
            if method=='closeEvent':
                row[key]['dispatch']='virtual slot '+('0x108' if key=='elf' else '0xf0')
            routing_runs+=1; instructions+=m.count
        result.append(row)
    return dict(qt_metadata={'elf':{'string_rva':hex(string),'meta_rva':hex(meta),'router_rva':hex(e_router)},
                             'pe':{'string_rva':hex(ps),'meta_rva':hex(pm),'router_rva':hex(pr)}},
                methods=result),routing_runs,instructions


READERS={
    'elf':{0x3a4180:'Rd_ECSMB_Byte',0x3ce3a0:'rd_vcore',0x3cc420:'rd_vcore2',0x432770:'rd_ll',
           0x3cc950:'rd_ll2',0x3bff40:'rd_ocp1',0x3c0230:'rd_ocp2'},
    'pe':{0x28db10:'Rd_ECSMB_Byte',0x43da80:'rd_vcore',0x43c380:'rd_vcore2',0x437890:'rd_ll',
          0x436760:'rd_ll2',0x438ea0:'rd_ocp1',0x439550:'rd_ocp2'},
}


def read_labels(image,rows,toggled):
    kind=image.kind; linux=kind=='elf'; start,size=PANELS['w890_mb']['refresh'] if linux else (0xd66680,image.runtime_funcs[0xd66680]); readers=READERS[kind]
    setters=[]; reads=[]; widgets={}; parents={}; strings={}; iats={}
    def external(m,pc):
        a,b,c=(m.r(k) for k in (('rdi','rsi','rdx') if linux else ('rcx','rdx','r8')))
        if pc in readers:
            n=len(reads);value=1 if toggled==n else 0
            data=dict(kind=readers[pc],callee=hex(pc),caller=hex(m.site()))
            if readers[pc]=='Rd_ECSMB_Byte':
                data['address']=hex(a&255);data['command']=hex(b&255)
            else:
                data['parent_member']=hex(parents[a])
            reads.append(data);m.ret(value);return
        if pc==0x1431cd0 or iats.get(pc)=='decimal':
            assert c&0xffffffff==10; sid=m.alloc(16)
            value=struct.unpack('<i',struct.pack('<I',b&0xffffffff))[0];m.put(sid,struct.pack('<ii',-1,len(str(value))))
            m.putptr(a,sid); strings[sid]=value;m.ret(a);return
        if pc==0xdd6610 or iats.get(pc)=='label':
            assert len(reads)==19
            setters.append(dict(name=widgets[a],value=strings[m.ptr(b)],setter=hex(m.site())));m.ret();return
        if iats.get(pc)=='dtor':
            m.ret();return
        raise ValueError(f'unexpected {kind} refresh boundary {pc:#x}')
    m=Replay(image,[(start,size)],external)
    if not linux:
        for index,(loc,kind_) in enumerate([(0xf87718,'decimal'),(0xf8a178,'label'),(0xf87a10,'dtor')]):
            addr=0x64000000+16*index; m.map(addr,1); m.putptr(image.base+loc,addr);iats[addr-image.base]=kind_
    panel=m.alloc(0xa0); ui=m.alloc(len(rows)*8);m.putptr(panel+0x50,ui)
    for off in (0x30,0x38,0x40,0x48):
        parent=m.alloc(16);m.putptr(panel+off,parent);parents[parent]=off
    for row in rows.values():
        off=int(row['ui_member' if linux else 'pe_ui_member'],16); obj=m.alloc(8)
        m.putptr(ui+off,obj); widgets[obj]=row['name']
    m.r('rdi' if linux else 'rcx',panel);m.run(start)
    assert len(reads)==len(setters)==len({s['name'] for s in setters})==19
    return reads,setters,m.count


def differential(elf,pe,rows):
    traces={};steps={}
    for image in (elf,pe):
        reads,base,n=read_labels(image,rows,None);steps[image.kind]=n
        detail=[]
        for index in range(len(reads)):
            changed,new,m=read_labels(image,rows,index);steps[image.kind]+=m
            assert changed==reads and [s['name'] for s in new]==[s['name'] for s in base]
            k,=[j for j in range(len(new)) if base[j]['value']!=new[j]['value']]
            detail.append({'reader_order':index+1,'publish_order':k+1,'display':base[k]['name'],
                           'base':base[k]['value'],'one':new[k]['value'],'setter':base[k]['setter'],**reads[index]})
        traces[image.kind]=detail
    result=[]
    for linux,windows in zip(traces['elf'],traces['pe'],strict=True):
        sites=('caller','callee','setter'); common={k:v for k,v in linux.items() if k not in sites}
        assert common=={k:v for k,v in windows.items() if k not in sites}
        common['elf']={k:linux[k] for k in sites};common['pe']={k:windows[k] for k in sites}
        result.append(common)
    return result,steps


def inputs_for_slot(elf,rows,start,size):
    code=elf.dis(start,size); grouped={}
    for idx,i in enumerate(code):
        if i.mnemonic!='call' or i.op_str not in ('0xddc6d0','0xdc75c0'):
            continue
        regname='rsi' if i.op_str=='0xddc6d0' else 'rdi'
        mem=next(o for o in reversed(code[max(0,idx-12):idx]) if o.mnemonic=='mov' and
                 o.op_str.startswith(regname+', qword ptr [rax'))
        name=rows[mem.operands[1].mem.disp]['name']; grouped.setdefault(name,[]).append(hex(i.address))
    return grouped


def directory_report():
    elf=Image('elf'); pe=Image('pe'); panels={}; routing_steps=0; routing_runs=0; translations=0; translation_steps=0
    result={'schema':'octool.r7.original-panel-inventory.v1','platform':'W890','baseline':'ef08469',
            'sources':{'elf':{'artifact':'dist/octool-linux.zip!octool-linux/octool','sha256':SHA['elf'],'base':'0x0'},
                       'pe':{'artifact':'../octool-windows/Tool.exe','sha256':SHA['pe'],'base':hex(pe.base)}},
            'hardware_accessed':False,'coordinates':'Hexadecimal RVAs, including PE coordinates. UI member offsets begin at each edition’s Ui_ object.',
            'method':'Original Qt method records, router and vtables; independent setupUi object-name literal/store/setter in both images. Replay every method router to its external callback in Unicorn; replay both ELF retranslateUi bodies with mock Qt and both motherboard refresh bodies with independent memory-backed callback returns. Public source coverage is evaluated at baseline ef08469.',
            'panels':panels}
    for panel,cfg in PANELS.items():
        rows=widgets(elf,panel,cfg);pe_bindings(pe,panel,cfg,rows)
        n,title,t=retranslate(elf,cfg,rows);translation_steps+=n;translations+=t
        slots_,runs,steps=slots(panel,cfg,elf,pe);routing_runs+=runs;routing_steps+=steps
        slots_['named_members_by_class']=dict(sorted(Counter(r['qt_class'] for r in rows.values()).items()))
        slots_['named_ui_members_each_edition']=len(rows)
        slots_['same_name_different_member_offsets']=sum(r['ui_member']!=r['pe_ui_member'] for r in rows.values())
        slots_['form_translation']=title
        linux=panel=='w890_mb'; loci=(0xa3eaef,0xd6597a) if linux else (0xa48c52,0xd6a883)
        for img,loc in zip((elf,pe),loci,strict=True):
            ins=img.dis(loc,15)[0]; caption=img.notes(ins)
            assert caption==('W890 MB' if linux else 'W790 VRM Tuners')
            slots_.setdefault('constructor_window_title',{})[img.kind]=dict(rva=hex(loc),text=caption)
        spans={'elf':{'setupUi':cfg['setup'],'retranslateUi':cfg['translate'],'refresh':cfg['refresh']},
               'pe':{'setupUi':(cfg['pe_setup'],pe.runtime_funcs[cfg['pe_setup']]),
                     'refresh':(int(slots_['methods'][0]['pe']['body_rva'],16),pe.runtime_funcs[int(slots_['methods'][0]['pe']['body_rva'],16)])}}
        for img in (elf,pe):
            slots_.setdefault('function_spans',{})[img.kind]={k:{'rva':hex(a),'size':s,'sha256':digest(img.read(a,s))} for k,(a,s) in spans[img.kind].items()}
        for method in slots_['methods']:
            if not method['method'].startswith('on_pushButton'):
                continue
            symbol=next(s for s in elf.names[int(method['elf']['body_rva'],16)] if method['method'] in s)
            a,size=elf.symbols[symbol];method['elf']['symbol']=symbol
            getters=inputs_for_slot(elf,rows,a,size);method['input_widget_getter_sites_elf']=getters
        slots_['widgets']=list(rows.values());panels[panel]=slots_
        if linux:
            slots_['original_readback_differential'],refresh_steps=differential(elf,pe,rows)
    mb=panels['w890_mb']; vrm=panels['w890_vrm_module']; vrmmethods={m['method']:m for m in vrm['methods']}
    mb['constructor_targeting']={'selectors':['0x78c','0x78d','0x78e','0x78f'],'parent_members':['0x30','0x38','0x40','0x48'],
        'normal_addresses':['0xa0','0xa4','0xa8','0xac'],'when_b4_probe_detected':['0xa0','0xb0','0xb4','0xac'],
        'elf_probe_call':'0xa3ebbd','elf_alternate_destination_calls':['0xa3ebcf','0xa3ebdd'],
        'hidden_in_both_probe_outcomes':['label_49','d1_5','pushButton_7','label_48','d1_6'],
        'elf_hide_calls':['0xa3ebf2','0xa3ec07','0xa3ec1c','0xa3ec31','0xa3ec42'],'elf_first_refresh_call':'0xa3ec4a',
        'prior_functional_evidence':'docs/validation/r4-w890-b-rea.json'}
    mb['baseline_coverage']=[{'controls':['label_9','label_18'],'scope':'board-vcore2-refresh publicly decodes these two voltage labels; four remaining first-page callback values are outside its inputs. The original parent::rd_vcore at 0x3ce3a0 dispatches via its object; no claim about real hardware follows from tagged numeric returns.','owner':'gui/core/r6_w890_a.cpp','track':'A'},
        {'controls':['label_13','label_14','label_16','label_20','label_22'],'scope':'rails-refresh already exposes the five EC byte display values. R7 B extends whole-panel publication and invalid/missing input handling.','owner':'gui/core/board_w890.cpp','track':'B'},
        {'controls':['label_24','label_25','label_44','label_45','lineEdit_12','lineEdit_13','lineEdit_20','lineEdit_21'],'scope':'Four LL read/publish pairs and four secondary Apply edit bindings. R5 OCP captures represent the preceding voltage and load-line callbacks as abstract boundaries and expose the OCP outputs.','owner':'gui/core/r5_w890_b.cpp','track':'C'},
        {'controls':['lineEdit','lineEdit_2','lineEdit_3','lineEdit_4','lineEdit_5','lineEdit_9'],'scope':'Six primary Apply edits for controller rails with no public primary motherboard voltage-Apply action at the baseline.','owner':'gui/core/board_panel.cpp','track':'D'},
        {'controls':['lineEdit_6','lineEdit_7','lineEdit_8','lineEdit_10','lineEdit_11'],'scope':'Five additional direct-EC inputs of the same primary Apply. R6 supports their read labels. Their independent writing semantics are outside this inventory.','owner':'gui/core/board_w890.cpp'},
        {'controls':['lineEdit_14','lineEdit_15','lineEdit_22','lineEdit_23','label_26','label_27','label_46','label_47'],'scope':'board-ocp-apply and board-ocp-refresh already support these four OCP requests and returns.','owner':'gui/core/r5_w890_b.cpp'},
        {'controls':['pushButton_7','d1_5','d1_6','label_48','label_49'],'scope':'Original constructor hides the BCLK controls. The clock button callback returns immediately (ELF 0xa3ed00, PE 0x1d1bc0).','owner':'gui/core/r4_w890_b.cpp'},
        {'controls':['pushButton_3'],'scope':'Dis OCP delegates to the +0x30 controller (ELF 0xa3ed28, PE 0xd66004); effect is an abstract boundary. No physical protection changes were run.'}]
    vrm['rows']=[]
    for domain,button,selector,member,page,read,base in [('VCore_1.8V_In','pushButton','0x78c','0x30',0,'0xa0','0xa0'),
          ('FAON_1.0v_In','pushButton_4','0x78d','0x38',0,'0xa4','0x80'),('FIVRA_1.8V_In','pushButton_2','0x78d','0x38',1,'0xa4','0x80'),
          ('EHV_1.8v_In','pushButton_3','0x78e','0x40',0,'0xa8','0x80'),('MC_VDD0','pushButton_6','0x78f','0x48',0,'0xac','0x80'),('MC_VDD1','pushButton_5','0x78f','0x48',1,'0xac','0x80')]:
        slot=vrmmethods['on_'+button+'_clicked'];inputs=list(slot['input_widget_getter_sites_elf']);
        assert len(inputs)==7
        if domain.startswith('MC_VDD'):
            assert inputs[0]==('lineEdit_13' if page==0 else 'lineEdit_16')
        vrm['rows'].append(dict(domain=domain,button=button,selector=selector,parent_member=member,page=page,return_address=read,
                               baseline_apply_address=base,inputs=inputs))
    vrm['baseline_coverage']={'core':['gui/core/board_w890.cpp','gui/core/r4_w890_a.cpp','gui/core/r5_w890_a.cpp','gui/core/r6_w890_b.cpp'],
        'actions':['vrm-refresh','vrm-dual-refresh','vrm-ehv-refresh','vrm-mc-refresh','vrm-vmin-apply','vrm-mc-apply','vrm-rail-apply'],
        'prior_evidence':['docs/validation/r5-w890-a-rea.json','docs/validation/r6-w890-b-rea.json'],
        'scope':'All six independent button rows and 42 getter-bound inputs appear at baseline. R6 covers the full ELF publication groups (7, 21, 28 and 42 cumulative fields) and four Windows button paths through entry to refresh. Windows refresh body publication is a separate R7 A task. The motherboard B4 probe does not replace the independent dialog objects.'}
    result['counts']={'editions':2,'original_panels':2,'matching_named_ui_members_per_edition':sum(p['named_ui_members_each_edition'] for p in panels.values()),
                      'same_name_different_member_offsets':sum(p['same_name_different_member_offsets'] for p in panels.values()),
                      'qt_router_replays':routing_runs,'qt_router_original_instruction_steps':routing_steps,
                      'elf_retranslation_replays':2,'elf_retranslation_setters_including_window_titles':translations,
                      'elf_retranslation_original_instruction_steps':translation_steps,'motherboard_refresh_input_vectors':20,
                      'motherboard_refresh_original_replays':40,'motherboard_refresh_original_instruction_steps':refresh_steps,
                      'motherboard_qt_setter_events':40*19,'original_runs':routing_runs+2+40,'live_devices':0}
    result['limits']=['The one-at-a-time 0/1 callback return matrix establishes exact association, arithmetic and publication order for the tested values. It brackets the lower controller implementations, transport status, absent hardware, and firmware-dependent behavior.',
                      'Qt objects are synthetic. ELF widget classes come from constructor symbols, translated strings from original ELF call sites, and PE object-name/member pairs from the original Windows setupUi. Native Qt rendering, physical control response, and firmware variants require separate evidence.',
                      'Constructor addressing and standalone VRM page/read/write ownership are cross-referenced to the named archived R4–R6 instruction replays. The fresh original replay counts exclude those archived runs.',
                      'The local imported Claude archive path was unavailable. Inventory and source comparisons use the named fixed binaries and versioned project evidence.']
    return result


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--check',action='store_true');args=p.parse_args();path=ROOT/'docs/validation/r7-w890-inventory.json'
    report=directory_report(); data=(json.dumps(report,indent=2,ensure_ascii=False)+'\n').encode('utf8')
    if args.check:
        assert path.read_bytes()==data
    else:
        path.write_bytes(data)
    print(json.dumps(report['counts'],sort_keys=True))
