from qtreplay import *
from peimage import PEFile
PESET={'w790_mb':(0xd5c8e0,0xd5bec0),'w790_vrm_module':(0xd62230,0xd61890)}
def winqt(pe,name):
    setup,translate=PESET[name]
    uc=Uc(UC_ARCH_X86,UC_MODE_64)
    for st,sz in ((SENTINEL,0x10000),(STACK-0x10000,0x20000),(UI,0x20000),(PANEL,0x20000),(HEAP,0x100000),(QS,0x10000)):
        uc.mem_map(st,sz)
    uc.mem_map(pe.base,(pe.pe.OPTIONAL_HEADER.SizeOfImage+4095)&~4095)
    for sec in pe.pe.sections:
        if sec.SizeOfRawData:
            uc.mem_write(pe.base+sec.VirtualAddress,pe.raw[sec.PointerToRawData:sec.PointerToRawData+sec.SizeOfRawData])
    uc.mem_write(QS,struct.pack('<ii',-1,0))
    def g(n): return uc.reg_read(getattr(xr,'UC_X86_REG_'+n.upper()))
    def p(n,v): uc.reg_write(getattr(xr,'UC_X86_REG_'+n.upper()),v)
    def q(a): return struct.unpack('<Q',uc.mem_read(a,8))[0]
    def putq(a,v): uc.mem_write(a,struct.pack('<Q',v))
    def string(a): return pe.read(a-pe.base,512).split(b'\0')[0].decode('utf8')
    obj={PANEL:{'class':'QWidget','parent':None}}
    layout=defaultdict(list);strings={};links=[];next_heap=HEAP
    def allocate(*_):
        nonlocal next_heap
        p('rax',next_heap);next_heap+=0x100
    alloc=pe.base+0xe51c2c
    uc.mem_write(alloc,b'\xc3');uc.hook_add(UC_HOOK_CODE,allocate,begin=alloc,end=alloc)
    noops=('??1QString','?setContentsMargins','?setBaseSize','?setLineWidth','?setFrameShape','?setFrameShadow')
    def cb(uc,address,size,tag):
        sp=g('rsp');site=q(sp)-pe.base-6
        a,b,c,d=[g(x) for x in ('rcx','rdx','r8','r9')]
        if tag.startswith('?objectName'):
            strings[b]='';putq(b,QS);p('rax',b);return
        if tag.startswith('?fromUtf8') or tag.startswith('?translate'):
            strings[a]=string(c if tag.startswith('?translate') else b);putq(a,QS);p('rax',a);return
        if tag.startswith('?setObjectName'):
            obj[a]['name']=strings[b];obj[a]['set_name_call_rva']=hex(site);return
        if tag.startswith(('?setText','?setWindowTitle')):
            obj[a]['text']=strings[b];obj[a]['set_text_call_rva']=hex(site);return
        if tag.startswith('??0QRect'):
            uc.mem_write(a,struct.pack('<4I',b&0xffffffff,c&0xffffffff,d&0xffffffff,q(sp+0x28)&0xffffffff));p('rax',a);return
        if tag.startswith('??0QSize'):
            uc.mem_write(a,struct.pack('<2I',b&0xffffffff,c&0xffffffff));p('rax',a);return
        if tag.startswith('?setGeometry'):
            obj[a]['geometry']=list(struct.unpack('<4i',uc.mem_read(b,16)));return
        if tag.startswith('?resize'):
            obj[a]['size']=[b,c];return
        if tag.startswith(('?addWidget','?addLayout')):
            idx=len(layout[a]);layout[a].append(b)
            if 'GridLayout' in tag:obj[b]['grid_cell']=[c,d,q(sp+0x28)&0xffffffff,q(sp+0x30)&0xffffffff]
            else:obj[b]['layout_index']=idx
            obj[b]['layout_object']=a;return
        if tag.startswith('?connectSlotsByName'):
            assert q(sp)==SENTINEL
            matches=[i.address for i in pe.ins(setup) if i.mnemonic=='jmp' and
                     i.operands[0].type==X86_OP_MEM and
                     pe.iat.get(i.address+i.size+i.operands[0].mem.disp,'').startswith('?connectSlotsByName')]
            assert len(matches)==1
            links.append(hex(matches[0]));return
        ctor=re.match(r'\?\?0(Q(?:H|V)BoxLayout|QGridLayout|QWidget|QFrame|QLabel|QLineEdit|QPushButton|QComboBox)@',tag)
        if ctor:
            obj[a]={'class':ctor.group(1),'parent':b if b in obj and ctor.group(1)!='QHBoxLayout' else None}
            p('rax',a);return
        if not tag.startswith(noops):raise ValueError(tag)
    calls={**pe.calls(setup),**pe.calls(translate)}
    for index,(iat,tag) in enumerate(sorted(calls.items())):
        stub=SENTINEL+0x100+index*16;uc.mem_write(stub,b'\xc3');putq(pe.base+iat,stub)
        uc.hook_add(UC_HOOK_CODE,cb,tag,begin=stub,end=stub)
    p('rcx',UI);p('rdx',PANEL);p('rsp',STACK-8);putq(STACK-8,SENTINEL)
    uc.emu_start(pe.base+setup,SENTINEL,count=32000)
    assert g('rip')==SENTINEL,(hex(g('rip')),name)
    offsets={q(UI+i):i for i in range(0,0x400,8) if q(UI+i)}
    for address,record in obj.items():
        if record['parent']:record['parent']=obj[record['parent']]['name']
        if record.get('layout_object'):record['layout_object']=obj[record['layout_object']]['name']
        if address!=PANEL:record['ui_offset']=hex(offsets[address])
    for address,items in layout.items():obj[address]['children_in_order']=[obj[x]['name'] for x in items]
    assert len(obj)==1+len(offsets)==len({x['name'] for x in obj.values()})
    return list(obj.values()),links
if __name__=='__main__':
    pe=PEFile();r={}
    linux=json.loads((Path(os.environ["OCTOOL_R7_INVENTORY_WORK"])/'widgets.json').read_text(encoding='utf8'))
    for name in PESET:
        rows,connections=winqt(pe,name)
        print(name,len(rows),connections)
        scrub=lambda row:{k:v for k,v in row.items() if not k.endswith('_rva')}
        differences=[(a['name'],scrub(a),scrub(b)) for a,b in zip(rows,linux[name]['objects'],strict=True) if scrub(a)!=scrub(b)]
        print('object differences',differences)
        r[name]={'objects':rows,'connectSlotsByName':connections}
    (Path(os.environ["OCTOOL_R7_INVENTORY_WORK"])/'windows-widgets.json').write_text(json.dumps(r,indent=2)+'\n',encoding='utf8')
