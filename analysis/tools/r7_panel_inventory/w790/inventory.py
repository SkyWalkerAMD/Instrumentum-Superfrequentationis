import argparse,hashlib,json,struct
from collections import Counter
import os
from pathlib import Path
from qtreplay import CLASS_DEF
from routes import ELF_META,PE_META,EXPECTED_DISPATCH,elf_read
from peqt import PESET
from peimage import PEFile
from symbols import load
HERE=Path(__file__).resolve().parent
FILES=['widgets.json','windows-widgets.json','routes.json','selection.json']
def sha(x):return hashlib.sha256(x).hexdigest()
def row(button,caption,display,edit,track,action,reader=None,writer=None):
    out={'button':button,'caption':caption,'display':display,'input':edit,'track':track,'baseline_public_actions':action}
    if reader:out['elf_refresh_call_rva']=hex(reader)
    if writer:out['elf_apply_call_rva']=hex(writer)
    return out
def report():
    elf=load();pe=PEFile();lr=elf_read(elf)
    work = Path(os.environ["OCTOOL_R7_INVENTORY_WORK"])
    el, wi, routes = [json.loads((work / name).read_bytes()) for name in FILES[:-1]]
    sel = json.loads((HERE / "selection.json").read_bytes())
    assert sha(elf)==sel['source']['elf_sha256'] and sha(pe.raw)==sel['source']['pe_sha256']
    panels={}
    spans={'elf':{},'windows':{}}
    def anchor(kind,name,rva,size):
        payload=(lr if kind=='elf' else pe.read)(rva,size)
        spans[kind][name]=dict(rva=hex(rva),bytes=size,sha256=sha(payload))
    anchor('elf','MainWindow::on_actionW790_MB_triggered',0x8f0120,0x29f)
    anchor('windows','MainWindow::on_actionW790_MB_triggered',0xbe5960,0x214)
    diffs=[]
    for idx,(name,defn) in enumerate(CLASS_DEF.items()):
        elobjs=el[name]['objects'];wobjs=wi[name]['objects']
        assert all(a['name']==b['name'] for a,b in zip(elobjs,wobjs,strict=True))
        observations=[]
        for a,b in zip(elobjs,wobjs,strict=True):
            merged={k:v for k,v in a.items() if not k.endswith('_rva')}
            common=lambda w:{k:v for k,v in w.items() if not k.endswith('_rva') and k not in ('geometry','size')}
            assert common(a)==common(b)
            for k in ('geometry','size'):
                if a.get(k)!=b.get(k):
                    diffs.append({'panel':name,'widget':a['name'],'attribute':k,'elf':a[k],'windows':b[k]})
                    del merged[k];merged[k+'_by_build']={'elf':a[k],'windows':b[k]}
            merged['set_object_name_rva']=[a['set_name_call_rva'],b['set_name_call_rva']]
            if 'set_text_call_rva'in a:merged['translated_setter_rva']=[a['set_text_call_rva'],b['set_text_call_rva']]
            observations.append(merged)
        by={w['name']:w for w in elobjs}
        counts=Counter(w['class'] for w in elobjs[1:])
        panels[name]={'window_title':('W790 MB','W790 VRM Tuners')[idx],'child_instances':len(elobjs)-1,
            'child_instances_by_qt_class':dict(sorted(counts.items())),
            'form_construction':{'elf_setup_then_retranslate_rvas':[hex(defn[0]),hex(defn[2])],
                'windows_setup_then_retranslate_rvas':[hex(v) for v in PESET[name]],
                'connectSlotsByName_elf_then_windows_rvas':[el[name]['connectSlotsByName'][0],wi[name]['connectSlotsByName'][0]],
                'rva_pair_order':['elf','windows']},'metaobject_dispatch':routes[name],'objects':observations}
        anchor('elf',name+'::setupUi',defn[0],defn[1]);anchor('elf',name+'::retranslateUi',defn[2],defn[3])
        for part,start in zip(('setupUi','retranslateUi'),PESET[name],strict=True):anchor('windows',name+'::'+part,start,pe.spans[start])
        for src,base,calls in (('elf',ELF_META[name],routes[name]['elf']),('windows',PE_META[name],routes[name]['windows'])):
            anchor(src,name+'::qt_static_metacall',base[3],defn[5] if src=='elf' else (0x47,0x64)[idx])
        start=(0xa2cce0,0xa353f0)[idx];anchor('elf',name+'::constructor',start,(0x1a1,0x1d66)[idx])
        start=(0xd5acb0,0xd5f260)[idx];anchor('windows',name+'::constructor',start,pe.spans[start])
        for v,row_ in enumerate(routes[name]['elf']['methods']):
            es=(0x949,0x8f2,0x81a,0x2d9,5) if idx==0 else (0xb8f,0x45e,0x446,0x466,0x466,5)
            lv,pv=[EXPECTED_DISPATCH[name][i][v] for i in (0,1)]
            anchor('elf',name+'::'+row_['slot'],lv,es[v])
            anchor('windows',name+'::'+row_['slot'],pv,pe.spans.get(pv,3))
        if idx==0:
            volts=['VCore_1.8V_In','FIVRA_1.8V_In','FAON_1.0v_In','EHV_1.8v_In','MC_VCCD','PCH_V082','PCH_V105','VNN Main']
            edits=['lineEdit']+['lineEdit_'+str(i) for i in range(2,9)]
            named=['label_'+str(i) for i in (8,9,10,11,12,13,14,16)]
            groups=['B','B','A','A','R6 B','R4 B','R4 B','R4 B']
            read_addresses=[0xa2c43f,0xa2c44b,0xa2c457,0xa2c463,0xa2c46f,0xa2c3c4,0xa2c3ef,0xa2c41a]
            writes=[0xa2d20a,0xa2d28f,0xa2d314,0xa2d399,0xa2d461,0xa2d51f,0xa2d5d8,0xa2d691]
            actions=[[]]*4+[['mc-vccd-apply','mc-vccd-refresh']]+[['rails-apply','rails-refresh']]*3
            rows=[row('pushButton',*vals) for vals in zip(volts,named,edits,groups,actions,read_addresses,writes,strict=True)]
            for j,v in enumerate(rows):
                assert by[v['display']]['text']==v['caption']
                if j<5:
                    assert by[v['display']]['grid_cell']==[j,1,1,1] and by[v['input']]['layout_index']==j
            lines=['VCore LL','FIVRA LL','VCore OCP','FIVRA OCP','FAON LL','EHV LL','FAON OCP','EHV OCP']
            for j,v in enumerate(lines):
                num=(12,13,14,15,20,21,22,23)[j];text='label_'+str((24,25,26,27,44,45,46,47)[j])
                assert by[text]['text']==v
                rows.append(row('pushButton_2',v,text,'lineEdit_'+str(num),'R3–R5',['vrm-second-apply'],
                                (0xa2c47c,0xa2c489,0xa2c4b0,0xa2c4bd,0xa2c496,0xa2c4a3,0xa2c4ca,0xa2c4d7)[j]))
            for label,edit,addr in [('CLK1','d1_5',0xa2c4e0),('CLK0','d1_6',0xa2c537)]:
                rows.append(row('pushButton_7',label,edit,edit,'D',['clocks-refresh'],addr))
            panels[name]['functional_rows']=rows
        else:
            opt=json.loads(Path('docs/validation/r6-w790-a-rea.json').read_bytes())['panel']
            mapping=[]
            for title,btn,heading,layout,form in zip(opt['row_titles'],['pushButton','pushButton_2','pushButton_4','pushButton_3'],
                    ['label','label_2','label_24','label_32'],['layoutWidget','layoutWidget_5','layoutWidget_2','layoutWidget_6'],opt['controls'],strict=True):
                assert by[heading]['text']==title and all(by[v['name']]['parent']==layout for v in form)
                names=[]
                for c in form:
                    ctrl=by[c['name']];assert ctrl['ui_offset']==c['ui_offset']
                    label=by[by[ctrl['layout_object']]['children_in_order'][0]]
                    names.append({'control':ctrl['name'],'caption':label['text'],'caption_object':label['name']})
                mapping.append({'row_title':title,'label':heading,'apply':btn,'controls':names,
                    'baseline_public_actions':['vrm-loadline-apply','vrm-loadline-refresh']})
            panels[name]['functional_rows']=mapping
            panels[name]['combo_options_per_row_from_R6']=opt['combos_per_row']
    modals=[]
    for j,(panel,button,la,lr_,pa,pr) in enumerate((
        ('w790_mb','pushButton',0xa2d6f6,0xa2d742,0xd5b8dc,0xd5b8fb),('w790_mb','pushButton_2',0xa2dfa0,0xa2dfec,0xd5b2ae,0xd5b2cd),
        ('w790_vrm_module','pushButton',0xa373d6,0xa37424,0xd61037,0xd6105e),('w790_vrm_module','pushButton_2',0xa37824,0xa37872,0xd60792,0xd607b9),
        ('w790_vrm_module','pushButton_4',0xa37c8f,0xa37cdd,0xd60d5d,0xd60d84),('w790_vrm_module','pushButton_3',0xa380ff,0xa3814d,0xd60a7d,0xd60aa4))):
        assert lr(la,1)==b'\xe8' and lr(lr_,1)==b'\xe8'
        assert la+5+struct.unpack('<i',lr(la+1,4))[0]==0xe97a60
        assert lr_+5+struct.unpack('<i',lr(lr_+1,4))[0]==EXPECTED_DISPATCH[panel][0][0]
        assert pe.read(pa,2)==b'\xff\x15' and 'information' in pe.iat[pa+6+struct.unpack('<i',pe.read(pa+2,4))[0]]
        assert pr+5+struct.unpack('<i',pe.read(pr+1,4))[0]==EXPECTED_DISPATCH[panel][1][0]
        modals.append({'panel':panel,'button':button,'normal_order':['Write / Applied!','refresh'],
               'elf_calls':[hex(la),hex(lr_)],'windows_calls':[hex(pa),hex(pr)]})
    return {'schema':'octool.r7.platform-inventory.v1','platform':'w790','display_name':'W790','baseline_commit':'ef0846966ca380b03d87546c1da618b506dde429',
        'hardware_accessed':False,'source_artifacts':{'elf':{'relative_source':'dist/octool-linux.zip!octool-linux/octool','sha256':sha(elf),'image_base':'0x0','spans':spans['elf']},
        'windows':{'relative_source':'../octool-windows/Tool.exe','sha256':sha(pe.raw),'image_base':hex(pe.base),'spans':spans['windows']}},
        'counts':{'distinct_top_level_windows':2,'child_instances_unique_per_build':175,'including_top_level_windows':177,
          'directly_editable_line_edits':30,'directly_editable_combo_boxes':16,'push_buttons':7,'unique_normal_board_rows':18,
          'independent_dialog_fields':28,'form_setup_replays_total_both_builds':4,'nested_retranslation_calls':4,
          'observed_instance_sets_including_roots_both_builds':354,'geometry_or_size_differences':len(diffs),
          'class_relative_methods':11,'method_dispatch_runs_both_builds':22,'close_event_returns_included':4,
          'non_dispatch_control_runs':8,'menu_inputs':6,'menu_replays_both_builds':12,'ordinary_modal_routes':6,
          'modal_static_call_sites_both_builds':24,'new_product_assertions':0,'new_physical_measurements':0},
        'method':'Unicorn executes both original setupUi functions and their nested retranslateUi per build. Memory-backed Qt boundaries record constructors, named objects, labels, layout insertion, grid cells and geometry. PE and ELF staticMetaObject metadata point to the dispatched original slot. Dispatch stops at first instruction except the actual close handler, which returns. Menu replay uses synthetic vendor and GNR values and original decision instructions. Modal call targets and their following refresh instructions are read statically from each binary.',
        'entry':{'slot':'MainWindow::on_actionW790_MB_triggered','elf_rva':'0x8f0120','windows_rva':'0xbe5960',
          'window_order':['w790_mb','w790_vrm_module'],'window_kind':'The menu constructs two independent QWidget instances with null parents and shows each. Each constructor sets its own title. References to the VRM dialog describe this independent top-level widget.',
          'normal_route':'Non-AMD PCI vendor and GNR flag clear; the menu does not consult DMI on the sampled ELF paths. Both original builds return an Error / Not Supported! warning for AMD. GNR selects W890, and the Windows build also opens GNR Tuners.',
          'cases':routes['menu_cases'],'apply_notifications':modals,
          'clock_apply':'The ELF and PE clock slots operate on d1_5 then d1_6. The complete slot disassemblies have no modal information call or explicit board refresh call. Details of write sequencing are assigned to D.'},
        'panels':panels,'original_geometry_differences':diffs,'assignments':sel['assignments'],
        'baseline_assessment':{'existing':['R4 models three EC voltage rows. R6 B models MC_VCCD only on the first Apply. Individual and combined second-Apply projections exist up to the eight-edit R5 operation. The independent window supports all four row Apply actions and all 28 fields from captured pages and supplied exponents in R6 A. The board clock readback exists.'],
          'r7_targeted':['A/B add four remaining first-Apply voltage rows. C derives construction-time calibration from ordinary captured responses and follows it into independent row readback. D covers the two-channel Apply BCLK slot.'],
          'pending':['Whole first-Apply orchestration across both regulator types, MC_VCCD and EC rails must be demonstrated with concrete source and simulations before it is called recovered. A/B split individual rail pairs.',
             'Inventory class and instance coverage is complete for the two original forms recorded here. Live Qt event-loop behavior, owner-modal blocking, all other menus, physical controller calibration, hardware write acceptance, actual voltage and clock changes, and physical-board acceptance were not exercised.',
             'The normal CPU/peripheral paths underlying individual actions are credited only to the referenced prior evidence or subsequent R7 tracks. An inventory dispatch to a slot is not a functional result for the entire slot.']},
        'risk_tiers':{'UI_identity_and_readback':'offline observations','ordinary_simulated_writes':'bounded capture-only, physical effects unverified'},
        'baseline_sources':['gui/core/board_panel.cpp','gui/core/board_w790.cpp','gui/core/r4_w790_b.cpp','gui/core/r5_w790_a.cpp','gui/core/r5_w790_b.cpp','gui/core/r6_w790_a.cpp','gui/core/r6_w790_b.cpp','docs/validation/r6-w790-a-rea.json','docs/validation/r6-w790-b-rea.json','docs/validation/r6-boundary-w790-w890.json']}
if __name__=='__main__':
    ap=argparse.ArgumentParser();group=ap.add_mutually_exclusive_group(required=True);group.add_argument('--output',type=Path);group.add_argument('--check',type=Path);a=ap.parse_args()
    rep=report()
    counts=Counter(row['class'] for panel in rep['panels'].values() for row in panel['objects'] if 'ui_offset' in row)
    for k,key in [('QLineEdit','directly_editable_line_edits'),('QComboBox','directly_editable_combo_boxes'),('QPushButton','push_buttons')]:assert counts[k]==rep['counts'][key]
    encoded=(json.dumps(rep,indent=2,ensure_ascii=True)+'\n').encode()
    if a.output:a.output.write_bytes(encoded)
    if a.check:assert a.check.read_bytes()==encoded
    print(json.dumps(rep['counts'],sort_keys=True))
