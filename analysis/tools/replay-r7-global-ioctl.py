#!/usr/bin/env python3
"""Replay only the packaged first-token read and the GUI's normal publication.

All original instructions run in Unicorn against fixed anonymous buffers.
Metadata query fixtures describe the separate x86-64 port UAPI.
"""
import argparse
from collections import namedtuple
import ctypes as ct
from dataclasses import asdict, dataclass, replace
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
from zipfile import ZipFile

from capstone import CS_ARCH_X86, CS_MODE_64, Cs
from unicorn import UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64, Uc
from unicorn import x86_const as reg


ROOT = Path(__file__).resolve().parents[2]
BASELINE = "ef0846966ca380b03d87546c1da618b506dde429"
PACKAGE = ROOT / "dist/octool-linux.zip"
GUI = "octool"
MODULES = {
    "peter_kernel.ko": "4538764d874c39641106f8e3b3d97f0e6a6b02f1d27ba538e79dea1472b4a026",
    "peter_kernel_new.ko": "405b5a59b1a80a21e246f9cae90c112a232574978097a0aeaaafb8f71581322f",
    "peter_kernel_old.ko": "955be8f274f831d77ae259cad45a19ad663f3c62de93c0b565c3d35cc2c8d975",
}
GUI_SHA = "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10"
SECTION = namedtuple("Section", "name type flags addr offset size link info align entsize")
SYMBOL = namedtuple("Symbol", "name info other index value size")
RELOC = namedtuple("Reloc", "offset kind symbol addend")
MD = Cs(CS_ARCH_X86, CS_MODE_64)
QWORD = struct.Struct("<Q")
CAPS = struct.Struct("<IHHQQQ")
PORT_REQUEST = 0x80204F80
EIO, EACCES, EFAULT, EINVAL, ENOTTY, EPROTO = 5, 13, 14, 22, 25, 71


def check(condition, label):
    if not condition:
        raise ValueError(label)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def hex_word(value):
    return f"0x{value:016x}"


class Elf:
    """Small ELF64-LE reader limited to the sections/symbols used below."""

    def __init__(self, raw, expected_hash, kind):
        check(sha(raw) == expected_hash, "pinned input SHA-256")
        check(raw[:6] == b"\x7fELF\x02\x01" and struct.unpack_from("<HH", raw, 16) == (kind, 62),
              "expected x86-64 ELF type")
        self.raw = raw
        start, = struct.unpack_from("<Q", raw, 40)
        stride, count, names = struct.unpack_from("<HHH", raw, 58)
        check(stride == 64, "ELF64 section header")
        self.sections = [SECTION(*struct.unpack_from("<IIQQQQIIQQ", raw, start + n * stride))
                         for n in range(count)]
        self.by_name = {}
        self.section_names = []
        for n, section in enumerate(self.sections):
            name = self.cstring(self.sections[names], section.name)
            self.by_name[name] = section
            self.section_names.append(name)

    def cstring(self, strings, relative):
        check(0 <= relative < strings.size, "ELF string table offset")
        at = strings.offset + relative
        return self.raw[at:self.raw.index(0, at, strings.offset + strings.size)].decode("ascii")

    def block(self, name, offset=0, size=None):
        section = self.by_name[name]
        if size is None:
            size = section.size - offset
        check(0 <= offset <= section.size and offset + size <= section.size and section.type != 8,
              f"file-backed {name} read")
        return self.raw[section.offset + offset:section.offset + offset + size]

    def symbol(self, table, n):
        check(table.entsize == 24 and 0 <= n < table.size // table.entsize, "ELF64 symbol record")
        name, info, other, index, value, size = struct.unpack_from(
            "<IBBHQQ", self.raw, table.offset + n * table.entsize)
        return SYMBOL(self.cstring(self.sections[table.link], name), info, other, index, value, size)

    def named(self, names):
        table = self.by_name[".symtab"]
        found = {}
        for n in range(table.size // table.entsize):
            symbol = self.symbol(table, n)
            if symbol.name in names:
                check(symbol.name not in found, "duplicate symbol " + symbol.name)
                found[symbol.name] = symbol
        check(set(found) == set(names), "selected original symbols")
        return found

    def relocs(self, name):
        rel = self.by_name[name]
        check(rel.type == 4 and rel.entsize == 24, "ELF64 RELA records")
        for at, info, addend in struct.iter_unpack("<QQq", self.block(name)):
            sym = self.symbol(self.sections[rel.link], info >> 32)
            target = sym.name or self.section_names[sym.index]
            yield RELOC(at, info & 0xffffffff, target, addend)

    def va(self, va, size):
        candidates = [name for name, s in self.by_name.items() if s.flags & 2 and s.type == 1
                      and s.addr <= va and va + size <= s.addr + s.size]
        check(len(candidates) == 1, "file-backed VA")
        name, = candidates
        return self.block(name, va - self.by_name[name].addr, size)


def instruction_rows(raw, start):
    rows = [{"rva": hex(i.address), "bytes": bytes(i.bytes).hex(), "asm": (i.mnemonic + " " + i.op_str).strip()}
            for i in MD.disasm(raw, start)]
    check(sum(len(r["bytes"]) // 2 for r in rows) == len(raw), "whole instruction window")
    return rows


def package_module(elf, name, prior, mailbox):
    evidence = prior["modules"][name]
    layout = mailbox["modules"][name]
    symbols = elf.named({"fops", "read"})
    ops, reader = symbols["fops"], symbols["read"]
    check(elf.section_names[ops.index] == ".rodata" and elf.section_names[reader.index] == ".text",
          "fops and read section identities")
    raw = elf.block(".rodata", ops.value, ops.size)
    check(sha(raw) == evidence["fops_bytes_sha256"] and ops.size == evidence["fops_size"], "fops object")
    refs = [r for r in elf.relocs(".rela.rodata") if ops.value <= r.offset < ops.value + ops.size]
    fields = {}
    for row in evidence["fields"]:
        member = row["member"]
        if member not in ("unlocked_ioctl", "compat_ioctl", "read"):
            continue
        at = row["offset"]  # DWARF location in the existing pinned-module audit
        check(raw[at:at + 8] == bytes(8), "stored fops slot " + member)
        covering = [r for r in refs if ops.value + at - 7 <= r.offset < ops.value + at + 8]
        if member == "read":
            check(covering == [RELOC(ops.value + at, 1, ".text", reader.value)], "read callback relocation")
        else:
            check(not covering, "unrelocated null " + member)
        fields[member] = {"offset": at, "bytes": raw[at:at + 8].hex(),
                          "relocation": f".text+{reader.value:#x}" if covering else None}
    check(len(fields) == 3, "all selected fops entries")

    private_data, = {f["offset"] for f in layout["layout_fields"]
                     if f["struct"] == "file" and f["member"] == "private_data"}
    whole = elf.block(".text", reader.value, reader.size)
    record, = (f for f in layout["functions"] if f["symbol"] == "read")
    check((record["offset"], record["size"], record["code_sha256"]) == (reader.value, len(whole), sha(whole)),
          "original read bytes and symbol extents")
    refs = [r for r in elf.relocs(".rela.text") if reader.value <= r.offset < reader.value + reader.size]
    ret, = [r for r in refs if r.symbol == "__x86_return_thunk"]
    end = ret.offset + 4
    window = whole[:end - reader.value]
    refs = [r for r in refs if r.offset < end]
    check(private_data in (24, 200), "known private_data slot")
    modinfo = {}
    for entry in elf.block(".modinfo").split(b"\0"):
        key, sep, val = entry.partition(b"=")
        if sep and key in (b"name", b"version", b"srcversion", b"vermagic"):
            check(key.decode() not in modinfo, "unique ordinary module metadata")
            modinfo[key.decode()] = val.decode("ascii").strip()
    check(modinfo.get("version") == "1.0.0" and len(modinfo) == 4, "packaged module metadata")
    evidence = {
        "sha256": MODULES[name], "modinfo": modinfo, "fops_object": {"section": ".rodata", "offset": ops.value,
        "size": ops.size, "sha256": sha(raw), "fields": fields},
        "read_function": {"section": ".text", "offset": hex(reader.value), "size": reader.size,
                          "sha256": sha(whole), "normal_window_end_exclusive": hex(end),
                          "normal_window_sha256": sha(window), "private_data_offset_from_pinned_dwarf": private_data,
                          "copy_to_user_relocation": hex(next(r.offset for r in refs if r.symbol == "_copy_to_user"))}}
    return evidence, (reader.value, window, refs, private_data)


def page_map(uc, addr, size=0x1000):
    first = addr & ~0xfff
    end = (addr + size + 0xfff) & ~0xfff
    uc.mem_map(first, end - first)


def legacy_first_read(reader, capacity, index):
    """Only the first access, offset zero, valid copy and the two normal callers."""
    check(capacity in (8, 4096) and index in (0, 7), "fixed normal first-read fixture")
    start, raw, refs, private_data = reader
    base, host, data = 0x100000, 0x200000, 0x300000
    file, context, page = data, data + 0x1000, data + 0x2000
    dest, pos, stack = data + 0x3000, data + 0x5000, data + 0x7000
    fields = {"num_users": data + 0x6000, "p_data_addr": data + 0x6100, ".rodata.str1.1": data + 0x6800}
    helpers = {n: host + 16*i for i, n in enumerate(
        ("__fentry__", "_printk", "__check_object_size", "_copy_to_user", "__x86_return_thunk"))}
    code = bytearray(raw)
    for r in refs:
        at = r.offset - start
        check(0 <= at <= len(code) - 4 and code[at:at + 4] == bytes(4), "unapplied relocation")
        address = (helpers | fields)[r.symbol]
        if r.kind in (2, 4):
            relative = address + r.addend - (base + r.offset)
        else:
            check(r.kind == 11, "selected ET_REL relocation type")
            relative = address + r.addend
        struct.pack_into("<i", code, at, relative)
    uc = Uc(UC_ARCH_X86, UC_MODE_64)
    page_map(uc, base + start, len(code))
    page_map(uc, host)
    page_map(uc, data, 0x9000)
    uc.mem_write(base + start, bytes(code))
    for addr in helpers.values():
        uc.mem_write(addr, b"\xc3")
    uc.mem_write(file + private_data, QWORD.pack(context))
    uc.mem_write(context, QWORD.pack(page))
    uc.mem_write(fields["num_users"], struct.pack("<I", index))
    uc.mem_write(page, b"\x35" * 4096)
    uc.mem_write(dest, b"\xa6" * 4104)
    stop = host + 0x100
    sp = stack + 0x800
    uc.mem_write(sp, QWORD.pack(stop))
    for r, v in ((reg.UC_X86_REG_RSP, sp), (reg.UC_X86_REG_RDI, file), (reg.UC_X86_REG_RSI, dest),
                 (reg.UC_X86_REG_RDX, capacity), (reg.UC_X86_REG_RCX, pos)):
        uc.reg_write(r, v)
    orig, calls = [], []
    names = {a: n for n, a in helpers.items()}

    def visit(machine, pc, size, _):
        if base + start <= pc < base + start + len(code):
            orig.append(pc - base)
            return
        check(pc in names, "original token replay left its ordinary window")
        name = names[pc]
        calls.append(name)
        if name == "__check_object_size":
            check((machine.reg_read(reg.UC_X86_REG_RDI), machine.reg_read(reg.UC_X86_REG_RSI)) ==
                  (page, capacity), "valid source and length")
        elif name == "_copy_to_user":
            check((machine.reg_read(reg.UC_X86_REG_RDI), machine.reg_read(reg.UC_X86_REG_RSI),
                   machine.reg_read(reg.UC_X86_REG_RDX)) == (dest, page, capacity), "bounded copy only")
            machine.mem_write(dest, bytes(machine.mem_read(page, capacity)))
            machine.reg_write(reg.UC_X86_REG_RAX, 0)

    uc.hook_add(UC_HOOK_CODE, visit)
    uc.emu_start(base + start, stop, count=160)
    check(uc.reg_read(reg.UC_X86_REG_RIP) == stop and calls == list(helpers), "normal return and bounded hooks")
    payload = bytes(uc.mem_read(dest, capacity))
    check(payload == QWORD.pack(index) + b"\x35" * (capacity - 8), "opaque fixture data and original token")
    check(bytes(uc.mem_read(dest + capacity, 8)) == b"\xa6" * 8, "token copy upper guard")
    check(uc.reg_read(reg.UC_X86_REG_RAX) == capacity and QWORD.unpack(uc.mem_read(pos, 8))[0] == capacity,
          "reported length and final file position")
    check(uc.mem_read(fields["num_users"], 4) == struct.pack("<I", index + 1) and
          QWORD.unpack(uc.mem_read(fields["p_data_addr"] + 8 * index, 8))[0] == page, "normal token registration")
    return {"requested_bytes": capacity, "returned_bytes": capacity, "initial_position": 0, "final_position": capacity,
            "fixture_next_index": index, "returned_token_u64": index, "original_instructions_executed": len(orig),
            "fixture_copy_calls": calls.count("_copy_to_user")}, payload, orig


GUI_START, GUI_END, READ_PLT = 0x36e0dc, 0x36e0fd, 0x14d910


def gui_evidence(elf):
    names = elf.named({"kernel_fd", "user_request", "_Z23initilize_kernel_driverv"})
    func = names["_Z23initilize_kernel_driverv"]
    check(func.value <= GUI_START < GUI_END <= func.value + func.size, "GUI token window symbol extent")
    raw = elf.va(GUI_START, GUI_END - GUI_START)
    plt = elf.va(READ_PLT, 6)
    check(plt[:2] == b"\xff\x25", "read PLT RIP-relative GOT")
    got = READ_PLT + 6 + struct.unpack_from("<i", plt, 2)[0]
    check([r for r in elf.relocs(".rela.plt") if r.offset == got] == [RELOC(got, 7, "read", 0)], "read GOT import")
    fd = names["kernel_fd"]
    request = names["user_request"]
    check(fd.size == 4 and request.size == 96 and fd.index == request.index and elf.section_names[fd.index] == ".bss",
          "GUI fd and request objects")
    return {"sha256": GUI_SHA, "function": "_Z23initilize_kernel_driverv", "function_rva": hex(func.value),
            "function_size": func.size, "function_sha256": sha(elf.va(func.value, func.size)),
            "window_start": hex(GUI_START), "window_end_exclusive": hex(GUI_END),
            "instructions": instruction_rows(raw, GUI_START), "read_plt_rva": hex(READ_PLT),
            "read_got_rva": hex(got), "request_rva": hex(request.value), "token_field_offset": 8}, (
                raw, fd.value, request.value)


def gui_read(reader, payload):
    raw, fd, request = reader
    check(len(payload) in (8, 4096), "legitimate first read sizes")
    uc = Uc(UC_ARCH_X86, UC_MODE_64)
    stack = 0x4000000
    page_map(uc, GUI_START, len(raw))
    page_map(uc, READ_PLT, 1)
    page_map(uc, fd, request - fd + 96)
    page_map(uc, stack - 0x1000, 0x3000)
    uc.mem_write(GUI_START, raw)
    uc.mem_write(READ_PLT, b"\xc3")
    uc.mem_write(fd, struct.pack("<i", 17))
    uc.mem_write(request, b"\xa5" * 96)
    uc.reg_write(reg.UC_X86_REG_RSP, stack)
    uc.reg_write(reg.UC_X86_REG_RBX, fd)
    seen = []

    def visit(machine, pc, size, _):
        if pc == READ_PLT:
            check((machine.reg_read(reg.UC_X86_REG_EDI), machine.reg_read(reg.UC_X86_REG_RSI),
                   machine.reg_read(reg.UC_X86_REG_EDX)) == (17, stack + 16, 4096), "GUI acquisition signature")
            machine.mem_write(stack + 16, payload)
            machine.reg_write(reg.UC_X86_REG_RAX, len(payload))
        else:
            check(GUI_START <= pc < GUI_END, "GUI token publication boundary")
        seen.append(pc)

    uc.hook_add(UC_HOOK_CODE, visit)
    uc.emu_start(GUI_START, GUI_END, count=16)
    check(uc.reg_read(reg.UC_X86_REG_RIP) == GUI_END and seen.count(READ_PLT) == 1, "GUI token window returned")
    check(bytes(uc.mem_read(request, 96)) == b"\xa5" * 8 + payload[:8] + b"\xa5" * 80, "unique published field")
    return {"gui_requested_bytes": 4096, "read_return_bytes": len(payload), "published_token_u64": hex_word(QWORD.unpack(payload[:8])[0]),
            "original_instructions_executed": len(seen) - 1, "mock_read_calls": 1}


@dataclass(frozen=True)
class CapsV1:
    magic: int = 0x4f435432
    version: int = 1
    size: int = 32
    features: int = 0x2f
    reserved0: int = 0
    reserved1: int = 0

    def wire(self):
        return CAPS.pack(self.magic, self.version, self.size, self.features, self.reserved0, self.reserved1)


@dataclass(frozen=True)
class Negotiation:
    reply: CapsV1 = CapsV1()
    ioctl_return: int = 0
    ioctl_errno: int = 0
    token_read_return: int = 8
    token_read_errno: int = 0
    token: int = 7


def expected_negotiation(capture):
    """Project-private module_transport result, not the public hwio_open handle."""
    caps = capture.reply
    events = ["open", "caps-query"]
    mask = None
    if capture.ioctl_return < 0:
        status = -capture.ioctl_errno
    elif (capture.ioctl_return != 0 or caps.magic != 0x4f435432 or caps.version != 1 or
          caps.size != CAPS.size or caps.reserved0 or caps.reserved1 or not (caps.features & 0x3f)):
        status = -EPROTO
    else:
        mask = hex(caps.features)
        events.extend(["map-local-mailbox", "read-token"])
        status = -capture.token_read_errno if capture.token_read_return < 0 else (
            0 if capture.token_read_return == 8 else -EIO)
    if status:
        events.append("close")
    return {"status": status, "events": events, "validated_features_before_token": mask,
            "published_transport": status == 0, "published_token": hex_word(capture.token) if status == 0 else None}


def port_cases():
    kernel = []
    for acpi in (False, True):
        reply = CapsV1(features=0x2f | (0x10 if acpi else 0))
        for command, copy_ok, status in (("caps-v1", True, 0), ("caps-v1", False, -EFAULT),
                                         ("unsupported-metadata-query", True, -ENOTTY)):
            kernel.append({"input": {"command": command, "configured_acpi": acpi, "copy_ok": copy_ok},
                           "expected": {"kernel_status": status, "copy_attempted": command == "caps-v1",
                                        "capture_complete": status == 0,
                                        "wire_hex_if_complete": reply.wire().hex() if status == 0 else None}})
    read = []
    for length, copy_ok in ((0, True), (7, True), (8, True), (9, True), (4096, True), (8, False)):
        status = -EINVAL if length < 8 else (8 if copy_ok else -EFAULT)
        read.append({"input": {"requested_bytes": length, "copy_ok": copy_ok, "context_token_u64": 7},
                     "expected": {"kernel_return": status, "copy_attempted": length >= 8,
                                  "complete_token": 7 if status == 8 else None}})
    ok = Negotiation()
    cases = [("acpi-off", ok, 0), ("acpi-on", replace(ok, reply=CapsV1(features=0x3f)), 0),
             ("zero-is-a-token", replace(ok, token=0), 0),
             ("full-width-context-token", replace(ok, token=0xfedcba9876543210), 0)]
    for name, fields, expected in (
            ("known-and-unknown-features", {"features": (1 << 63) | 2}, 0),
            ("bad-magic", {"magic": 0}, -EPROTO), ("unknown-version", {"version": 2}, -EPROTO),
            ("different-declared-size", {"size": 31}, -EPROTO),
            ("first-reserved-nonzero", {"reserved0": 1}, -EPROTO),
            ("second-reserved-nonzero", {"reserved1": 1}, -EPROTO),
            ("empty-features", {"features": 0}, -EPROTO), ("unknown-only-features", {"features": 1 << 63}, -EPROTO)):
        cases.append((name, replace(ok, reply=replace(ok.reply, **fields)), expected))
    for name, fields, expected in (
            ("unsupported-query", {"ioctl_return": -1, "ioctl_errno": ENOTTY}, -ENOTTY),
            ("denied-query", {"ioctl_return": -1, "ioctl_errno": EACCES}, -EACCES),
            ("failed-metadata-copy", {"ioctl_return": -1, "ioctl_errno": EFAULT}, -EFAULT),
            ("unexpected-positive-ioctl-result", {"ioctl_return": 1}, -EPROTO),
            ("denied-token-read", {"token_read_return": -1, "token_read_errno": EACCES}, -EACCES)):
        cases.append((name, replace(ok, **fields), expected))
    cases.extend((f"short-token-{n}", replace(ok, token_read_return=n), -EIO) for n in range(8))
    negotiated = []
    for name, capture, expected in cases:
        result = expected_negotiation(capture)
        check(result["status"] == expected, "private module transport status: " + name)
        wire_input = asdict(capture)
        wire_input["reply"]["features"] = hex(capture.reply.features)
        wire_input["token"] = hex_word(capture.token)
        negotiated.append({"name": name, "input": wire_input, "expected": result})
    return {"kernel_metadata_query": kernel, "kernel_token_read": read, "hal_module_negotiation": negotiated}


def port_sources():
    paths = ("port/abi/octool_hwio_caps.h", "port/kmod/octool_hwio.c", "port/hal/octool_hwio.c")
    # The original analysis records its fixed project comparator. The optional
    # compiled fixture below independently exercises the current working source.
    sources = [subprocess.check_output(["git", "show", BASELINE + ":" + p], cwd=ROOT) for p in paths]
    header, kmod, hal = (data.decode() for data in sources)
    check(re.search(r'\bOCTOOL_CAPS_MAGIC\s+0x4f435432U\b', header) and
          re.search(r'\bOCTOOL_CAPS_VERSION\s+1U\b', header) and
          "_IOR('O', 0x80, struct octool_hwio_caps)" in header, "port UAPI declaration")
    check('MODULE_VERSION("2.0.1")' in kmod and ".unlocked_ioctl = hwio_ioctl" in kmod, "project module identity")
    check("static int module_transport(" in hal and "OCTOOL_HWIO_GET_CAPS_V1" in hal, "project HAL metadata query")
    return {"source_sha256_lf": {p: sha(s) for p, s in zip(paths, sources)}, "module_version": "2.0.1",
            "schema_version": 1, "x86_64_ioctl": hex(PORT_REQUEST), "packed_length": CAPS.size,
            "fields": [{"offset": at, "name": name, "type": kind} for at, name, kind in (
                (0, "magic", "u32le"), (4, "version", "u16le"), (6, "size", "u16le"),
                (8, "features", "u64le"), (16, "reserved[0]", "u64le"), (24, "reserved[1]", "u64le"))],
            "features_bit_order": ["MSR", "MMIO", "IO", "PCI", "EC", "CPU"],
            "fixture_errno": {"EIO": EIO, "EACCES": EACCES, "EFAULT": EFAULT, "EINVAL": EINVAL,
                              "ENOTTY": ENOTTY, "EPROTO": EPROTO},
            "operation": "Read-only metadata about implemented command families. No hardware operation is issued."}


def report(package):
    previous_fops = json.loads((ROOT / "docs/validation/legacy-fops-capabilities.json").read_bytes())
    previous_mailbox = json.loads((ROOT / "docs/validation/legacy-mailbox-analysis.json").read_bytes())
    modules, gui_cases = {}, []
    unique_steps = set()
    with ZipFile(package) as z:
        names = z.namelist()
        for name in (GUI, *MODULES):
            check(names.count("octool-linux/" + name) == 1, "unique package member " + name)
        gui, reader = gui_evidence(Elf(z.read("octool-linux/octool"), GUI_SHA, 3))
        for name, digest in MODULES.items():
            info, binary = package_module(Elf(z.read("octool-linux/" + name), digest, 1), name,
                                          previous_fops, previous_mailbox)
            info["first_reads"] = []
            for capacity in (8, 4096):
                for index in (0, 7):
                    row, payload, executed = legacy_first_read(binary, capacity, index)
                    unique_steps.update((name, address) for address in executed)
                    info["first_reads"].append(row)
                    if capacity == 4096:
                        gui_cases.append({"source": name, **gui_read(reader, payload)})
            modules[name] = info
        for index in (0, 7, 0xfedcba9876543210):
            gui_cases.append({"source": "port-model-eight-byte-reply", **gui_read(reader, QWORD.pack(index))})
    gui["normal_publications"] = gui_cases
    port = port_sources()
    cases = port_cases()
    reads = [r for m in modules.values() for r in m["first_reads"]]
    return {
        "schema": 1, "track": "R7 global Linux module metadata and first token",
        "package": {"path": "dist/octool-linux.zip", "member_prefix": "octool-linux/",
                    "sha256": sha(package.read_bytes())},
        "baseline": BASELINE,
        "prior_dwarf_evidence": ["docs/validation/legacy-fops-capabilities.json", "docs/validation/legacy-mailbox-analysis.json"],
        "port_fixture_method": "The typed expectations can be checked with --check-project-c and --scratch. The verifier compiles only hwio_ioctl, hwio_read and module_transport with anonymous in-memory helpers.",
        "typed_input_notes": [
            "HAL ioctl_return and token_read_return are libc return values. The corresponding errno fields carry positive Linux errno only for a negative return. Invalid positive query and short token statuses are injected only into the local port fixture.",
            "HAL token and reply.features use hex strings to preserve unsigned 64-bit values in JSON readers. The metadata reply is ignored for a failed query. The candidate feature mask is written before token acquisition; published_transport distinguishes an installed transport.",
            "The metadata copy fixture injects a copy outcome independently of its buffer. A failed copy yields no complete payload. Normal named inputs require no address, register number or device.",
        ],
        "original_gui": gui, "packaged_modules": modules, "port_uapi": port, "typed_port_fixtures": cases,
        "counts": {"original_module_objects": len(modules), "verified_null_original_ioctl_slots": 2 * len(modules),
                   "first_read_instruction_cases": len(reads), "gui_instruction_cases": len(gui_cases),
                   "ko_original_instructions_executed": sum(r["original_instructions_executed"] for r in reads),
                   "ko_distinct_executed_module_offsets": len(unique_steps),
                   "gui_original_instructions_executed": sum(r["original_instructions_executed"] for r in gui_cases),
                   "gui_distinct_executed_rvas": len(gui["instructions"]), "port_source_fixture_cases":
                       {k: len(rows) for k, rows in cases.items()}},
        "interpretation": [
            "Each original fops object has a relocated read and two unrelocated null ioctl slots. The packaged metadata version is 1.0.0. No runtime kernel response for an unsupported ioctl was observed.",
            "An initial index of zero is valid. For an initial file position of zero, both packaged-module read shapes return the requested byte count and publish the LE first u64. The replay initializes the rest of the source page with fixture data.",
            "The GUI executes seven original instructions at the normal publication site and requests 4096 bytes. Both a full-page reply and a complete eight-byte token from the port model publish only request offset 8.",
            "GET_CAPS_V1 belongs to the project port. Its success result is zero, while a successful port token read returns eight. A complete token is required before the HAL installs a module transport.",
            "Port negative kernel returns, libc return/errno pairs and the private module_transport result occupy distinct fields. The public hwio_open may return a handle with fallback families after rejection.",
        ],
        "limits": ["Original runtime kernel ioctl errno, allocator contents, scheduling and physical hardware remain unmeasured.",
                   "Only offset-zero token reads in the two normal capacities are replayed. No later-position read or original fault path was executed.",
                   "Port failure fixtures concern metadata and token handling with anonymous data. A failed user copy has no complete capture; partial user-buffer bytes are unspecified.",
                   "Embedded srcversion and vermagic describe packaged builds. A capability bit describes implementation, not availability of a particular device."],
    }


def c_function(source, declaration):
    start = source.index(declaration)
    end = source.index("\n}\n", start) + len("\n}\n")
    return source[start:end]


def c_fixture_source():
    """Extract only named source functions. All device/copy operands have local shims."""
    kmod = (ROOT / "port/kmod/octool_hwio.c").read_text(encoding="utf8")
    hal = (ROOT / "port/hal/octool_hwio.c").read_text(encoding="utf8")
    uapi = (ROOT / "port/abi/octool_hwio_caps.h").read_text(encoding="utf8")
    uapi = uapi.replace("#include <linux/types.h>", "").replace("#include <linux/ioctl.h>", "")
    prefix = r"""
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#ifdef _WIN32
#define API __declspec(dllexport)
/* The ioctl stand-in passes only integer handle 1 through the kernel arg.
   Windows long is 32-bit; all actual buffer pointers go through typed parameters. */
#ifdef _MSC_VER
#pragma warning(disable: 4312)
#endif
#else
#define API __attribute__((visibility("default")))
#endif
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;
typedef int64_t probe_ssize_t;
typedef int64_t probe_loff_t;
#define ssize_t probe_ssize_t
#define loff_t probe_loff_t
#define _IOR(t,n,s) ((2U<<30)|((unsigned int)sizeof(s)<<16)|((unsigned int)(t)<<8)|(n))
#define __user
#define BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#undef EACCES
#undef EINVAL
#undef EFAULT
#undef ENOTTY
#undef EPROTO
#undef ENOMEM
#undef EIO
#define EACCES 13
#define EINVAL 22
#define EFAULT 14
#define ENOTTY 25
#define EPROTO 71
#define ENOMEM 12
#define EIO 5
"""
    kernel_prelude = r"""
_Static_assert(sizeof(struct octool_hwio_caps) == 32 && offsetof(struct octool_hwio_caps, features) == 8 &&
               offsetof(struct octool_hwio_caps, reserved) == 16 && OCTOOL_HWIO_GET_CAPS_V1 == 0x80204f80U,
               "x86-64 Linux metadata ABI");
struct file { void *private_data; };
struct hwio_ctx { uint64_t id; };
static int allow_copy, copy_calls;
static void *caps_target;
#define IS_ENABLED(config) config
static size_t copy_to_user(void *dest, const void *source, size_t count)
{
    ++copy_calls;
    if (!allow_copy) return count;
    if (dest == (void *)(uintptr_t)1) dest = caps_target;
    memcpy(dest, source, count);
    return 0;
}
"""
    wrappers = r"""
API int r7_copies(void) { return copy_calls; }
API int r7_query(int with_acpi, int recognized, int copy_ok, unsigned char *out)
{
    allow_copy = copy_ok;
    copy_calls = 0;
    caps_target = out;
    return (int)(with_acpi ? hwio_ioctl_acpi_on : hwio_ioctl_acpi_off)(
        NULL, recognized ? OCTOOL_HWIO_GET_CAPS_V1 : 0, 1UL);
}
API int r7_read(size_t len, int copy_ok, uint64_t token, unsigned char *out)
{
    struct hwio_ctx ctx;
    struct file f;
    loff_t pos = 0;
    ctx.id = token;
    f.private_data = &ctx;
    allow_copy = copy_ok;
    copy_calls = 0;
    return (int)hwio_read(&f, (char *)out, len, &pos);
}

struct mod_ctx { int fd; volatile uint64_t *mbox; size_t mbox_length; uint64_t id; };
struct hwio_transport { void *ctx; void (*submit)(void); void (*close)(void *); const char *name; };
static struct mod_ctx storage;
static int mock_errno, query_ret, query_err, read_ret, read_err, events;
static uint64_t token_source, mailbox_stub;
static struct octool_hwio_caps metadata;
static int probe_open(const char *path) { (void)path; events = events * 10 + 1; return 17; }
static int probe_query(struct octool_hwio_caps *out)
{
    events = events * 10 + 2;
    mock_errno = query_err;
    if (query_ret == 0) *out = metadata;
    return query_ret;
}
static void *probe_map(size_t length) { (void)length; events = events * 10 + 3; return &mailbox_stub; }
static ssize_t probe_read(void *out, size_t len)
{
    events = events * 10 + 4;
    mock_errno = read_err;
    if (read_ret > 0 && (size_t)read_ret <= len) memcpy(out, &token_source, (size_t)read_ret);
    return read_ret;
}
static void mod_submit(void) {}
static void mod_close(void *p) { (void)p; events = events * 10 + 5; }
#undef errno
#define errno mock_errno
#define sysconf(...) 4096L
#define snprintf(buf,...) ((buf)[0] = 0)
#define calloc(...) ((void *)&storage)
#define free(p) ((void)(p))
#define open(path,flags) probe_open(path)
#define ioctl(fd,operation,out) probe_query(out)
#define mmap(base,len,prot,flags,fd,off) probe_map(len)
#define MAP_FAILED ((void *)(intptr_t)-1)
#define read(fd,out,len) probe_read(out,len)
#define OCTOOL_HWIO_DEV "local"
"""
    hal_wrapper = r"""
API int r7_hal(const unsigned char *caps_bytes, int qr, int qe, int rr, int re, uint64_t token, uint64_t *out)
{
    struct hwio_transport t = {0};
    uint64_t features = 0;
    int rc;
    memcpy(&metadata, caps_bytes, sizeof(metadata));
    memset(&storage, 0, sizeof(storage));
    query_ret = qr; query_err = qe; read_ret = rr; read_err = re; token_source = token; events = 0;
    rc = module_transport("memory", &t, &features, 0);
    out[0] = features;
    out[1] = t.ctx != NULL;
    out[2] = t.ctx ? storage.id : 0;
    out[3] = (uint64_t)events;
    return rc;
}
"""
    query = c_function(kmod, "static long hwio_ioctl(")
    return "\n".join((prefix, uapi, kernel_prelude,
                      "#define CONFIG_ACPI 0\n#define hwio_ioctl hwio_ioctl_acpi_off", query,
                      "#undef CONFIG_ACPI\n#undef hwio_ioctl\n#define CONFIG_ACPI 1\n#define hwio_ioctl hwio_ioctl_acpi_on",
                      query, "#undef hwio_ioctl",
                      c_function(kmod, "static ssize_t hwio_read("), wrappers,
                      c_function(hal, "static int module_transport("), hal_wrapper))


def verify_project_c(compiler, scratch, fixtures):
    """Independent differential against actual project C, never a kernel or device."""
    scratch.mkdir(parents=True, exist_ok=True)
    scratch = scratch.resolve()
    src = scratch / "r7-metadata-mock.c"
    lib = scratch / ("r7-metadata-mock.dll" if os.name == "nt" else "r7-metadata-mock.so")
    src.write_bytes(c_fixture_source().encode())
    if Path(compiler).stem.lower() == "cl":
        command = [compiler, "/nologo", "/TC", "/std:c11", "/O2", "/LD", "/W4", "/WX", "/wd4100",
                   src.name, "/link", "/OUT:" + lib.name]
    else:
        command = [compiler, "-std=c11", "-O2", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror",
                   "-Wno-unused-parameter", str(src), "-o", str(lib)]
    subprocess.run(command, cwd=scratch, check=True)
    mock = ct.CDLL(str(lib))
    buf_t, word = ct.POINTER(ct.c_uint8), ct.c_uint64
    mock.r7_query.argtypes = [ct.c_int, ct.c_int, ct.c_int, buf_t]
    mock.r7_read.argtypes = [ct.c_size_t, ct.c_int, word, buf_t]
    mock.r7_hal.argtypes = [buf_t, ct.c_int, ct.c_int, ct.c_int, ct.c_int, word, ct.POINTER(word)]
    for row in fixtures["kernel_metadata_query"]:
        i, out = row["input"], row["expected"]
        buf = (ct.c_uint8 * 40)(*([0xa6] * 40))
        rc = mock.r7_query(i["configured_acpi"], i["command"] == "caps-v1", i["copy_ok"], buf)
        check(rc == out["kernel_status"] and mock.r7_copies() == int(out["copy_attempted"]), "project hwio_ioctl")
        if rc == 0:
            check(bytes(buf)[:32].hex() == out["wire_hex_if_complete"], "project metadata bytes")
        check(bytes(buf)[32:] == b"\xa6" * 8, "project metadata size")
    for row in fixtures["kernel_token_read"]:
        i, out = row["input"], row["expected"]
        buf = (ct.c_uint8 * 16)(*([0xa6] * 16))
        rc = mock.r7_read(i["requested_bytes"], i["copy_ok"], i["context_token_u64"], buf)
        check(rc == out["kernel_return"] and mock.r7_copies() == int(out["copy_attempted"]), "project hwio_read")
        if rc == 8:
            check(QWORD.unpack(bytes(buf[:8]))[0] == out["complete_token"], "project complete token")
        check(bytes(buf)[8:] == b"\xa6" * 8, "project token size")
    event_codes = ["open", "caps-query", "map-local-mailbox", "read-token", "close"]
    for row in fixtures["hal_module_negotiation"]:
        i, out = row["input"], row["expected"]
        caps = dict(i["reply"])
        caps["features"] = int(caps["features"], 16)
        buf = (ct.c_uint8 * 32).from_buffer_copy(CapsV1(**caps).wire())
        words = (word * 4)()
        rc = mock.r7_hal(buf, i["ioctl_return"], i["ioctl_errno"], i["token_read_return"], i["token_read_errno"],
                         int(i["token"], 16), words)
        observed = [event_codes[int(d) - 1] for d in str(words[3])]
        check((rc, observed, words[0], bool(words[1]), words[2] if words[1] else None) ==
              (out["status"], out["events"], int(out["validated_features_before_token"] or "0", 16),
               out["published_transport"], int(out["published_token"], 16) if out["published_transport"] else None),
              "project module_transport: " + row["name"])
    return {name: len(rows) for name, rows in fixtures.items()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--linux-zip", type=Path, default=PACKAGE)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check-project-c", metavar="CC", help="also compile and verify the current project C against every typed fixture")
    parser.add_argument("--scratch", type=Path, help="project-local compiler output directory for --check-project-c")
    args = parser.parse_args()
    result = report(args.linux_zip)
    if args.check_project_c:
        if not args.scratch:
            parser.error("--check-project-c requires --scratch")
        verified = verify_project_c(args.check_project_c, args.scratch, result["typed_port_fixtures"])
        print("project C fixtures checked " + json.dumps(verified, sort_keys=True), file=sys.stderr)
    encoded = json.dumps(result, indent=2, sort_keys=True, ensure_ascii=True) + "\n"
    if args.output:
        args.output.write_bytes(encoded.encode())
        print(json.dumps(result["counts"], sort_keys=True))
    else:
        print(encoded, end="")


if __name__ == "__main__":
    main()
