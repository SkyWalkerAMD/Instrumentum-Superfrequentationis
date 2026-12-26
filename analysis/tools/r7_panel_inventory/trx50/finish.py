"""Generate the dual-build TR5 inventory from fixed local artifacts and baseline sources."""
import argparse
from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import runpy
import struct

import unicorn as uc
from unicorn import x86_const as x
import probe as img
from collect import extract, POS, stamp, external, HERE, ROOT

EXPECTED={'elf':'44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10',
          'pe':'04a6a6043b9b653737a3e7030ded0cd3f67289575f6959ef8096b0b1a2a1c609'}
SRCS = {'elf':'dist/octool-linux.zip!octool-linux/octool','pe':'../octool-windows/Tool.exe'}
EVID = 'docs/validation/'
BASE_REFS = {
    'named_clock':'docs/validation/r4-trx50-a-rea.json',
    'named_first':'docs/validation/tr5-first-apply-fields.json',
    'named_enable':'docs/validation/tr5-first-enable.json',
    'named_refresh':'docs/validation/r3-trx50-full-refresh.json',
    'second_ll':'docs/validation/r5-trx50-b-rea.json',
    'manual':'docs/validation/r5-trx50-a-rea.json',
    'win_clock_enable':'docs/validation/r5-wrx90-b-rea.json',
    'win_fch':'docs/validation/r6-wrx90-b-rea.json',
    'constructor':'docs/validation/r4-wrx90-b-rea.json',
    'fallback_power':'docs/validation/r6-trx50-a-rea.json',
    'fallback_eight':'docs/validation/r6-trx50-b-rea.json',
    'boundary':'docs/validation/r6-boundary-wrx90-trx50.json',
    'wrx90_fw_only':'docs/validation/r6-wrx90-a-rea.json',
    'public_registry':'gui/core/board_panel.cpp','named_core':'gui/core/board_tr5.cpp',
    'fallback_measurements':'gui/core/r6_trx50_a.cpp','fallback_write':'gui/core/r6_trx50_b.cpp',
}

def digest(b):return sha256(b).hexdigest()
def verify_sources():
    for k,p in [('elf',img.ELF),('pe',img.PE)]:
        assert digest(p)==EXPECTED[k],k
    for path in BASE_REFS.values(): assert (ROOT/path).is_file(),path

def meta_data(which,k):
    ptr=struct.Struct('<Q')
    expected=POS[which][k][2]
    if k=='elf':
        sm=0x1c29ea0 if which=='tr5_mb' else 0x1c2a100
        _,strings,md,method=struct.unpack('<4Q',img.read(k,sm,32))
    else:
        strings=0x45175c0 if which=='tr5_mb' else 0x4517720
        where=[]
        key=ptr.pack(img.pe_base+strings)
        i=img.PE.find(key)
        while i!=-1:
            if img.PE[i+16:i+24]==ptr.pack(img.pe_base+expected):where.append(i)
            i=img.PE.find(key,i+1)
        assert len(where)==1,where
        sm=img.pe.get_rva_from_offset(where[0]-8)
        _,ps,pd,pm=struct.unpack('<4Q',img.read(k,sm,32))
        assert ps-img.pe_base==strings
        md,method=pd-img.pe_base,pm-img.pe_base
    assert method==expected
    desc=struct.unpack('<14I',img.read(k,md,56))
    revision,count,table=desc[0],desc[4],desc[5]
    names=[]
    def value(i):
        h=strings+i*24
        _,n,_,shift=struct.unpack('<iiQq',img.read(k,h,24))
        return img.read(k,h+shift,n).decode('ascii')
    assert value(desc[1])==which
    for n in range(count):
        row=struct.unpack('<5I',img.read(k,md+4*(table+n*5),20))
        names.append(value(row[0]))
    return dict(static_metaobject=hex(sm),string_data=hex(strings),method_data=hex(md),revision=revision,
                dispatcher=hex(method),method_names=names)

def meta_execute(which,k):
    meta=meta_data(which,k)
    base=img.pe_base if k=='pe' else 0
    addr=POS[which][k][2]
    methods=POS[which][k][4:]
    size=0x47 if k=='pe' else img.syms[img.sym_by_va[addr]][1]
    vtable=({'tr5_mb':0x1084cb8,'tr5_mb2':0x1084ee8} if k=='pe' else
            {'tr5_mb':0x1c29c98,'tr5_mb2':0x1c29ef8})[which]
    vslot=0xf0 if k=='pe' else 0x108
    close=struct.unpack('<Q',img.read(k,vtable+vslot,8))[0]-base
    normals=[*methods,close]
    assert len(normals)==len(meta['method_names'])
    actual=[]
    for idx,expected in enumerate(normals):
        m=uc.Uc(uc.UC_ARCH_X86,uc.UC_MODE_64)
        regions=set()
        def put(at,data):
            for page in range(at&~4095,(at+len(data)+4095)&~4095,4096):
                if page not in regions:
                    m.mem_map(page,4096)
                    regions.add(page)
            m.mem_write(at,data)
        q=lambda n:struct.pack('<Q',n)
        sp,panel,argv,end=0x50800800,0x50802000,0x50803000,0x50804000
        put(base+addr,img.read(k,addr,size))
        put(base+vtable+vslot,img.read(k,vtable+vslot,8))
        put(sp,q(end))
        put(end,b'\xc3')
        put(panel,q(base+vtable))
        put(argv+8,q(argv+0x30))
        put(argv+0x30,q(argv+0x60))
        if k=='elf' and which=='tr5_mb':put(0x168a048,img.read(k,0x168a048,20))
        for target in normals:put(base+target,img.read(k,target,6))
        m.reg_write(x.UC_X86_REG_RSP,sp)
        for reg,val in zip((x.UC_X86_REG_RCX,x.UC_X86_REG_RDX,x.UC_X86_REG_R8,x.UC_X86_REG_R9) if k=='pe' else
                           (x.UC_X86_REG_RDI,x.UC_X86_REG_RSI,x.UC_X86_REG_RDX,x.UC_X86_REG_RCX),(panel,0,idx,argv)):
            m.reg_write(reg,val)
        entered=[]
        def check(machine,pc,sz,ud):
            if pc-base in normals:
                entered.append(pc-base)
                if pc-base!=close: machine.emu_stop()
        m.hook_add(uc.UC_HOOK_CODE,check)
        m.emu_start(base+addr,end,count=80)
        assert entered==[expected] and m.reg_read(x.UC_X86_REG_RIP)==(end if expected==close else base+expected),(k,idx,entered)
        actual.append(dict(index=idx,name=meta['method_names'][idx],rva=hex(expected),
                           stop='original closeEvent returned' if expected==close else 'entered original slot'))
    return dict(**{kk:vv for kk,vv in meta.items() if kk!='method_names'},vtable=hex(vtable),close_vtable_offset=hex(vslot),
                methods=actual,dispatcher_bytes=stamp(k,addr,size))

def menus():
    tool=runpy.run_path(str(ROOT/'analysis/tools/check-r5-tr5-board-boundaries.py'))
    mlib=tool['MENU']
    fixture=mlib['load_fixture']()
    for fn in fixture['functions']:
        assert img.read('elf',fn['address'],fn['size'])==bytes.fromhex(fn['code_hex']),fn['symbol']
    class PEImage:
        def read(self,addr,n):return img.read('pe',addr-img.pe_base,n)
    variants=[('Pro WS TRX50-SAGE WIFI',0x1022,-1,False,0,0),
              ('Pro WS WRX90E-SAGE SE',0x1022,-1,False,0,0),('prefix-TRX50-suffix',0x1002,-1,False,0,0),
              ('WRX90E/TRX50',0x1022,0x100,True,0x14a4,1),
              ('Pro WS trx50-SAGE WIFI',0x1022,0,False,0x14a4,0),
              ('Pro WS trx50-SAGE WIFI',0x1022,0x100,False,0,0),
              ('lowercase-wrx90e',0x1002,-1,True,0,1),
              ('Pro WS trx50-SAGE WIFI',0x1022,-1,False,0,0),
              ('Pro WS TRX50-SAGE WIFI',0x8086,0,True,0x14a4,1)]
    cases=[]
    for name,vendor,bdf,shimada,device,flag in variants:
        m=mlib['MenuMachine'](fixture,dict(board=name,vendor=vendor,tr5_bdf=bdf,shimada=shimada))
        outcome=m.run(mlib['AMD'])
        assert outcome['outcome']=='returned'
        elf=[dict(name=p['panel'],call=hex(p['call_site'])) for p in m.panels]
        pe=tool['windows_menu'](PEImage(),name,vendor,device,flag)
        named=vendor in (0x1002,0x1022) and ('TRX50' in name or 'WRX90E' in name)
        if named:
            assert [p['name'] for p in elf]==['tr5_mb2'] and pe['panel']=='tr5_mb2'
        else:
            assert ('tr5_mb' in [p['name'] for p in elf])==(vendor in (0x1002,0x1022) and (bdf!=-1 or shimada))
            assert (pe['panel']=='tr5_mb')==(vendor in (0x1002,0x1022) and (flag or (vendor==0x1022 and device==0x14a4)))
        cases.append(dict(dmi=name,host_vendor=hex(vendor),elf_search_bdf=bdf,elf_shimada=shimada,
                          pe_host_device=hex(device),pe_fallback_dword=flag,elf=elf,pe_first=pe['panel'],
                          pe_construction_rvas=pe['constructor_calls']))
    return cases

def call_evidence(which,k):
    addrs=POS[which][k]
    outcomes={}
    for label,fn in zip(['constructor','refresh','first_apply','second_apply','clock_apply'],addrs[3:]):
        code=img.decode(k,fn)
        calls=[(i,external(k,i)) for i in code if i.mnemonic=='call']
        lit=[(i,img.literal(k,img.rip(i))) for i in code if i.mnemonic=='lea' and img.rip(i)]
        notice=[hex(i.address) for i,name in calls if 'QMessageBox11information' in name or 'information@QMessageBox' in name]
        outcomes[label]=dict(function=stamp(k,fn),direct_refresh=[hex(i.address) for i,s in calls if img.dest(i)==addrs[4]],
                notice_calls=notice,literals={name:hex(i.address) for i,name in lit if name in ('Write','Applied!','TR5 MB')},
                direct_qt_calls={s:[hex(i.address) for i,n in calls if predicate(n)] for s,predicate in {
                    'QLabel.setText':lambda n:'QLabel7setText' in n or 'setText@QLabel' in n,
                    'QLineEdit.text':lambda n:'QLineEdit4text' in n or '?text@QLineEdit' in n,
                    'QLineEdit.setText':lambda n:'QLineEdit7setText' in n or 'setText@QLineEdit' in n,
                    'QAbstractButton.isChecked':lambda n:'QAbstractButton9isChecked' in n or 'isChecked@QAbstractButton' in n,
                    'QAbstractButton.setChecked':lambda n:'QAbstractButton10setChecked' in n or 'setChecked@QAbstractButton' in n,
                    'QWidget.setHidden':lambda n:'setHidden' in n,
                }.items() if any(predicate(n) for i,n in calls)})
    return outcomes

def rows(which,d):
    controls=d['elf']['objects']
    pos={tuple(obj['layout_row']):obj for obj in controls.values() if 'layout_row' in obj}
    data=[]
    for group,count,columns in [('first_apply',12,['verticalLayout','verticalLayout_2','verticalLayout_3']),
                                ('second_apply',8 if which=='tr5_mb' else 2,['verticalLayout_4','verticalLayout_5','verticalLayout_6'])]:
        for i in range(count):
            left,readout,edit=[pos[(col,i)] for col in columns]
            if which=='tr5_mb2':
                existing=('named_first' if group=='first_apply' else 'second_ll')
                status='ELF edit and label covered. Windows post-clock refresh/edit publication partial at baseline.'
            elif group=='first_apply':
                existing='fallback_power' if readout['object'] in ('label_8','label_40') else None
                status='First Apply unmapped at baseline. '+('Readback modeled by R6 Linux.' if existing else
                                                            'Readback device source and UI value unresolved at baseline.')
            else:
                existing='fallback_eight'
                if readout['object'] in ('label_20','label_21','label_27'):
                    status='ELF edit covered. R6-A Linux readback models load-line; 0x6c alternate input for label_21 is supplied.'
                else:
                    status='ELF second Apply edit covered. Independent refresh value is outside R6 power readback.'
            data.append(dict(section=group,row=i,caption=left['caption'],caption_widget=left['object'],
                             display_widget=readout['object'],display_initial_text=readout['caption'],edit_widget=edit['object'],
                             through_R6=status,baseline_reference=existing))
    return data

def result():
    verify_sources()
    allui=extract()
    panels={}
    for which,d in allui.items():
        coll={}
        for k,q in d.items():
            calls=call_evidence(which,k)
            meta=meta_execute(which,k)
            coll[k]=dict(setup=stamp(k,POS[which][k][0]),retranslate=stamp(k,POS[which][k][1]),
                         connect_slots_by_name=q['connect'][0],observed_setup_size=q['objects'][which]['size'],
                         qt_meta=meta,entries=calls)
        objects=[]
        assert set(d['elf']['objects'])==set(d['pe']['objects'])
        for name,one in d['elf']['objects'].items():
            two=d['pe']['objects'][name]
            common={z:one[z] for z in ('type','parent','offset','caption','title','layout_row') if z in one}
            assert all(two[z]==v for z,v in common.items())
            item={'object':name,**common,'elf_setObjectName':one['name_call'],'pe_setObjectName':two['name_call']}
            if 'caption_call' in one: item.update(elf_setCaption=one['caption_call'],pe_setCaption=two['caption_call'])
            if 'geometry' in one:item.update(elf_geometry=one['geometry'],pe_geometry=two['geometry'])
            objects.append(item)
        counts=dict(Counter(o['type'] for o in objects))
        panels[which]=dict(counts_per_build=counts,named_objects_including_panel=len(objects),
                           ui_member_count=len(objects)-1,original=coll,rows=rows(which,d),objects=objects)
    routes=menus()
    ctl=['d1_5','d1_6','checkBox','pushButton','pushButton_2','pushButton_7']
    assert all(all(any(o['object']==n for o in p['objects']) for n in ctl) for p in panels.values())
    selection=json.loads((HERE/'selection.json').read_text())
    return dict(schema='octool.r7.trx50-inventory.v1',baseline='ef08469',platform='TRX50',shared_named_board='WRX90E',
        hardware_accessed=False,original_inputs={k:dict(path=SRCS[k],sha256=v,image_base=hex(0 if k=='elf' else img.pe_base))
                                               for k,v in EXPECTED.items()},
        method='Run the original setupUi with its own retranslateUi to completion using Unicorn, from two builds times two panel classes. Allocate distinct synthetic widget addresses, record actual Qt call sites/parents and QVBoxLayout insertion, resolve the final UI member block by pointer identity. Simulate QString and Qt APIs. Verify every registered local method by running its static metacall; stop upon arrival except for all four returning close handlers. For modals, inspect full function instruction ranges. Board menus are separate original replays over synthetic PCI/DMI.',
        counts=dict(original_setup_and_translation_pairs=4,original_nested_translation_calls=4,
                    named_QObjects_by_build={k:sum(len(d[k]['objects']) for d in allui.values()) for k in ('elf','pe')},
                    local_qt_methods_executed_to_dispatch=sum(len(v[k]['qt_meta']['methods']) for p in panels.values() for v in [p['original']] for k in ('elf','pe')),
                    close_handlers_executed_to_return=4,matched_menu_inputs=len(routes),original_menu_executions=2*len(routes),
                    static_information_call_sites=sum(len(v['notice_calls']) for p in panels.values() for plat in p['original'].values() for v in plat['entries'].values()),
                    static_warning_menu_sites=2,public_fixture_or_live_hardware_runs_in_inventory=0),
        panels=panels,menu=dict(symbol='MainWindow::on_actionAM5_MB_2_triggered',elf=stamp('elf',0x8ee5f0),pe=stamp('pe',0xbdc3f0),
            matched_inputs=routes,
            meaning='AMD 0x1022/0x1002 and the case-sensitive substring WRX90E or TRX50 enter the same tr5_mb2 constructor. The unmatched spelling can reach tr5_mb on a separate condition. Linux uses FindPciDeviceById2 or GLOBAL_IS_SHIMADA. Windows tests the root device 1022:14a4 or a nonzero fallback dword. Neither spelling alone asserts that the physical board is present.',
            fallback_shown_windows=[
                dict(window='am5_tuners',opened_by='tr5_mb constructor',elf_constructor_call='0x9c731e',elf_target='0x6b9f70',elf_show='0x9c7326',pe_constructor_call='0xce0271',pe_target='0x542030',pe_show='0xce027c'),
                dict(window='am5_vrm_module',title='TR5 VCore0 Tuners',opened_by='board menu',elf_constructor_call='0x8ee75e',elf_target='0x6bf170',elf_show='0x8ee798',pe_constructor_call='0xbdc6ec',pe_target='0x545dc0',pe_show='0xbdc729'),
                dict(window='am5_vrm_module',title='TR5 VCore1 Tuners',opened_by='board menu',elf_constructor_call='0x8ee7d3',elf_target='0x6bf170',elf_show='0x8ee808',pe_constructor_call='0xbdc764',pe_target='0x545dc0',pe_show='0xbdc7a1')],
            unsupported_modal=dict(title='Error',message='Not Supported!',elf_call='0x8ee87d',pe_call='0xbdc49f'),
            attached_window_limit='These additional tuner entries use QWidget::show. Their own control rows and tuner operations are separate from the two TR5 board panels. PE menu replays stop on entry to the first constructor, then the companion windows are identified from original code and their literal window titles.'),
        baseline_references=BASE_REFS,
        control_coverage=dict(
            shared_named_menu='The two original exact-product examples and mixed/literal substring inputs call the same constructor, but captures retain separate board identities. The preserved WRX90E 1405 TMC firmware evidence belongs only to WRX90E.',
            named_buttons='Both original setup functions put a visible Apply BCLK button on the named panel. The Windows class registers method 3 on_pushButton_7_clicked. The Linux class registers closeEvent at method 3 and its original empty body returns; that method cannot serve as a clock setter. The observed setup asks Qt to auto-connect by name. Manually wired callbacks elsewhere were not exhaustively enumerated.',
            named_clock='d1_5 and d1_6 are the CLK1 and CLK0 edits. Baseline captured constructor-probes, clocks-init-refresh, clocks-refresh and Windows mb2-apply-bclk/mb2-bclk-refresh cover selected branches. Existing Windows FCH replay models first refresh clock behavior. The subsequent Windows edit and readout publication belongs to D.',
            named_enable='checkBox is sampled by first Apply, and the refresh sets it. Credits are confined to the recovered banked EC sequence/fixtures. E.g. enable-refresh is a separate capture action, not a Qt checkbox slot in these method tables.',
            named_second='ELF second Apply posts Write / Applied! and calls its full refresh. The inspected Windows function uses two QLabel.setText call sites before 0xce59c9, then destroys the message and both local objects and returns at 0xce5a23. The baseline Linux loadline and paged actions do not reproduce this Windows path.',
            fallback_buttons='The lower-case/alternate tr5_mb route has three registered clicks on both builds. manual-bclk-apply/refresh covers clock edits on both builds. fallback-vrm-apply supports the second Apply on Linux. R6 fallback-power-refresh independently models only d1_5, d1_6, label_8, label_40, label_20, label_21 and label_27. Other power helpers supplied fixed inputs in that prior replay.',
            fallback_enable='The fallback first Apply samples checkBox. It and the 12 upper editing rows belong to B; a same-named tr5_mb2 capture supplies no proof of this implementation.',
            modal_scope='Write / Applied! is the information dialog on the two main Apply buttons in both classes and builds. It is a UI observation. The two BCLK slots on the fallback panels and the Windows named BCLK slot do not contain the same direct QMessageBox::information call in their inspected bodies.'),
        selected_tracks={key:selection[key] for key in ('A','B','C','D')},
        risk_tiers={'UI':'Narrow metadata, translations, static slot boundaries, constructed widget state, source identities.',
                    'capture_only':'Rail, clock, OCP and Enable names refer to existing synthetic capture logic or open tracks. No live transaction was issued.',
                    'unresolved':'Physical rail/core identity, real clock/voltage/OCP response, live UI acceptance, controller variants and physical TRX50 firmware behavior.'},
        remaining=['Own screens of the three shown companion tuner windows; their constructors were identified, their control semantics were outside this board-panel inventory.',
                   'The Windows named second Apply pre-modal publication differs from the modeled Linux full-refresh path and merits a dedicated comparison after R7.',
                   'PE named post-clock gates, PE fallback second Apply, fallback first Apply and alternate controller reads are selected analyses, not already-recovered behavior.',
                   'Other Qt connections outside these board constructors and setup functions, the physical VRM/silicon meaning of each rail, board firmware behavior and real-device compatibility remain unresolved.'])

if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('--output',type=Path)
    p.add_argument('--check',type=Path)
    args=p.parse_args()
    out=result()
    data=(json.dumps(out,ensure_ascii=False,indent=2)+'\n').encode('utf-8')
    if args.output:args.output.write_bytes(data)
    if args.check:assert args.check.read_bytes()==data,'inventory changed'
    print(json.dumps(out['counts'],sort_keys=True))
    print('sha256',digest(data))
