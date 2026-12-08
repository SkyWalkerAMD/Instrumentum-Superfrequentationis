"""Read the Qt 5 method records and run only their ordinary dispatcher instructions."""
from struct import unpack
from unicorn import UC_HOOK_CODE
from unicorn import x86_const as x86

from forms import PANEL, UI, STOP, STACK, Replay, u64
from original import digest


DATA = {
    (False,"tr5_mb2"):(0x1c2a100,0x1c29ee8+16,0x108,0x56,
                       (0x9cd670,0x9ce3e0,0x9cf6d0,0x9cd660)),
    (True,"tr5_mb2"):(0x4517850,0x1084ee8,0xf0,0x47,
                      (0xce67a0,0xce5c90,0xce5750,0xce5a30,0x1d1bc0)),
    (False,"rw_ecram"):(0x1c27dc0,0x1c27ba8+16,0x108,0x45,
                       (0x698c20,0x698710,0x698c10)),
    (True,"rw_ecram"):(0x45157d8,0x1080f08,0xf0,0x31,
                      (0xcb44d0,0xcb4200,0x1d1bc0)),
}


def methods(im,name):
    mo,vt,close_offset,length,targets=DATA[im.windows,name]
    _,rawstr,rawtab,rawfn,_,_=unpack("<6Q",im.get(mo,48))
    string_rva,table_rva,fn=(v-im.base for v in (rawstr,rawtab,rawfn))
    header=unpack("<14I",im.get(table_rva,56))
    rev,total,pos=header[0],header[4],header[5]
    assert rev==8 and total==len(targets)
    def qtstr(index):
        row=string_rva+24*index
        extent=unpack("<i",im.get(row+4,4))[0]
        ptr=row+unpack("<q",im.get(row+16,8))[0]
        raw=im.get(ptr,extent+1)
        assert raw[-1]==0
        return raw[:-1].decode()
    assert qtstr(0)==name
    close=unpack("<Q",im.get(vt+close_offset,8))[0]
    assert close-im.base==targets[-1]
    rows=[]
    loc=im.base+fn
    instructions=0
    for cmd,idx in [(0,i) for i in range(total)]+[(1,0),(0,total)]:
        machine=Replay()
        machine.put(loc,im.get(fn,length))
        machine.put(PANEL,u64(im.base+vt))
        machine.put(im.base+vt+close_offset,u64(close))
        machine.put(UI+8,u64(UI+0x80));machine.put(UI+0x80,u64(UI+0xf0))
        targets_seen=[]
        for tgt in targets:
            # Map a sentinel at the asserted entry only. Never execute any slot body.
            machine.put(im.base+tgt,b"\xcc")
            def leave(uc,pc,sz,ctx):
                targets_seen.append(pc-im.base)
                uc.emu_stop()
            machine.cpu.hook_add(UC_HOOK_CODE,leave,begin=im.base+tgt,end=im.base+tgt)
        counter=[0]
        def count(_c,_p,_s,_a):
            counter[0]+=1
        machine.cpu.hook_add(UC_HOOK_CODE,count,begin=loc,end=loc+length-1)
        regs = ("RCX","RDX","R8","R9") if im.windows else ("RDI","RSI","RDX","RCX")
        for key,value in zip(regs,(PANEL,cmd,idx,UI)):
            machine.cpu.reg_write(getattr(x86,"UC_X86_REG_"+key),value)
        machine.cpu.reg_write(x86.UC_X86_REG_RSP,STACK+0xfc8)
        machine.put(STACK+0xfc8,u64(STOP))
        machine.cpu.emu_start(loc,STOP,count=100)
        if cmd==0 and idx < total:
            assert targets_seen==[targets[idx]]
            record=unpack("<5I",im.get(table_rva+4*pos+idx*20,20))
            rows.append(dict(id=idx,method=qtstr(record[0]),argument_count=record[1],
                             target_rva=hex(targets[idx]),dispatch_instructions=counter[0]))
        else:
            assert not targets_seen and machine.cpu.reg_read(x86.UC_X86_REG_RIP)==STOP
        instructions+=counter[0]
    return dict(static_metaobject_rva=hex(mo),string_table_rva=hex(string_rva),
                method_table_rva=hex(table_rva),qt_metadata_revision=rev,dispatcher_rva=hex(fn),
                dispatcher_bytes_sha256=digest(im.get(fn,length)),dispatch_length=length,
                widget_vtable_address_point=hex(vt),close_slot_offset=hex(close_offset),
                vtable_close_target=hex(close-im.base),slots=rows,
                controls_return_without_dispatch=[dict(qt_call=1,id=0),dict(qt_call=0,id=total)],
                original_dispatch_calls=total+2,original_dispatch_instructions=instructions)
