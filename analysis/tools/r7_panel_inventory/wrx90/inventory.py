"""Regenerate the R7 WRX90E original-window inventory from the fixed inputs."""
import argparse
from collections import Counter
import json
from pathlib import Path
import runpy
import struct
import subprocess

from forms import recover
from metadata import methods
from original import ROOT, SCRATCH, Image, LINUX_MEMBER, LINUX_SHA, PE_SHA, digest


BASE = "ef0846966ca380b03d87546c1da618b506dde429"
REPORT = ROOT / "docs/validation/r7-wrx90-inventory.json"
CAP = ROOT.parent / "BIOS-Parametrorum-Praedefinitorum/bios_raw/asus-pro-ws-wrx90e-sage-se/Pro-WS-WRX90E-SAGE-SE-ASUS-1405.CAP"
DMI = "Pro WS WRX90E-SAGE SE"


def base(path):
    return subprocess.check_output(["git","show",BASE+":"+path],cwd=ROOT)


def block(im, rva, n, note):
    return dict(rva=hex(rva),length=n,bytes=im.get(rva,n).hex(),observes=note)


def geometry(im):
    # Linux Qt QRect stores x1,y1,x2,y2; this generated form constructs each rectangle inline.
    code=im.instructions(0x697be0)
    rects={}
    for index,ins in enumerate(code):
        if ins.mnemonic=="call" and ins.op_str=="0xd396b0":
            prev=code[index-10:index]
            ref=next(t for t in prev if t.op_str.startswith("rdi, qword ptr [r12"))
            corners=[v.operands[1].imm for v in prev if v.mnemonic=="movabs"]
            assert len(corners)==2
            x,y = corners[0]&0xffffffff,corners[0]>>32
            x2,y2 = corners[1]&0xffffffff,corners[1]>>32
            rects[ref.operands[1].mem.disp]=dict(x=x,y=y,width=x2+1-x,height=y2+1-y,elf_set_geometry=hex(ins.address))
    assert len(rects)==8
    return rects


def coverage_groups():
    captions=["label","label_2","label_3","label_4","label_5","label_6","label_24","label_36",
              "label_41","label_43","label_46","label_49"]
    values=["label_8","label_9","label_10","label_11","label_12","label_14","label_25","label_35",
            "label_40","label_42","label_47","label_48"]
    edits=["lineEdit","lineEdit_2","lineEdit_3","lineEdit_4","lineEdit_5","lineEdit_7","lineEdit_12","lineEdit_17",
           "lineEdit_20","lineEdit_21","lineEdit_22","lineEdit_23"]
    groups={
        "tr5_mb2":{
            "first_apply":captions+values+edits+["pushButton","checkBox","label_15"],
            "load_line":["lineEdit_8","lineEdit_13","label_16","label_28","label_20","label_27","pushButton_2"],
            "clock":["d1_5","d1_6","label_44","label_45","pushButton_7"],
            "window_layout":["tr5_mb2","line","layoutWidget","verticalLayout"]+
                [q+str(i) for q in ("layoutWidget_","verticalLayout_") for i in range(2,7)]},
        "rw_ecram":{
            "viewer_lifecycle":["rw_ecram"],"bank_and_grid":["lineEdit_3","label_3","textBrowser"],
            "write_ui_only":["label","lineEdit","label_2","lineEdit_2","pushButton_2"]}}
    return groups,captions,values,edits


def firmware():
    exe=runpy.run_path(str(ROOT/"analysis/tools/replay-r6-wrx90-a.py"))
    mb,mec,descriptor,table=exe["R4"]["firmware"](CAP)
    assert digest(mb)==exe["R4"]["MBEC_SHA"]
    prev=json.loads(base("docs/validation/r6-wrx90-a-rea.json"))
    fwrows=prev["source"]["instruction_anchors"]
    for item in fwrows:
        ofs=int(item["rva"],16)
        val=bytes.fromhex(item["bytes"])
        assert mb[ofs:ofs+len(val)]==val
    normal=exe["startup"](mb,0,0,0,0,0,0)
    assert normal["after"]["counter"]==0xf63b and normal["active_after"]==336
    gpio=exe["gpio"](mb,[0xd3,0x79,0x26,0x31,0x43,0x55,0x67,0x79],False)
    event=exe["scheduled"](mb,0x80,0x10,0,335)
    assert event["after"]["queued"]==335
    return dict(
        capsule=dict(path="../BIOS-Parametrorum-Praedefinitorum/bios_raw/asus-pro-ws-wrx90e-sage-se/"+CAP.name,
            sha256=digest(CAP.read_bytes()),bytes=CAP.stat().st_size,descriptor_offset=hex(descriptor),fd_record=hex(table)),
        mbec=dict(id=mb[0xe5cc:0xe5cc+22].decode("ascii"),sha256=digest(mb),length=len(mb),
            first_64k_sha256=digest(mb[:65536]),outer_ffs_in_capsule="0x10ea0a0",inner_ffs_in_decompressed_outer="0x131f688",
            common_code="Outside the switchable 0x4000..0x7fff CODE range, the common view uses matching MBEC file offsets.",
            bank7="0x4000..0x7fff CODE maps to MBEC file 0x1c000..0x1ffff with bank 7 selected.",bank7_sha256=digest(mb[0x1c000:0x20000])),
        separate_firmware=dict(id="PHCM_1701_STORM_PEAK",architecture="ARM Thumb",capsule_offset="0x1000",
            sha256=digest(mec),length=len(mec),role="Distinct capsule region. The recovered host slot-5 path uses MBEC."),
        views=[
            dict(surface="Host TMC",entry="tr5_mb2 Apply lineEdit_17 and refresh label_35",
                 observed="Decimal edit / 6.25 truncates to raw count. Board refresh displays 2400. Independent EC view can read request bytes.",
                 locations=["ELF RVA 0x9ceb5c","ELF RVA 0x9cdd7f","EC bank 3 offsets 0x6e,0x6f"]),
            dict(surface="MBEC request / bounds / service",entry="bank 3 low-byte handler, CODE 0xa722 and 0x2033",
                 observed="XDATA big-endian request 0xf76e, bounds 0xf7ae/0xf78e, queued target 0xfded, active 0x1052, mask 0xfdf3 and flags 0xf4d0. Service moves up to eight raw counts per invocation."),
            dict(surface="Bank 7 indexed and scheduled requests",entry="0x5c20 in bank 7; normal scheduled state CODE 0x84be/0x8603",
                 observed="Index 0x24 and F8A5.4/F8EE feed the slot-5 setter. Staged page-2 readback is distinct from page-3 request and active word."),
            dict(surface="Timer0 / pin selector",entry="CODE 0xd154, 0xe034; GPIO table 0xe16b; XDATA planes ending in 0x04",
                 observed="16-bit reload 0xf63b gives 2501 counter increments to overflow. Selector 0x25 is bit 5 of byte 4 in the fallback GPIO view. The runtime GPIO table is an independent view."),
            dict(surface="Bounded explicit helpers",entry="CODE 0xb3fe,0xb7a0,0xd01d",
                 observed="Callable adjust bodies and Timer0 borrow are distinct from demonstrated normal service callers. Data-sheet clock and PCB output identification are unresolved.")],
        checked_archived_r6_instruction_or_data_windows=len(fwrows),
        fresh_original_scenarios=3,scenarios=dict(startup=normal,gpio=gpio,scheduled=event),
        measurement_scope="Instruction-level observations with memory-backed XDATA/SFR and unrelated callbacks stubbed by the R6 harness. No elapsed times, clocks in Hz, pin numbers on the package, rail units, PWM or DAC calibration were measured.")


def route_cases(elf,pe):
    old=runpy.run_path(str(ROOT/"analysis/tools/check-r5-tr5-board-boundaries.py"))
    menu=old["MENU"]
    fixture=menu["load_fixture"]()
    for row in fixture["functions"]:
        assert elf.get(row["address"],row["size"])==bytes.fromhex(row["code_hex"])
    class View:
        def read(self, va, n):
            return pe.get(va-pe.base,n)
    rows=[]
    for dmi,vendor,bdf,shimada,peflag in (
        (DMI,0x1022,-1,False,0),("Pro WS TRX50-SAGE WIFI",0x1002,-1,False,0),
        ("Pro WS wrx90e-sage se",0x1022,0,False,0),(DMI,0x8086,-1,False,0),
        ("TRX50 / WRX90E",0x1022,-1,False,0)):
        machine=menu["MenuMachine"](fixture,dict(board=dmi,vendor=vendor,tr5_bdf=bdf,shimada=shimada))
        assert machine.run(menu["AMD"])["outcome"]=="returned"
        w=old["windows_menu"](View(),dmi,vendor,0x14a4 if bdf==0 else 0x4321,peflag)
        rows.append(dict(dmi=dmi,pci_vendor=hex(vendor),simulated_tr5_bdf=bdf,shimada=shimada,pe_flag=peflag,
                         elf_constructors=[x["panel"] for x in machine.panels],pe_first_result=w["panel"],
                         pe_constructor_calls=w["constructor_calls"]))
    assert rows[0]["elf_constructors"]==["tr5_mb2"] and rows[0]["pe_first_result"]=="tr5_mb2"
    assert rows[2]["elf_constructors"][0]=="tr5_mb" and rows[2]["pe_first_result"]=="tr5_mb"
    return rows


def baseline_files():
    files={
       "gui/core/board_panel.cpp":["findPanelAction","decodeTr5FchClockRefresh","decodeWrx90TmcPeripherals1405"],
       "gui/core/board_tr5.cpp":["matchTr5Board","full-refresh","vcore0-refresh","enable-refresh"],
       "gui/core/tr5_first_apply.cpp":["tr5FirstControls","Tr5FirstApplyBus::readTmcGrid","tmc_grid_bytes"],
       "gui/core/tr5_full_refresh.cpp":["appendTr5FullRefresh","readTr5RefreshEnable"],
       "gui/core/tr5_loadline.cpp":["decodeTr5LoadlineAction","loadline-refresh"],
       "gui/core/r6_trx50_a.cpp":["paged-loadline-apply","lineEdit_13"],
       "gui/core/r4_wrx90_a.cpp":["tmc_firmware_1405","slot5_service_calls"],
       "gui/core/r4_wrx90_b.cpp":["decodeTr5ConstructorProbes","clocks-init-refresh"],
       "gui/core/r5_wrx90_b.cpp":["decodeR5Wrx90B","d1_5"],
       "gui/core/r6_wrx90_a.cpp":["tmc_peripherals_1405","timer_borrow","scheduled_index24"],
       "gui/core/r6_wrx90_b.cpp":["refresh_tail_reached","refresh_clock_gate_after"],
       "gui/platformpanels.cpp":["boardPanelOpen","boardPanelFields","boardReadTmcGrid"],
       "cli/commands.cpp":["board-panel-decode","--read-tmc-grid","--panel-edit"] }
    records={}
    for path,tokens in files.items():
        data=base(path)
        lines=data.decode("utf-8").splitlines()
        records[path]=dict(sha256=digest(data),lines={token:next(i for i,line in enumerate(lines,1) if token in line) for token in tokens})
    return records


def report():
    elf,pe=Image(),Image(True)
    groups,captions,values,edits=coverage_groups()
    rects=geometry(elf)
    panels={}
    counts=Counter()
    for name in ("tr5_mb2","rw_ecram"):
        linux,lstats=recover(elf,name)
        windows,wstats=recover(pe,name)
        assert linux.keys()==windows.keys()
        assigned={entry:group for group,entries in groups[name].items() for entry in entries}
        assert len(assigned)==sum(map(len,groups[name].values())) and linux.keys()==assigned.keys()
        items=[]
        for key,l in linux.items():
            w=windows[key]
            assert l["qt_type"]==w["qt_type"] and l["ui_offset"]==w["ui_offset"] and l.get("caption")==w.get("caption")
            row=dict(name=key,qt_type=l["qt_type"],ui_offset=(hex(l["ui_offset"]) if l["ui_offset"] is not None else None),
                     group=assigned[key],
                     set_object_name_calls=dict(elf=l["set_name_call"],pe=w["set_name_call"]))
            if "caption" in l:
                row.update(initial_translated_text=l["caption"],set_text_calls=dict(elf=l["set_text_call"],pe=w["set_text_call"]))
            if name=="rw_ecram" and l["ui_offset"] is not None:
                row["elf_geometry"]=rects[l["ui_offset"]]
            items.append(row)
        met={"elf":methods(elf,name),"pe":methods(pe,name)}
        panels[name]=dict(forms={"elf":lstats,"pe":wstats},objects=items,meta_objects=met)
        for stat in (lstats,wstats):
            counts["original_caption_invocations"]+=1
            counts["original_caption_instructions"]+=stat["original_instructions_executed"]
            counts["original_caption_setters"]+=stat["qt_setters"]
            counts["named_object_observations_elf_plus_pe"]+=stat["named_objects"]
        counts["distinct_named_objects_across_two_forms"]+=len(linux)
        for d in met.values():
            counts["original_metacall_invocations"]+=d["original_dispatch_calls"]
            counts["recorded_qt_method_rows_across_four_metatables"]+=len(d["slots"])
            counts["original_metacall_instructions"]+=d["original_dispatch_instructions"]
    assert [(linux[c]["caption"],windows[c]["caption"]) for c in ["label","label_2","label_3"]]==[
        ("Offset Hex","Offset Hex"),("Value Hex","Value Hex"),("Bank Hex","Bank Hex")]
    b={row["name"]:row for row in panels["tr5_mb2"]["objects"]}
    assert all(b[control]["initial_translated_text"]=="TMC" for control in values[-4:])
    for field in list(zip(captions,values,edits)):
        assert all(item in b for item in field)
    routes=route_cases(elf,pe)
    fw=firmware()
    counts["original_menu_invocations"]=len(routes)*2
    counts["original_firmware_scenarios"]=fw["fresh_original_scenarios"]
    refs={
      "elf":[(0x8ee636,7,"WRX90E product literal in AMD motherboard route"),(0x8ee65e,5,"board-menu constructor"),(0x8e6efd,5,"separate viewer constructor"),
        (0x6984ee,7,"window title RW IOPort"),(0x69853e,4,"bank edit lives at UI+0x38"),(0x698551,5,"set bank edit to zero"),
        (0x698595,14,"refreshit/timeout string references"),(0x6985b7,10,"start 2000 ms Qt timer"),
        (0x698c10,5,"empty close handler"),(0x9ce318,12,"board constructor sensor presence"),(0x9cd660,5,"empty board close handler"),
        (0x9cdd7f,5,"board TMC value is fixed 2400")],
      "pe":[(0xbdc515,7,"WRX90E product literal in AMD motherboard route"),(0xbe173a,5,"separate viewer constructor"),
        (0xcb4048,5,"RW ECRAM form setup"),(0xcb4079,7,"window title RW ECRAM"),(0xcb40ca,6,"set bank edit to zero"),
        (0xcb410d,6,"connect timer to refreshit"),(0xcb411e,15,"start 2000 ms Qt timer"),(0xcb4133,6,"QThread::start boundary"),
        (0xd9c20b,5,"ordinary grid display method"),(0x1d1bc0,3,"empty shared close handler"),
        (0xce557e,9,"first clock refresh gate initialized"),(0xce56b2,5,"constructor enters board refresh"),
        (0xce67c6,13,"test the first-refresh gate"),(0xce68ad,12,"R6 clock-prefix stop, start of remaining board refresh"),
        (0xce746d,7,"late clock gate reset")]}
    evidence={system:[block(im,*row) for row in refs[system]] for system,im in (("elf",elf),("pe",pe))}
    counts["functional_anchor_windows"]=sum(map(len,evidence.values()))
    counts["rechecked_prior_mbec_windows"]=fw["checked_archived_r6_instruction_or_data_windows"]
    summary=[
        dict(surface="Motherboard identity and constructor",original="ELF MainWindow::on_actionAM5_MB_2_triggered at 0x8ee5f0 and PE 0xbdc3f0. AMD vendor and case-sensitive WRX90E/TRX50 search. Named boards share tr5_mb2. D2 absence hides CLK0; separate 0x6c probe chooses load-line controller set.",public_actions=["constructor-probes","clocks-init-refresh"],gap="R6 constructor captures can stop during either probe and FD1 step-size initialization. The generic importer exposes a field table and controls rather than the original window geometry."),
        dict(surface="First Apply and rail display",original="ELF slot 1 at 0x9ce3e0; PE slot 1 at 0xce5c90. Twelve edits plus Enable. Voltage versus offset suppression, split writes, pending Enable and final observed checkbox state were covered in earlier rounds.",public_actions=["first-apply","full-refresh","vcore0-refresh","enable-refresh"],field_groups=[dict(caption=c,readback=v,edit=e) for c,v,e in zip(captions,values,edits)],gap="Initial retranslateUi gives all four offset readback labels TMC in both binaries. Normal completed refresh replaces these temporary strings. R6 retains earlier displays only when supplied in the capture."),
        dict(surface="Second Apply",original="ELF 0x9cf6d0 and PE 0xce5750. Original edits lineEdit_8 and lineEdit_13, readback label_20 and label_27. May show Applied! after a refused transaction; readback is a separate observation.",public_actions=["loadline-refresh","loadline-apply","paged-loadline-apply"],gap="Physical load-line effect and time to settle unmeasured."),
        dict(surface="Clock controls",original="Both forms create and label pushButton_7 Apply BCLK. The PE meta table binds it at ID 3. The ELF tr5_mb2 meta table has four records and ID 3 is closeEvent. This does not make a physical Linux button click a call to closeEvent.",public_actions=["clocks-refresh","mb2-apply-bclk","mb2-bclk-refresh"],gap="R6 Windows FCH readback reaches 0xce68ad and checks a separate terminal store at 0xce746d. R6 optionally accepts refresh_tail_reached supplied by a capture. C owns the intervening ordinary board refresh."),
        dict(surface="Independent CPU menu RW ECRAM",original="ELF 0x8e6ee0 and PE 0xbe1720 each allocate a fresh top-level window, then show and set widget attributes 0x4c and 0x37. ELF constructor names it RW IOPort; PE names it RW ECRAM. Both initialize Bank Hex to 0 and connect a 2000 ms timer. Windows also starts a reader thread.",public_actions=["first-apply with ec_tmc and --read-tmc-grid"],gap="R6 only projects bank 3 offsets 0x6e/0x6f from a completed simulated grid. Its importer has no standalone generic bank page, pending-viewer lifecycle, original window or grid font/shape. B owns grid sampling/publication; D owns open/initialization/close. Actual cross-thread publication/teardown timing remains unresolved."),
        dict(surface="Independent viewer Offset Hex, Value Hex and Write",original="The complete setupUi and retranslateUi identify all five labels/edits/button. ELF geometry places lineEdit at x=370 after Offset Hex, lineEdit_2 at x=630 after Value Hex. The opcode dispatcher reaches the write slot entry, where this inventory stops.",public_actions=[],gap="Catalogued UI boundary. The fixed-file read-only viewer requires no write implementation. Real device writes and potentially hazardous inputs are excluded from these observations."),
        dict(surface="Firmware projections",original="MBEC-X690-0139 of ASUS 1405; host page views, banked CODE, independent XDATA and SFR spaces.",public_actions=["first-apply with tmc_firmware_1405 or tmc_peripherals_1405"],gap="The product requires exact model identity and ec_tmc. Normal callers for bounded adjustment/borrow, board-level pin routing, physical units, oscillator, divider and measured time remain open from R6.") ]
    oldpaths=["r3-wrx90-tmc","r3-trx50-full-refresh","tr5-first-apply-fields","tr5-first-enable","r4-wrx90-a-rea","r4-wrx90-b-rea","r5-wrx90-a-rea","r5-wrx90-b-rea","r6-wrx90-a-rea","r6-wrx90-a-sim","r6-wrx90-b-rea","r6-wrx90-b-sim","r6-wrx90-adversarial","r6-boundary-wrx90-trx50"]
    return dict(schema=1,round="R7",wave=1,track="inventory",platform="WRX90E",board_capture_id="wrx90e",board=DMI,baseline_commit=BASE,
      original_sources=dict(elf=dict(path="dist/octool-linux.zip",member=LINUX_MEMBER,member_bytes=len(elf.data),sha256=LINUX_SHA,address_basis="zero-based Linux ELF VA"),
         pe=dict(path="../octool-windows/Tool.exe",bytes=len(pe.data),sha256=PE_SHA,image_base=hex(pe.base),address_basis="PE RVA")),
      evidence_method=["Read every QObject::setObjectName call from four original setupUi bodies, bind its original literal, Qt constructor type and member store. All child offsets form contiguous pointer arrays. Count includes form/layout objects.",
        "Run four original form translation paths under Unicorn. Mock only Qt translation (unchanged source text), text/title setters and PE QString destruction. ELF and PE agree on every name, member offset, class and translated text. No source strings are inferred from global name-search misses.",
        "Parse each local Qt 5 meta record and replay the native dispatcher to its original target, never executing a slot body during this check. Each dispatcher also sees two guard cases. Synthetic QWidget vptrs reference the bytes of the original vtable close slot.",
        "Re-run five original route cases in each binary with mocked PCI/DMI and allocation/constructor boundaries. Re-extract both firmwares from the pinned capsule, check archived MBEC windows and execute three bounded R6 firmware scenarios under memory/simulated callbacks. No original native executable or privileged backend is opened."],
      counts=dict(sorted(counts.items())),panels=panels,ordinary_functional_anchor_windows=evidence,
      route_observations=routes,public_entry_points=dict(gui="Memory / Motherboard > Original board panel > Open board capture…",
         cli="board-panel-decode --file PATH",core="octool::core::decodeBoardPanelCapture",first_apply_cli="--field CONTROL=TEXT, --enable, --read-tmc-grid",clock_cli="--panel-edit CONTROL=VALUE",loadline_cli="--vcore0/--vcore1",code_at_baseline=baseline_files()),
      coverage=summary,firmware=fw,
      historical_reports_sha256={f"docs/validation/{p}.json":digest(base(f"docs/validation/{p}.json")) for p in oldpaths},
      track_selection=json.loads((SCRATCH/"selection.json").read_bytes())["tracks"],
      risk_tiers={"low":"Shape/identity, timer intent, delayed publication and formatting from offline fixtures.",
                  "bounded_mock":"Original Qt/MCU instruction replay with stubbed services, bounded read-only pages and injected ordinary device replies.",
                  "unverified_physical":"Hardware identity beyond the fixed captures, actual site wiring, timer frequency and electrical outcomes.",
                  "excluded":"Arbitrary privileged I/O, live hardware, generic EC writes, hazardous trigger reproduction."},
      limits=["Static coverage is bounded by two named forms, their Qt records and the observed menu/constructor/close paths. Other dynamically created widgets outside these forms are unresolved.",
              "Qt calls, hardware and timing are mock boundaries. Reading per-widget source records and receiving a default text does not establish appearance under every translation, style, theme or event order.",
              "The B/C/D gaps and archived product source describe the prior ef08469 baseline. This Wave 1 inventory reports no new product implementation, GUI scenarios or public CLI executions."])


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check",action="store_true")
    args=parser.parse_args()
    data=report()
    raw=(json.dumps(data,ensure_ascii=False,indent=2)+"\n").encode()
    if args.check:
        assert REPORT.read_bytes()==raw
    else:
        REPORT.write_bytes(raw)
    print(json.dumps(dict(bytes=len(raw),sha256=digest(raw),counts=data["counts"]),sort_keys=True))
