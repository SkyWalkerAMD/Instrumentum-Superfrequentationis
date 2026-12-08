from source import *
import re
from capstone.x86 import X86_OP_IMM,X86_OP_MEM,X86_REG_RIP

def pe_router(im,cls):
    meta=pe_moc(im,cls)
    start=meta['metacall_rva']
    body=list(im.dis.disasm(im.raw('pe',start,75),start))
    m=next((ins for ins in body if ins.mnemonic in ('mov','movsxd') and len(ins.operands)==2 and ins.operands[1].type==X86_OP_MEM and ins.operands[1].mem.scale==4),None)
    if not m:
        if len(meta['methods'])==1:
            branches=[start]
        else:
            return meta,[]
    else:
        table=m.operands[1].mem.disp
        branches=struct.unpack('<'+'I'*len(meta['methods']),im.raw('pe',table,4*len(meta['methods'])))
    rows=[]
    for (name,argc),start in zip(meta['methods'],branches):
        end=next(ins for ins in im.dis.disasm(im.raw('pe',start,95),start) if ins.mnemonic in ('jmp','call','ret'))
        direct=end.operands[0].imm if end.mnemonic in ('jmp','call') and end.operands[0].type==X86_OP_IMM else None
        rows.append((name,argc,start,end.address,end.mnemonic,end.op_str,direct))
    return meta,rows

def pe_string_sites(im, words):
    goals={}
    for word in words:
        for p in occurrences(im.pe,word.encode()+b'\0'):
            if p and im.pe[p-1] not in (0,0xcc):continue
            goals[im.p_rva(p)]=word
    if not goals: return []
    textsect=next(x for x in im.exe.sections if x.Name.rstrip(b'\0')==b'.text')
    raw=textsect.get_data()
    base=textsect.VirtualAddress
    out=[]
    for match in re.finditer(b'[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]',raw):
        p=match.start(); at=base+p
        dest=at+7+struct.unpack_from('<i',raw,p+3)[0]
        if dest in goals:
            try: fn=im.pe_fn(at)[0]
            except StopIteration: fn=None
            out.append((goals[dest],at,fn,dest))
    return out

if __name__=='__main__':
    import sys
    im=Images()
    for cls in ('MainWindow','intel_ctl','adl_timings','intel_memtime','intel_vf_curve','intelvf','vfpoints','vfpoints_ring','intel_report_ui'):
        meta,rows=pe_router(im,cls)
        print(cls,len(rows),hex(meta['metacall_rva']),[(n,hex(br),hex(d) if d else op) for n,argc,br,en,m,op,d in rows if cls!='MainWindow' or any(k in n.lower() for k in ('control','timing','vf','intel_mainstream'))])
    print('ctorrefs',[(s,hex(p),hex(f) if f else None,hex(d)) for s,p,f,d in pe_string_sites(im,['OCMB Final VF Ratio','OCMB Max Atom Ratio','Disable TVB Vmax Stress','HWP Max Ratio','ICCMAX Unlimit','Disable Ring DownBin','PL1','0 IA Core','3 GT Media','Voltage in mv'])])
    for n,(pc,sz) in im.syms.items():
        if 'Ui_' in n and any(x in n for x in ('intel_ctl','adl_timings','vfpoints')) and (('retranslateUi' in n) or ('setupUi' in n)):
            print('ui',n,hex(pc),sz)
    for name,start,size in im.symbols('intel_ctl','on_pushButton_4_clicked'):
        if '.cold' in name:continue
        inst=list(im.dis.disasm(im.raw('elf',start,size),start))
        print('case',[(hex(t.address),t.mnemonic,t.op_str) for t in inst if t.mnemonic in ('cmp','lea','jmp') and t.address <start+610])
