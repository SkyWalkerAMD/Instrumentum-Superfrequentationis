"""Recover names from every setObjectName call and replay all translated captions."""
from collections import Counter
import re
import runpy
import struct

from capstone.x86_const import X86_OP_IMM, X86_OP_MEM
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86

from original import ROOT, Image, digest

SHARED = runpy.run_path(str(ROOT / "analysis/tools/replay-board-w790.py"))
Replay, u64 = SHARED["Replay"], SHARED["u64"]
PANEL, UI, WL, QD, STACK, STOP = (SHARED[k] for k in ("PANEL","UI","WIDGETS","QDATA","STACK","STOP"))
FORM = {
    ("tr5_mb2", False): (0x9c9ee0,0x3686, "rbp", 0x9c8ee0,0xff2),
    ("tr5_mb2", True): (0xce7e00,0x226f, "r14", 0xce74b0,0x945),
    ("rw_ecram", False): (0x697be0,0x87d, "r12", 0x697970,0x262),
    ("rw_ecram", True): (0xcb5050,0x6d2, "rsi", 0xcb55b9,0xcb56f0-0xcb55b9),
}


def names(im, panel, setup, length, ui_reg):
    code = im.instructions(setup,length)
    result = {}
    pos = 0
    for i, ins in enumerate(code):
        target = (im.annotation(ins) if ins.mnemonic == "call" else "")
        if "setObjectName" not in target:
            continue
        recent = code[pos:i]
        ref = next(k for k in reversed(recent) if k.mnemonic == "lea" and im.rip(k) and im.cstr(im.rip(k)[0]))
        name = im.cstr(im.rip(ref)[0])
        if name == panel:
            ofs, cls = None, "QWidget"
        else:
            stores = [k for k in recent if k.mnemonic == "mov" and k.operands[0].type == X86_OP_MEM
                      and k.reg_name(k.operands[0].mem.base) == ui_reg]
            assert len(stores) >= 1, (panel,name)
            store = stores[-1]
            ofs = store.operands[0].mem.disp
            assert ofs >= 0 and ofs % 8 == 0
            cls = ""
            for event in reversed(recent):
                if event.address >= store.address or event.mnemonic != "call":
                    continue
                ann = im.annotation(event)
                match = re.search(r"\?\?0(Q[A-Za-z]+)@@|_ZN\d+(Q[A-Za-z]+)C[12]", ann)
                if match:
                    cls = next(v for v in match.groups() if v)
                    break
            assert cls, (panel, name, store.op_str)
        assert name not in result and ofs not in [v["ui_offset"] for v in result.values()]
        result[name] = dict(ui_offset=ofs, qt_type=cls, name_reference=hex(ref.address),
                            set_name_call=hex(ins.address))
        pos = i + 1
    assert [row["ui_offset"] for row in result.values()] == [None]+list(range(0,8*(len(result)-1),8))
    return result


def translated(im, panel, loc, n, objects):
    m = Replay()
    imbase = im.base
    m.put(imbase + loc,im.get(loc,n))
    offset_name = {v["ui_offset"]:k for k,v in objects.items()}
    target_name = {PANEL:panel}
    for u,name in offset_name.items():
        if u is not None:
            m.put(UI+u,u64(WL+u))
            target_name[WL+u]=name
    cpu = m.cpu
    reg = lambda r: cpu.reg_read(getattr(x86, "UC_X86_REG_"+r))
    setreg = lambda r,v: cpu.reg_write(getattr(x86, "UC_X86_REG_"+r),v)
    defined = {}
    seen = {}
    qt = {}
    if im.windows:
        for index,(iat,key) in enumerate(((0xf87918,"translate"),(0xf8a228,"title"),(0xf8a178,"label"),
                                         (0xf8a200,"button"),(0xf87a10,"destruct"))):
            p = 0x60520000 + index * 16
            m.put(imbase + iat,u64(p))
            defined[p]=key
    else:
        defined.update({0x150f900:"translate",0xd33800:"title",0xdd6610:"label",0xdbb0c0:"button"})

    def callback(_cpu, pc, size, data):
        key = defined[pc]
        if key == "destruct":
            return
        if im.windows:
            first, second, third = reg("RCX"),reg("RDX"),reg("R8")
        else:
            first, second, third = reg("RDI"),reg("RSI"),reg("RDX")
        end = struct.unpack("<Q",cpu.mem_read(reg("RSP"),8))[0]-imbase
        if key == "translate":
            context, text = im.cstr(second-imbase),im.cstr(third-imbase)
            assert context == panel and text
            qt[first] = (text,hex(third-imbase))
            m.put(first,u64(QD))
            setreg("RAX",first)
        else:
            name = target_name[first]
            assert name not in seen
            text, location = qt[second]
            seen[name] = dict(caption=text,literal=location,set_text_call=hex(end-(6 if im.windows else 5)))
    for addr in defined:
        m.hook(addr,callback)
    count = Counter()

    def count_original(_uc,pc,size,unused):
        count[pc] += 1
    cpu.hook_add(UC_HOOK_CODE,count_original,begin=imbase+loc,end=imbase+loc+n-1)
    start,end = imbase+loc,STOP
    if im.windows and panel=="rw_ecram":
        setreg("RDI",PANEL)
        setreg("RSI",UI)
        setreg("RBP",STACK+0x800)
        end=start+n
    elif im.windows:
        setreg("RCX",UI);setreg("RDX",PANEL)
    else:
        setreg("RDI",UI);setreg("RSI",PANEL)
    setreg("RSP",STACK+0xf68)
    m.put(STACK+0xf68,u64(STOP))
    cpu.emu_start(start,end,count=12000)
    assert reg("RIP")==end and seen[panel]["caption"]=="Form"
    return seen,dict(original_instructions_executed=sum(count.values()),
                     distinct_original_instruction_starts=len(count),
                     qt_setters=len(seen), untranslated_context=panel)


def recover(im, name):
    setup,length,ureg,loc,n=FORM[name,im.windows]
    objects=names(im,name,setup,length,ureg)
    captions,counts=translated(im,name,loc,n,objects)
    for typ,row in objects.items():
        row.update(captions.get(typ,{}))
    return objects,dict(setup_rva=hex(setup),setup_length=length,setup_sha256=digest(im.get(setup,length)),
                        caption_rva=hex(loc),caption_length=n,caption_sha256=digest(im.get(loc,n)),
                        named_objects=len(objects),classes=dict(sorted(Counter(o["qt_type"] for o in objects.values()).items())),
                        **counts)


if __name__ == "__main__":
    for win in (False,True):
        im=Image(win)
        for name in ("rw_ecram","tr5_mb2"):
            obj,count=recover(im,name)
            print(win,name,count,[(k,v["qt_type"],v.get("caption","")) for k,v in obj.items()])
