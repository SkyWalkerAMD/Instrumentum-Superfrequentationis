#!/usr/bin/env python3
"""Replay workstation routes and compare independent controller captures in one decoder process."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct
import subprocess

from capstone import Cs, CS_ARCH_X86, CS_MODE_64


HERE = Path(__file__).resolve().parent
R4 = runpy.run_path(str(HERE / "replay-r4-workstation-boundary.py"))
BE = runpy.run_path(str(HERE / "replay-r5-w790-a.py"))
BC = runpy.run_path(str(HERE / "replay-r5-w790-b.py"))
BOARD = runpy.run_path(str(HERE / "replay-r5-w890-b.py"))
MC = runpy.run_path(str(HERE / "replay-r5-w890-a.py"))
WIN = runpy.run_path(str(HERE / "replay-r5-wrx90-b.py"))
MENU = runpy.run_path(str(HERE / "emulate-legacy-menu-routing.py"))
PE = 0x140000000
PANELS = {
    "board-w790-vcore-fivra-ocp-windows": "w790_mb",
    "board-w790-faon-ehv-combined-apply": "w790_mb",
    "board-w890-ocp-apply": "w890_mb",
    "board-w890-vrm-mc-apply": "w890_vrm_module",
    "board-w890-vrm-vmin-apply": "w890_vrm_module",
}
FILES = tuple(PANELS)
LABELS = ("label_26", "label_27", "label_46", "label_47")
EDITS = ("lineEdit_14", "lineEdit_15", "lineEdit_22", "lineEdit_23")
load = R4["load"]


def equal(actual, expected, label):
    if actual != expected:
        raise AssertionError((label, actual, expected))


def one(fields, name, column=2):
    values = [row[column] for row in fields if row[0] == name]
    if len(values) != 1:
        raise AssertionError((name, fields))
    return values[0]


class PublicProbe(R4["Probe"]):
    def __init__(self, process):
        super().__init__(process)
        self.returned = 0
        self.rejected = 0

    def run(self, group, capture, panel):
        fields = super().run(group, capture, panel)
        if panel is None:
            self.rejected += 1
        else:
            self.returned += 1
        return fields


def windows_routes(image, vendor, flag):
    machine = BE["Replay"]()
    get, put = WIN["get"], WIN["set_reg"]
    slot = image.read(PE + 0xbe5960, 0x214)
    machine.put(PE + 0xbe5960, slot)
    WIN["map_original"](machine, image, PE + 0x4d8d40, 0x22)
    machine.put(PE + 0x45280ac, struct.pack("<I", flag))
    allocations, panels, messages, shown = [], [], [], []
    machine.hook(PE + 0x68d10, lambda uc, *_: put(uc, "rax", vendor))

    def allocate(uc, *_):
        obj = BE["common"]["PANEL"] + 0x1000 * len(allocations)
        allocations.append(obj)
        put(uc, "rax", obj)

    machine.hook(PE + 0xe51c2c, allocate)
    for addr, name in ((0xd5acb0, "w790_mb"), (0xd5f260, "w790_vrm_module"),
                       (0xd65920, "w890_mb"), (0xd6a820, "w890_vrm_module"), (0x7a6330, "GNR Tuners")):
        def ctor(uc, *_args, panel=name):
            equal(get(uc, "rcx"), allocations[-1], "this pointer of PE constructor")
            equal(get(uc, "rdx"), 0, "constructor parent")
            panels.append(panel)
            put(uc, "rax", allocations[-1])
        machine.hook(PE + addr, ctor)
    literal = {0x1027388: "Not Supported!", 0xf9916c: "Error", 0x1038588: "GNR Tuners"}
    for rva, text in literal.items():
        equal(image.read(PE + rva, len(text) + 1), text.encode() + b"\0", "PE window text")

    # Stub the actual indirect Qt boundaries, including the final tail-jump to setAttribute.
    imports, callbacks = {}, []
    for ins in Cs(CS_ARCH_X86, CS_MODE_64).disasm(slot, 0xbe5960):
        if ins.mnemonic not in ("call", "jmp") or not ins.op_str.startswith("qword ptr [rip"):
            continue
        iat = ins.address + ins.size + struct.unpack("<i", ins.bytes[-4:])[0]
        if iat in imports:
            continue
        stub = WIN["imported"](machine, iat, hex(iat), callbacks)
        imports[iat] = stub

        def shim(uc, *_args, index=iat):
            if index == 0xf879e0:
                messages.append(literal[get(uc, "rcx") - PE])
                put(uc, "rax", get(uc, "rcx"))
            elif index == 0xf896b0:
                shown.append(get(uc, "rcx"))
        machine.hook(stub, shim)

    put(machine.cpu, "rcx", BE["common"]["PANEL"])
    machine.run(PE + 0xbe5960)
    equal(shown, allocations, "Qt::show order")
    return panels, messages


def menu_matrix(elf, pe, native):
    data = MENU["load_fixture"]()
    for f in data["functions"]:
        equal(elf.read(f["address"], f["size"]), bytes.fromhex(f["code_hex"]), f["symbol"])
    samples = []
    for vendor, flag, dmi in itertools.product((0x8086, 0x1002, 0x1022, 0x1af4, 0xffff),
                                               (False, True), ("W790 / W890", "WRX90E", "")):
        run = MENU["MenuMachine"](data, dict(vendor=vendor, gnr=flag, board=dmi))
        original = run.run(MENU["W790"])
        equal(original["outcome"], "returned", "ELF menu")
        equal(original["searches"], [], "ELF workstation DMI inspections")
        linux = [window["panel"] for window in run.panels]
        windows, messages = windows_routes(pe, vendor, int(flag))
        allowed = vendor not in (0x1002, 0x1022)
        board = "w890" if flag else "w790"
        supported = [board + "_mb", board + "_vrm_module"] if allowed else []
        equal(linux, supported, (vendor, flag))
        equal(windows, supported + (["GNR Tuners"] if flag and allowed else []), "PE GNR window")
        equal(messages, [] if allowed else ["Not Supported!", "Error"], "PE message")
        for file, panel in PANELS.items():
            cap = dict(load(file), pci_vendor=vendor, gnr_sp=flag, dmi_product=dmi)
            native.run("menu", cap, panel if panel in supported else None)
        samples.append(dict(vendor=hex(vendor), gnr_sp=flag, dmi=dmi, elf=linux, windows=windows))
    return samples


def ocp_matrix(elf, pe, read, qt, native):
    code = BOARD["fixture"](read, BOARD["SPANS"])
    rows = []
    routes = {status: BOARD["panel_addresses"](read, status) for status in (0x80, 0x81)}
    for source, text, mask, status in itertools.product(
            ("linux", "windows"), ("0", "3072", "0xf123", "61731", "65535", "65536"), (0, 5, 10, 15), routes):
        board, standalone, _images = routes[status]
        equal(standalone, [0xa0, 0xa4, 0xa8, 0xac], "independent window addresses")
        reject = [i for i in range(4) if mask & (1 << i)]
        allowed = [i not in reject for i in range(4)]
        edits = {offset: text for offset in (*BE["BE_EDITS"], *BE["BC_EDITS"])}
        dev = BE["Devices"]((), reject)
        values = (BE["windows_panel"](pe, qt, edits, dev, True) if source == "windows"
                  else BE["ElfPanel"](elf, qt, edits, dev).results(True))
        equal([e[1] for e in dev.events if e[0] == "write"], [0xbe, 0xbe, 0xbc, 0xbc], "W790 write destinations")
        cap = load(FILES[0])
        cap["inputs"] = dict(source_build=source + "-1506", edits=dict.fromkeys(EDITS[:2], text),
                             device=dict(address=0xbe, command=0x46, page_words=list(BE["INITIAL"][0xbe]),
                                         write_word_accepts=allowed[:2]))
        actual_be = native.run("same_OC_inputs", cap, "w790_mb")
        cap = load(FILES[1])
        cap["inputs"]["edits"] = dict(lineEdit_20="", lineEdit_21="", **dict.fromkeys(EDITS[2:], text))
        cap["inputs"]["device"].update(ocp_words=list(BE["INITIAL"][0xbc]), select_accepts=[True]*10,
                                       write_accepts=[True]*3 + allowed[2:])
        actual_bc = native.run("same_OC_inputs", cap, "w790_mb")
        equal([int(one(actual_be if i < 2 else actual_bc, name)) for i, name in enumerate(LABELS)],
              values, "W790 original / two capture projections")
        words = (*BE["INITIAL"][0xbe], *BE["INITIAL"][0xbc])
        target = BOARD["Board"](code, read, qt, board, words, edits=[text]*4, reject_write=reject)
        target.run("w890_mb::on_pushButton_2_clicked")
        w890 = load(FILES[2])
        inputs = w890["inputs"]
        inputs.update(b4_probe_status=status, edits=dict.fromkeys(EDITS, text), write_accepted=allowed)
        for entry, address, pair in zip(inputs["devices"], board[:3],
                                        ((words[0], 0), (words[2], words[1]), (words[3], 0))):
            entry.update(address=address, words=pair)
        actual = native.run("same_OC_inputs", w890, "w890_mb")
        labels = [int(target.labels[name]) for name in LABELS]
        equal([int(one(actual, name)) for name in LABELS], labels, "W890 original labels")
        equal([e[1] for e in target.events if e[0]=="write-word"], [board[0],board[1],board[1],board[2]],
              "W890 write destinations")
        rows.append(dict(input=text, refused_mask=mask, probe_status=hex(status), w790_source=source,
                         w790_labels=values, w890_labels=labels, w890_board_addresses=board,
                         independent_dialog_addresses=standalone))
    return rows


def rejection_sequences(elf, read, qt, native):
    rows = []
    for status, row, reg in itertools.product((0x80, 0x81), (0, 1, 2, 3), (4, 5)):
        addresses, _, _ = BOARD["panel_addresses"](read, status)
        code = BOARD["fixture"](read, BOARD["SPANS"])
        target = BOARD["Board"](code, read, qt, addresses, [0xf123, 0xf234, 0xf345, 0xf456], missing=(row, reg))
        target.run("w890_mb::refresh")
        cap = load("board-w890-ocp-short")
        cap["inputs"].update(b4_probe_status=status, read_cut=dict(row=row, register=reg))
        for dev, addr in zip(cap["inputs"]["devices"], addresses):
            dev["address"] = addr
        current = native.run("short_followed_by_other_board", cap, "w890_mb")
        equal([one(current, name) for name in LABELS], [target.labels[name] for name in LABELS], "OCP abort")
        equal(target.gate, 0, "EC restore skipped")
        after = native.run("short_followed_by_other_board", load(FILES[0]), "w790_mb")
        equal(one(after, "label_26"), "2868", "PE bank switch after a W890 aborted read")
        rows.append(dict(board="w890", probe_status=status, row=row, missing_register=reg, ec_gate=target.gate,
                         read_addresses=[t["address"] for t in target.accesses]))
    for length in (0, 3, 10, 13):
        case = BC["Case"](initial_page=1, rejected_selects=1, f2_lengths=(20, length))
        m = BC["CombinedPanel"](elf, qt, BC["ocp"]["INITIAL"])
        stream, page, _words, _ocps, _blocks, labels = m.execute(case)
        cap = load("board-w790-faon-ehv-combined-short-f2")
        cap["inputs"]["device"]["f2_by_page"][1] = list(BC["blocks"](case)[1])
        current = native.run("short_followed_by_other_board", cap, "w790_mb")
        equal(one(current, "f2_range_error"), "Index " + str(max(10, length)), "F2 range")
        equal([int(one(current, name)) for name in ("label_44","label_45","label_46","label_47")], labels,
              "old W790 labels")
        equal(any(r[0] == "pushButton_2" for r in current), False, "no W790 modal")
        other = native.run("short_followed_by_other_board", load(FILES[2]), "w890_mb")
        equal(one(other, "QMessageBox"), "Applied!", "W890 independent modal")
        rows.append(dict(board="w790", retained_page=page, f2_length=length, trace_events=len(stream),
                         original_labels=labels))
    return rows


def separate_dialogs(elf_path, read, qt, native):
    """The MC and VMin dialogs both write 0x80 but read different derived controllers."""
    routes = {s: BOARD["panel_addresses"](read, s) for s in (0x80, 0x81)}
    spans = {n: (a, end-a) for n, (a, end, *_) in BOARD["VMIN"].items()}
    for name, start, size in (("wr_vmin", 0x3adc90, 0x8d), ("wr_vmin2", 0x3addb0, 0x90),
                              ("stopec", 0x3acd20, 69), ("startec", 0x3acd70, 72)):
        spans[name] = (start, size)
    vmin_code = BOARD["fixture"](read, spans)
    mc, driver = MC["mc"], MC["w890"]
    constructor = mc.Init(driver.instruction_fixture(read, mc.BIND), read,
                          {(0x80,0):0xf8, (0x6c,0):0x98, (0x6c,1):0x99})
    equal(constructor.run("bind_target")["outcome"], "mc-target-bound", "MC binding")
    obj = constructor.u64(constructor.u64(constructor.output + 0x48) + 8)
    controller = bytes(constructor.uc.mem_read(obj, 0x258))
    equal((controller[8], controller[0x20a]), (0x80, 0xac), "original MC base and derived controller")
    code = driver.instruction_fixture(read, MC["SPANS"])
    fmt, numbers = driver.qt_module.QtGeneralNumber(elf_path), MC["Numbers"](elf_path)
    rows = []
    for status, name, cut in itertools.product(routes, BOARD["VMIN"], (False, True)):
        _, endpoints, images = routes[status]
        _, _, _, index, page = BOARD["VMIN"][name]
        text = "1250" if cut else "1000"
        original = BOARD["Vmin"](vmin_code, read, qt, endpoints, images[index-1], name, text, cut, False)
        equal(original.run(name)["outcome"], "next-dialog-control", "independent window")
        write, = [e for e in original.events if e[0] == "write-word"]
        cap = load(FILES[4])
        edit = {"pushButton_4":"lineEdit_10","pushButton_3":"lineEdit_7","pushButton_2":"lineEdit_4"}[name]
        inputs = cap["inputs"]
        inputs.update(button=name, edits={edit:text}, base_selected_page=1-page, b4_probe_status=status,
                      select_accepted=not cut)
        refresh_file = "board-w890-ehv-ec-refresh" if endpoints[index] == 0xa8 else "board-w890-vrm-dual-ec-refresh"
        trace = load(refresh_file)["inputs"]["ec_trace"]
        inputs["independent_refresh"] = {"ec_trace": trace}
        if cut:
            first = next(i for i, op in enumerate(trace["transactions"]) if op["op"] == "read-block")
            trace["transactions"] = trace["transactions"][:first+1]
            trace["transactions"][-1]["bytes"] = trace["transactions"][-1]["bytes"][:3]
        fields = native.run("two_independent_dialogs", cap, "w890_vrm_module")
        equal((int(one(fields, "vmin_word", 1)), one(fields, "refresh_address")),
              (write[4], hex(endpoints[index])), "VMin original write and independent read target")
        equal(int(one(fields, "base_word_" + str(write[3]))), write[4], "effective VMin page")
        equal(one(fields, "vrm_refresh"), "short-block-before-index-3" if cut else "returned", "independent read status")

        row = page
        edits = (text, "", "")
        combos = ((0, 1, 3, 12), (1, 0, 7, 2))
        refresh = load("board-w890-vrm-mc-ec-refresh")["inputs"]
        trace = refresh["ec_trace"]
        if cut:
            last = next(i for i, op in enumerate(trace["transactions"]) if op["op"] == "read-block")
            trace["transactions"] = trace["transactions"][:last+1]
            trace["transactions"][-1]["bytes"] = trace["transactions"][-1]["bytes"][:3]
        original_mc = MC["Button"](code, read, fmt, numbers, controller, row, edits, combos, trace, ())
        outcome = original_mc.run("button"+str(row), instruction_limit=100000)["outcome"]
        equal(outcome, "vector-range-error" if cut else "mc-refreshed", "MC read outcome")
        mc_word, = [e for e in original_mc.requests if e[0]=="word"]
        equal((write[1], write[2], write[4]), (mc_word[1], mc_word[2], mc_word[3]), "same base address and word")
        mcap = load(FILES[3])
        mcap["inputs"].update(row=row, edits={"lineEdit_"+str(13+3*row+i):v for i,v in enumerate(edits)},
                              combos={"comboBox_"+str(17+4*row+i):v for i,v in enumerate(combos[row])},
                              refresh_0xac=refresh)
        mf = native.run("two_independent_dialogs", mcap, "w890_vrm_module")
        equal((one(mf,"mc_write_address"),one(mf,"mc_refresh_address")),("0x80","0xac"),"MC addresses")
        equal(int(one(mf,"mc_write_vmin",1)), mc_word[3], "MC VMin payload")
        equal(one(mf,"mc_refresh_state",1),"short-block" if cut else "complete","MC after VMin")
        equal(one(mf,"mc_refresh_gate",1),"0" if cut else "2","final MC gate")
        equal(any(f[0]=="label_26" for f in mf), False, "motherboard QLabel leaked into MC result")
        rows.append(dict(b4_status=hex(status), button=name, row=row, cut=cut, original_word=mc_word[3],
                         independent_write_page=write[3], mc_write_page=original_mc.write_device_page,
                         independent_refresh_address=hex(endpoints[index]), mc_refresh_address=hex(controller[0x20a]),
                         mc_qt_row_writes=len(original_mc.mc_writes), mc_outcome=outcome))
    return rows


def type_names(pe):
    """Check each constructor's primary vtable, MSVC COL and original decorated type name."""
    types = {}
    for addr, expected in ((0xd5acd7, "w790_mb"), (0xd5f291, "w790_vrm_module"),
                           (0xd65947, "w890_mb"), (0xd6a851, "w890_vrm_module"), (0x7a634c, "gnr_tuners")):
        ins = pe.read(PE+addr, 7)
        equal(ins[:3], bytes.fromhex("488d05"), "primary vtable LEA")
        vtable = addr + 7 + struct.unpack("<i", ins[3:])[0]
        locator, = struct.unpack("<Q", pe.read(PE+vtable-8, 8))
        rtti, = struct.unpack("<I", pe.read(locator+12, 4))
        name = pe.read(PE+rtti+16, len(expected)+7).split(b"\0",1)[0]
        equal(name.decode(), ".?AV"+expected+"@@", "original C++ type")
        types[expected] = dict(ctor_vtable_lea_rva=hex(addr), vtable_rva=hex(vtable),
                               type_descriptor_rva=hex(rtti), name=name.decode())
    return types


def swap_payloads(native):
    for name, panel in PANELS.items():
        cap = load(name)
        for other in FILES:
            if other == name:
                continue
            alt = load(other)
            native.run("swapped_transport", dict(cap, inputs=alt["inputs"]), None)
            if cap["board"] != alt["board"]:
                native.run("swapped_platform", dict(cap, board=alt["board"], gnr_sp=alt["gnr_sp"]), None)
        native.run("fresh_valid_after_rejections", cap, panel)
    for wrong in (0xbc, 0xbe, 0x80, 0xac, 0xb0, 0xb4, 0xa8):
        cap = load(FILES[4])
        for op in cap["inputs"]["independent_refresh"]["ec_trace"]["transactions"]:
            if "address" in op:
                op["address"] = wrong
        native.run("foreign_VMin_refresh_address", cap, None)
        actual = native.run("fresh_valid_after_rejections", load(FILES[4]), "w890_vrm_module")
        equal((one(actual, "base_word_1"), one(actual, "refresh_address")), ("256", "0xa4"), "independent dialog")
        mc = native.run("fresh_valid_after_rejections", load(FILES[3]), "w890_vrm_module")
        equal((one(mc, "mc_write_address"), one(mc, "mc_refresh_address")), ("0x80", "0xac"), "MC dialog")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--windows", required=True, type=Path)
    parser.add_argument("--probe", required=True, type=Path, help="linked r4-workstation-boundary-probe.cpp")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    elf = BE["Image"](args.elf, BE["common"]["ELF_SHA"])
    pe = BE["Image"](args.windows, BE["common"]["PE_SHA"])
    qt = BE["OriginalQt"](args.elf)
    read = BOARD["w890"].elf_reader(args.elf)
    with subprocess.Popen([str(args.probe.resolve())], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          encoding="utf-8") as process:
        native = PublicProbe(process)
        try:
            menus = menu_matrix(elf, pe, native)
            same = ocp_matrix(elf, pe, read, qt, native)
            short = rejection_sequences(elf, read, qt, native)
            dialogs = separate_dialogs(args.elf, read, qt, native)
            swap_payloads(native)
        finally:
            process.stdin.close()
        equal(process.wait(), 0, "C++ probe exit")
    origins = {}
    for name, image, base, spans in (
        ("elf", elf, 0, {"menu":(0x8f0120,671), "w790_apply":(0xa2da80,0x81a), "w890_apply":(0xa3f9d0,2042),
                         "w890_board_constructor":(0xa3ea90,0x26d)}),
        ("windows", pe, PE, {"menu":(0xbe5960,0x214), "vendor_check":(0x4d8d40,0x22),
                             "GNR_Tuners_constructor":(0x7a6330,0xc3), "GNR_Tuners_title":(0x1038588,11),
                             "w790_apply":(0xd5aed0,0x41f)})):
        origins[name] = {k: dict(rva=hex(va), size=n, bytes_at_start=image.read(base+va,min(n,12)).hex(),
                                 sha256=hashlib.sha256(image.read(base+va,n)).hexdigest())
                         for k,(va,n) in spans.items()}
    constructor_pairs = (len({x["probe_status"] for x in same}) + sum(x["board"]=="w890" for x in short)
                         + len({x["b4_status"] for x in dialogs}))
    counts = dict(original_menu_elf=len(menus), original_menu_windows=len(menus),
                  original_paired_ocp_panels=2*len(same), original_cut_panel_slots=len(short),
                  original_board_and_independent_dialog_constructors=2*constructor_pairs,
                  original_mc_constructor=1, original_mc_and_vmin_slots=2*len(dialogs))
    counts["original_total"] = sum(counts.values())
    counts.update(native_public_by_group=native.counts, native_public_usable=native.returned,
                  native_public_rejected=native.rejected, native_public_total=sum(native.counts.values()))
    report = dict(schema=1, scope="Original 1.5.06 application instructions, memory-backed PCI/EC, synthetic Qt objects. Each native capture uses decodeBoardPanelCapture in one persistent process.",
                  source_elf_sha256=BE["common"]["ELF_SHA"], source_pe_sha256=BE["common"]["PE_SHA"],
                  source_windows=origins, counts=counts, hardware_accessed=False, menu=menus, pe_rtti=type_names(pe),
                  independent_dialogs=dialogs,
                  same_edits=same, aborted_and_following_window=short,
                  shared_controls=list(zip(EDITS,LABELS)), legacy_quirk=[
                      "w890_vrm1929_ocp2_retains_high_nibble","w790_faon_f2_and_word_can_land_on_different_pages",
                      "w890_mc_apply_writes_base_0x80_refreshes_0xac","w890_dialog_vmin_uses_base_address_80"],
                  limits="PE workstation menu checks include the third GNR Tuners constructor and its original title. Its controls are outside the two board capture interfaces. W890 panel bodies in this cross-check use ELF only. The application-level controls use synthetic EC outcomes.",
                  r6="Trace the Windows-only GNR Tuners constructor 0x7a6330 and its first read at 0x7a63c9, including independent register/state ownership.")
    if args.check:
        equal(json.loads(args.check.read_bytes()), report, "archived cross-platform evidence")
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2) + "\n").encode())
    print(json.dumps(counts))


if __name__ == "__main__":
    main()
