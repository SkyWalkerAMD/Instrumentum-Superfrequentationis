from owners import *
from capstone.x86 import X86_OP_REG, X86_REG_RBP,X86_REG_RBX,X86_REG_R13,X86_REG_RSI,X86_REG_RDX

def literal(im,kind,ins,reg):
    ops=ins.operands
    if ins.mnemonic!='lea' or len(ops)!=2 or ops[0].type!=X86_OP_REG or ops[0].reg!=reg or ops[1].type!=X86_OP_MEM or ops[1].mem.base!=X86_REG_RIP:return None
    at=ins.address+ins.size+ops[1].mem.disp
    try: text=im.raw(kind,at,96).split(b'\0')[0].decode('ascii')
    except (ValueError,UnicodeDecodeError):return None
    if not text or not text.isprintable():return None
    return text

def controls(im):
    setup=list(im.dis.disasm(im.raw('elf',0x83b5b0,47746),0x83b5b0))
    translated=list(im.dis.disasm(im.raw('elf',0x838590,12313),0x838590))
    byoffset={}
    for i,ins in enumerate(setup):
        text=literal(im,'elf',ins,X86_REG_RSI)
        if not text or not re.fullmatch(r'(pushButton|radioButton|lineEdit|checkBox|domain|label)(?:_\d+)?',text):continue
        if not any(c.mnemonic=='call' and c.op_str=='0x1532bc0' for c in setup[i+1:i+11]):continue
        for p in reversed(setup[max(0,i-20):i]):
            if p.mnemonic!='mov' or len(p.operands)!=2:continue
            ops=p.operands
            # The UI pointer's field is assigned the newly constructed widget;
            # radio buttons are re-read by pointer after QButtonGroup::addButton.
            if ops[0].type==X86_OP_MEM and ops[0].mem.base==X86_REG_RBP and ops[1].type==X86_OP_REG:
                off=ops[0].mem.disp;break
            if ops[1].type==X86_OP_MEM and ops[1].mem.base==X86_REG_RBP and ops[0].type==X86_OP_REG and ops[0].reg==X86_REG_R13:
                off=ops[1].mem.disp;break
        else: continue
        assert off not in byoffset or byoffset[off][0]==text,(hex(off),text,byoffset.get(off))
        byoffset[off]=[text,ins.address,None,None]
    for i,ins in enumerate(translated):
        text=literal(im,'elf',ins,X86_REG_RDX)
        if not text or not any(c.mnemonic=='call' and c.op_str in ('0xdbb0c0','0xdd6610') for c in translated[i+1:i+10]):continue
        for p in reversed(translated[max(0,i-12):i]):
            ops=p.operands
            if p.mnemonic=='mov' and len(ops)==2 and ops[0].type==X86_OP_REG and ops[0].reg==X86_REG_R13 and ops[1].type==X86_OP_MEM and ops[1].mem.base==X86_REG_RBX:
                if ops[1].mem.disp in byoffset:
                    e=byoffset[ops[1].mem.disp];e[2]=text;e[3]=ins.address
                break
    return byoffset

if __name__=='__main__':
    im=Images();d=controls(im)
    print('named',len(d))
    for o,(n,a,t,b) in sorted(d.items()):
        if t or n in ('domain','domain_2','lineEdit_2','lineEdit_75'):print(hex(o),n,hex(a),t,hex(b) if b else None)
