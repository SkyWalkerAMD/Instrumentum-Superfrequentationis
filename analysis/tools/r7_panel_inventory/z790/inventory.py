"""Regenerate the Z790 Wave 1 inventory from the two fixed originals and R6 foundation."""
import argparse
import json
import subprocess
from collections import Counter
from pathlib import Path
from source import Images,ROOT,ELF_HASH,PE_HASH,sha
from ui import pe_router,controls
from witness import run
import re
import pefile

HERE=Path(__file__).resolve().parent
OUT=ROOT/'docs/validation/r7-z790-inventory.json'
BASE='ef0846966ca380b03d87546c1da618b506dde429'

def atbase(path):
    return subprocess.check_output(['git','show',BASE+':'+path],cwd=ROOT)

def slot(im,cls,method):
    prefix='_ZN'+str(len(cls))+cls+str(len(method))+method
    match=[(n,a,s) for n,(a,s) in im.syms.items() if n.startswith(prefix) and '.cold' not in n and '.' not in n]
    assert len(match)==1,(cls,method,match)
    return match[0][1]

def build():
    im=Images();fresh=run(im);ui=controls(im)
    im.exe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_IMPORT']])
    hidden_iat=[s.address-im.base for d in im.exe.DIRECTORY_ENTRY_IMPORT if d.dll==b'Qt5Widgets.dll' for s in d.imports if s.name==b'?setHidden@QWidget@@QEAAX_N@Z']
    assert hidden_iat==[0xf89990]
    hidden_calls=[i.address+i.size+i.operands[0].mem.disp for i in im.dis.disasm(im.raw('pe',0x7eeb70,0x4c),0x7eeb70) if i.address in (0x7eeb8e,0x7eeb9a,0x7eebb5)]
    assert hidden_calls==hidden_iat*3
    pe={}; menus={}; method_count={}
    for cls in ('intel_ctl','adl_timings','intel_memtime','intel_vf_curve','MainWindow'):
        m,rows=pe_router(im,cls)
        name='qt_meta_data_'+cls
        ma,_=im.syms['_ZL'+str(len(name))+name]
        count=int.from_bytes(im.raw('elf',ma+16,4),'little')
        method_count[cls]={'elf_methods':count,'pe_methods':len(m['methods']),'pe_qt_metacall':hex(m['metacall_rva']),'pe_method_table':hex(m['header_rva']),'elf_method_table':hex(ma)}
        listed=[]
        for idx,(n,argc,case,end,transfer,op,dest) in enumerate(rows):
            if cls=='MainWindow' and n not in ('on_actionVF_Points_triggered','on_actionIntel_VF_triggered','on_actionVF_Curve_triggered','on_actionMemory_Timings_triggered','on_actionControls_triggered'):continue
            row={'method':n,'pe_method_index':idx,'pe_case':hex(case),'pe_callback_rva':hex(dest) if dest else None,'elf_callback_symbol_rva':hex(slot(im,cls,n))}
            if dest is None:row['pe_indirect_dispatch']=op
            listed.append(row)
        pe[cls]=listed
    button_status=['B7 core/cache controls support explicit offset, target/mode and maximum OC ratio. Original six-domain dispatch and cross-domain effects are partially mapped.','B7 Turbo ratio groups exposes two banks of eight entries through individual fields. Original aggregate Apply Ratios slot behavior pending.','Creation and caption verified; aggregate limit button behavior pending.','R5/R6 original-index capture coverage is listed in settings below.','Sync all P and Atom clocks is a distinct original slot; the B7 Turbo ratio groups page edits one table field.','Fixed ring original slot differs from B7 minimum/maximum controls; exact equivalence pending.','B7 clock page reads only; original Apply BCLK slot behavior pending.','The original per-core matrix is visible in the screenshot. Packed per-core voltage/mode, favored masks and selector-to-CPU mapping remain pending.','Original XOC control is recorded as present in its UI definition only; active/displayed state for this target is unverified.','The snapshot and original UI show Toggle Dynamic Mem. State propagation remains pending.','The original profile exporter is distinct from the B7 single-purpose snapshots. Profile completeness pending.','The original profile importer is a separate slot. Imported-field equivalence pending.','Per-core Synch All Overrides control is present; full cross-core semantics pending.','Loop Boost Curve is its own original slot. Correspondence with VF point reads pending.']
    buttons=[]
    for idx in range(14):
        name='pushButton' if idx==0 else 'pushButton_'+str(idx+1)
        off,named=next((o,info) for o,info in ui.items() if info[0]==name)
        route=next(r for r in pe['intel_ctl'] if r['method']=='on_'+name+'_clicked')
        assert named[2]
        buttons.append({'qt_name':name,'caption':named[2],'elf_ui_offset':hex(off),'elf_name_load':hex(named[1]),'elf_caption_load':hex(named[3]),'elf_slot':route['elf_callback_symbol_rva'],'pe_slot':route['pe_callback_rva'],'base_comparison':button_status[idx]})
    evidence_menu=json.loads(atbase('docs/validation/r6-z790-b-rea.json'))
    selection=re.search(r'items\{\{(.*?)\}\}',atbase('gui/core/r6_z790_b.cpp').decode(),re.S)
    source_names=re.findall(r'"([^"]+)"',selection.group(1))
    assert fresh['menu']==source_names==evidence_menu['constructor_items']
    related=['Power / performance PL1','Power / performance PL2','Power / performance package time-window field','ICCMax numeric control','ICCMax mode/flags; exact original unlimit semantics unverified','R6 selected VF ratio capture','R6 per-core ratio capture','Core / cache maximum OC ratio (cache domain)','No exact client Atom OCMB ratio controller established','Ring / LLC minimum','Ring / LLC maximum','Exact OS Max Ratio setting unverified; HWP request is separate','Power / performance HWP minimum','Power / performance HWP maximum','BCLK adaptive voltage','Ring DownBin setting','TVB configuration','R5 dual-SET TVB capture','R5 Vmax TVB capture']
    menu=[{'index':i,'label':n,'target_edit_hidden':fresh['set_hidden'][i],'base_original_slot_status':'original-slot capture available' if i in (5,6,17,18) else 'menu label present; matching original-slot capture pending','related_base_function':related[i]} for i,n in enumerate(source_names)]
    pages=[]
    for row in fresh['mmio']:
        names=[x[:50].strip() for x in row['text'] if re.fullmatch(r'.{50}[0-9]+',x)]
        groups=[[],[],[],[],[],[],[]];grp=0
        for line in row['text']:
            if line.startswith('==='):grp+=1
            elif re.fullmatch(r'.{50}[0-9]+',line):groups[grp].append(line[:50].strip())
        assert [n for g in groups for n in g]==names
        pages.append({'bank':row['bank'],'mmio_calls':row['mmio_requests'],'numeric_rows':len(names),'widget_sha256':row['widget_sha256'],'groups':groups})
    assert pages[0]['groups']==pages[1]['groups']
    selected=fresh['mailbox'][0]['fields']; mb_names=[f['field'] for f in selected]
    for row in fresh['mailbox']:
        assert len(row['fields'])==44 and len(row['names'])==41 and row['names']==[x['field'] for x in row['fields'][:33]+row['fields'][36:]]
    paths=['gui/core/r4_z790_a.cpp','gui/core/r4_z790_b.cpp','gui/core/r5_z790_a.cpp','gui/core/r5_z790_b.cpp','gui/core/r6_z790_a.cpp','gui/core/r6_z790_b.cpp','gui/core/intel_memory.cpp','gui/core/board_panel.cpp','gui/intelvfpanel.cpp','gui/intelocpanel.cpp','gui/intelturbopanel.cpp','gui/inteluncorepanel.cpp','gui/intelclockpanel.cpp','gui/main.cpp','cli/commands.cpp']
    source={p:sha(atbase(p)) for p in paths}
    hwsrc=atbase('gui/core/intel_memory.cpp').decode().split('std::vector<IntelMemoryField> &intelMemoryFields',1)[1].split('};',1)[0]
    generic=re.findall(r'\{"([^"\n]+)",0x[0-9a-f]+,\d+,\d+,\d+',hwsrc)
    menu_actions=[r.decode() for r in re.findall(rb'\{"z790", "([^"]+)"',atbase('gui/core/board_panel.cpp'))]
    assert menu_actions==['tvb-write','tvb-report','ocmb-ratio-write','ocmb-ratio-read']
    anchors={}
    for kind,m in {'elf':{'Controls menu':(0x8ec1e0,16),'Write':(0x851f80,16),'selector':(0x8478a0,16),'MMIO formatter':(0x8aa9e0,25054),'ADL Times formatter':(0x3043b0,13982),'ADL Times caller':(0x6a7fc3,5),'core V/F enumeration':(0x393be0,16),'ring V/F enumeration':(0x393ee0,16),'ratio report accessor':(0x381e80,16),'V/F Points core show call':(0xa0243b,5),'V/F Points ring show call':(0xa03fce,5)},'pe':{'Controls menu constructor call':(0xbddd68,5),'constructor item preparation':(0x7eb89b,0x7ebd1b-0x7eb89b),'constructor item count':(0x7ebd26,11),'Write':(0x7f43b0,16),'selector':(0x7eeb70,0x4b),'ADL Times refresh':(0x50cf70,16),'V/F Points menu':(0xbe2200,16)}}.items():
        anchors[kind]={n:{'rva':hex(pc),'size':size,'sha256':sha(im.raw(kind,pc,size))} for n,(pc,size) in m.items()}
    return {'schema':'octool.r7.z790.inventory.v1','platform':'Z790','base':BASE,'hardware_accessed':False,'original_process_executed':False,
      'fixed_inputs':{'elf':{'source':'dist/octool-linux.zip!octool-linux/octool','sha256':ELF_HASH},'pe':{'source':'../octool-windows/Tool.exe','sha256':PE_HASH,'image_base':hex(im.base)}},'source_windows':anchors,'source_digest_at_base':source,
      'methods':'Qt5 method descriptors and original dispatch tables, libstdc++/MSVC string constructor witnesses, synthetic setHidden boundaries, native MMIO formatter to Qt setText and native ADL Times loop to its stream. All emulation uses fixed file-backed regions and synthetic local memory. PE slot addresses are RVAs. ELF function names are from its symbol table.',
      'counts':{'elf_native_scenarios':26,'pe_native_scenarios':20,'constructor_witnesses_each_edition':1,'normal_selections_each_edition':19,'mmio_complete_pages_elf':2,'mailbox_complete_formatters_elf':4,'menu_items_each_edition':19,'original_index_settings_with_slot_capture_at_base':4,'original_index_settings_pending_at_base':15,'original_intel_ctl_pushbutton_caption_slot_pairs':14,'elf_mmio_numeric_rows_per_observed_page':pages[0]['numeric_rows'],'elf_mailbox_numeric_rows_per_formatter':len(selected),'elf_mailbox_stored_names_per_formatter':41,'public_fixture_scenarios_run_by_inventory':0},
      'qt_methods':method_count,'selected_method_routes':pe,'intel_controls_buttons':buttons,'settings':menu,'settings_editor':{'elf':{'selector':'domain_2 +0x188','value':'lineEdit_2 +0x190','target':'lineEdit_75 +0x298','caption':'label_68 +0x290'},'pe':{'panel_ui':'+0x2f8','target_offset':'+0x720','caption_offset':'+0x718','normal_hidden_values_checked':19,'setHidden_import':'Qt5Widgets.dll ?setHidden@QWidget@@QEAAX_N@Z at PE IAT RVA '+hex(hidden_iat[0])},'original_routes_elf_referenced':evidence_menu['menu_routes'],'current_board_capture_actions':menu_actions,'scope':'Both constructor name arrays matched. Original Linux insertion loop and both editions’ normal 0..18 selection callbacks ran. PE final QComboBox insertion and full per-index Write equivalence were not replayed.'},
      'voltage_ratio_vf':{'screenshot':'docs/references/platforms/z790-voltage-domains.jpeg','screenshot_domains':['0 IA Core','1 GT','2 Ring','3 GT Media','4 System Agent','5 L2 Atom'],'screenshot_controls':'docs/references/platforms/z790-controls.jpeg','visible_layout':'Three voltage radio modes, eight ratio/active count columns per P/Atom group, 24 specific-core rows (Core0..Core23), favored asterisks on Core4/Core5 in the displayed capture. These indices do not establish OS CPU numbering.','current_voltage':'IntelOcPanel exposes B7 core/cache, explicit offset/target/mode/maximum ratio. Six screenshot domain names do not establish six implemented transfers.','current_vf':'IntelVfPanel and intel-vf-read/set expose core/cache candidate points 1..15 and single-point offset. The VF Curve plotting/trace window, per-core matrix and original VF Points displays are distinct.','current_ratio':'IntelTurboPanel exposes primary/secondary grouped limits and thresholds. IntelUncorePanel edits minimum/maximum; R6 original ratio captures cover selector 5/6.','vf_enum_path_elf':{'main_menu':'0x8ea930','core_show_me':'0xa023f0; calls 0x393be0 at 0xa0243b','ring_show_me':'0xa03b80; calls 0x393ee0 at 0xa03fce','elf_report_calls':'intel_report::refresh2 calls 0x381e80 at 0x263ff7 and 0x265598, refresh at 0x328e15 and 0x32a126'},'risk_scope':'Profile import, XOC, aggregate writes and per-core write effects are inventory-only. No original write slot was run by this inventory.'},
      'timings_adl_elf':{'function':'intel_memtime::timings_adl','page_groups_in_original_order':pages[0]['groups'],'published_pages':[{k:v for k,v in p.items() if k!='groups'} for p in pages],'previous_explicit_original_row_groups':{'R4':pages[0]['groups'][3],'R5':pages[0]['groups'][4][:5],'R6':pages[0]['groups'][4][5:11]},'base_other_mmio_path':'intelMemoryFields(6) contains '+str(len(generic))+' named B7 register-table records with Intel-documented provenance. Its model and publication differ from timings_adl. E440 tXSDLL already exists in that register decoder; R6 original refresh capture keeps only the pending following_read for it.','R7_target':'E440/E444 fields following tREFIx9, distinct from the mailbox and the B7 documented snapshot. The supplementary summary was supplied empty in these two runs.'},
      'timings_adl3_elf':{'function':'intel_adl_memtime::timings_adl3','channel_mapping':'slot order MC0 CH0, MC0 CH1, MC1 CH0, MC1 CH1 maps to targets 1,3,2,4. Targets 1..4 were replayed separately.','rows_target_1':selected,'target_specific_rtl':[{'target':r['target'],'rows':[{'field':f['field'],'index':f['index'],'low':f['low'],'high':f['high']} for f in r['fields'][36:]]} for r in fresh['mailbox']],'omitted_stored_label_ordinals':[33,34,35],'omitted_labels':mb_names[33:36],'base_explicit_formats':'Base ADL Times capture renders CMD Rate/tRPab_ext/tPPD, a separate four-row TCL/tRCD/tRP/tRAS prefix and the paired trefsbrd/tREFi sources. The 44 descriptor count and 41 member-name count appear as layout metadata. Their downstream selector behavior remains distinct.','published_boundary':'44 formatter insertions and 41 names are checked. The parent widget setText for this separate formatter was not executed in the four inventory calls.'},
      'selected_r7':json.loads((HERE/'selection.json').read_bytes()),'limits':['PE writes, memory formatter row parity, V/F enumeration semantics and all edition-specific private backends remain independently unverified here. PE ADL Times refresh 0x50cf70 and index-change 0x50be00 are signed by the original native Qt method table.','Only one fixed Linux executable, one fixed Windows executable, base source and existing Linux UI screenshots were examined. Board BIOS/firmware electrical behavior, physical P/E mapping, live transports and real-board acceptance remain open.','No conclusion of absence is based solely on a missing original symbol or string. A pending mapping can share a related field in the generic B7 UI.']}

if __name__=='__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--check',action='store_true');args=parser.parse_args()
    doc=build();data=(json.dumps(doc,indent=2,ensure_ascii=False)+'\n').encode()
    if args.check:
        assert OUT.read_bytes()==data
    else:OUT.write_bytes(data)
    print(json.dumps(doc['counts'],sort_keys=True));print(sha(data))
