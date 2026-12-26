#!/usr/bin/env python3
"""Run the two 0xbe load-line readers and both following OCP readers on one page latch."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy

from unicorn import x86_const as x86


TOOLS = Path(__file__).resolve().parent
original = runpy.run_path(str(TOOLS / "replay-r5-w790-a.py"))
low_level = original["common"]
ll = runpy.run_path(str(TOOLS / "replay-board-w790-loadline.py"))


def replay(image, windows, initial, mask):
    machine = low_level["Replay"]()
    cpu = machine.cpu
    obj = low_level["PANEL"] + 0x600
    cpu.mem_write(obj + 4, b"\xbe")
    if windows:
        readers = [(ll["WIN_LL"], 0x112), (ll["WIN_LL2"], 0x112),
                   original["PE_SPANS"]["rd_ocp1"], original["PE_SPANS"]["rd_ocp2"]]
        obj_reg, dev, cmd, data = (x86.UC_X86_REG_RCX, x86.UC_X86_REG_CL, x86.UC_X86_REG_DL, x86.UC_X86_REG_R8B)
        select_pc, word_pc = 0x14028e4f0, 0x14028df20
        machine.put(0x144520ab8, image.read(0x144520ab8, 8))
        for pc in (0x1404d75e0, 0x140e52030):
            machine.put(pc, b"\xc3")  # EC hold/restore and stack-cookie check
    else:
        readers = [(ll["LL"], 0x98), (ll["LL2"], 0x98),
                   original["ELF_SPANS"]["vrm152c::rd_ocp1"], original["ELF_SPANS"]["vrm152c::rd_ocp2"]]
        obj_reg, dev, cmd, data = (x86.UC_X86_REG_RDI, x86.UC_X86_REG_DIL, x86.UC_X86_REG_SIL, x86.UC_X86_REG_DL)
        select_pc, word_pc = ll["WRITE_BYTE"], ll["READ_WORD"]
        for pc in (ll["STOP_EC"], ll["START_EC"]):
            machine.put(pc, b"\xc3")
    for pc, size in readers:
        machine.put(pc, image.read(pc, size))
    page = initial
    requests, commands, sources, values = [], [], [], []

    def select(uc, *_):
        nonlocal page
        assert (uc.reg_read(dev), uc.reg_read(cmd)) == (0xbe, 0)
        requested = uc.reg_read(data)
        if mask & (1 << len(requests)):
            page = requested
        requests.append(requested)

    def read(uc, *_):
        assert uc.reg_read(dev) == 0xbe
        command = uc.reg_read(cmd)
        assert command in (0x28, 0x46)
        commands.append(command)
        sources.append(page)
        word = 0xc880 if command == 0x28 else (0x1234, 0xf456)[page]
        uc.reg_write(x86.UC_X86_REG_EAX, word)

    machine.hook(select_pc, select)
    machine.hook(word_pc, read)
    for pc, _ in readers:
        cpu.reg_write(obj_reg, obj)
        machine.run(pc)
        values.append(cpu.reg_read(x86.UC_X86_REG_EAX))
    assert requests == [0, 0, 0, 1] and commands == [0x28, 0x28, 0x46, 0x46]
    first = 0 if mask & 7 else initial
    second = 1 if mask & 8 else first
    assert sources[2:] == [first, second] and values == [2, 1, (564, 1110)[first], (564, 1110)[second]]
    return {"initial": initial, "mask": mask, "requested": requests, "actual_pages": sources, "displays": values}


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--elf", type=Path, required=True)
    ap.add_argument("--windows", type=Path, required=True)
    ap.add_argument("--output", type=Path)
    ap.add_argument("--check", type=Path)
    args = ap.parse_args()
    elf = low_level["Image"](args.elf, low_level["ELF_SHA"])
    pe = low_level["Image"](args.windows, low_level["PE_SHA"])
    matrix = {}
    anchors = {}
    for name, image, windows, sites in (
        ("linux", elf, False, (0x3b740d, 0x3b74ad)),
        ("windows", pe, True, (0x140438458, 0x140436d38)),
    ):
        rows = [replay(image, windows, initial, mask) for initial in range(2) for mask in range(16)]
        matrix[name] = rows
        base = original["PE_BASE"] if windows else 0
        anchors[name] = [{"rva": hex(pc - base), "bytes": image.read(pc, 10).hex()} for pc in sites]
    assert matrix["linux"] == matrix["windows"]
    representative = next(row for row in matrix["linux"] if row["initial"] == 1 and row["mask"] == 2)
    body = {
        "platform": "W790", "track": "A", "hardware_accessed": False, "original_cases": 64,
        "original_elf_sha256": low_level["ELF_SHA"], "original_pe_sha256": low_level["PE_SHA"],
        "instruction_windows": anchors, "helper_order": ["VCore LL", "FIVRA LL", "VCore OCP", "FIVRA OCP"],
        "commands": [40, 40, 70, 70], "selector_requests": [0, 0, 0, 1],
        "scope": "Original helper sequences with one simulated device latch. Unrelated 0xbc reads affect their own latch. The two load-line table results are distinct despite both requesting page zero.",
        "mask": "bits 0..3 accept the corresponding helper's page selector in execution order",
        "witness": representative, "both_builds_match": True,
        "cases_per_build": len(matrix["linux"]), "rows": matrix["linux"],
        "canonical_rows_sha256": hashlib.sha256(json.dumps(matrix["linux"], separators=(",", ":")).encode()).hexdigest(),
        "legacy_quirk": {"w790_ocp_rejected_select_uses_prior_page": "When only the second load-line selector is accepted, it establishes page zero. Both refused OCP selectors retain this page."}
    }
    if args.check and json.loads(args.check.read_bytes()) != body:
        raise ValueError("W790 0xbe page matrix differs from the archive")
    if args.output:
        args.output.write_text(json.dumps(body, indent=2) + "\n", encoding="utf-8", newline="\n")
    print("64 original 0xbe four-reader sequences matched across two source builds")


if __name__ == "__main__":
    main()
