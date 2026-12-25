#!/usr/bin/env python3
"""Offline R8.5 packaging, mylib staging, PolicyKit PK-01..PK-08 & source-hygiene verifier.

Python 3.8+ standard-library-only (Windows + Linux compatible).
Strictly read-only with respect to original inputs (octool-linux/, dist/octool-linux.zip).
NEVER executes install_libs.sh, aptinstalls.sh, run_lib.sh, octool, or loads any .ko module.
Zero filesystem writes outside caller-provided --stage-linux-dir / --work-dir / --json-out paths.

Usage examples:
  # Read-only verification + in-memory/subprocess PK-01..PK-08 (zero disk writes):
  python3 -B analysis/tools/verify_r85_packaging.py --check

  # Full staging + PK-01..PK-08 + real make_source.py tarball check + mutation self-test:
  python3 -B analysis/tools/verify_r85_packaging.py --check ^
      --stage-linux-dir .tmp-codex/dev-r85/stage --self-test-mutations
"""
from __future__ import annotations

import sys

sys.dont_write_bytecode = True

import argparse
import ctypes
import errno
import hashlib
import json
import os
import posixpath
import re
import shutil
import stat
import struct
import subprocess
import tarfile
import tempfile
import time
import xml.etree.ElementTree as ET
from collections import deque
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Sequence, Set, Tuple

INTXLNK_MAGIC = b"IntxLNK\x01"
INTXLNK_SIZE = 44
EXPECTED_HWLOC_LINKS = {
    "libhwloc.so": "libhwloc.so.15.6.2",
    "libhwloc.so.15": "libhwloc.so.15.6.2",
}
EXPECTED_HWLOC_STUB_SHA256 = (
    "07f90a549bf5da3f428277363910b1cab7aadf533078ce5e47c45667aa4f5845"
)
EXPECTED_QT_POLICY_SHA256 = (
    "f810f20346a9746a8eebc3928d0c9066c70350d0a9fdf041bd6565733164f1c1"
)
EXPECTED_QT_POLICY_SIZE = 936
EXPECTED_QT_POLICY_ACTION = "com.tesbuild9.qt.myaction-name"
EXPECTED_QT_POLICY_EXEC_PATH = "/usr/bin/octool"
EXPECTED_HWIO_POLICY_ACTION = "com.octool.hwio"
EXPECTED_HWIO_POLICY_EXEC_PATH = "/opt/octool/bin/octool-hwio-helper"
EXPECTED_UNUSED_OPENCV = (
    "libopencv_core.so.414",
    "libopencv_imgcodecs.so.414",
    "libopencv_imgproc.so.414",
)
CORE_GLIBC_RUNTIME_LIBS = (
    "libc.so.6",
    "libm.so.6",
    "libgcc_s.so.1",
    "libstdc++.so.6",
)
ORIGINAL_KMODS = (
    "peter_kernel_old.ko",
    "peter_kernel.ko",
    "peter_kernel_new.ko",
)
EL8_FLOOR = {
    "GLIBC": (2, 28),
    "GLIBCXX": (3, 4, 25),
    "CXXABI": (1, 3, 11),
}

# Pure-Python subprocess script for mock pkexec & mock helper IPC tests (zero temp files needed).
MOCK_PKEXEC_PY = r"""
import json, os, sys, time

mode = os.environ.get("R85_MOCK_PKEXEC_MODE", "deny")
sleep_s = float(os.environ.get("R85_MOCK_PKEXEC_SLEEP", "0"))
if sleep_s > 0:
    time.sleep(sleep_s)

if mode == "deny":
    sys.stderr.write("Error executing command as another user: Not authorized\n")
    sys.exit(127)
if mode == "cancel":
    sys.stderr.write("Error executing command as another user: Request dismissed\n")
    sys.exit(126)
if mode == "no_agent":
    sys.stderr.write("No authentication agent found.\n")
    sys.exit(127)
if mode == "direct_helper_unpriv":
    sys.stderr.write("octool helper: administrator authorization required\n")
    sys.exit(77)
if mode == "unconnected_helper":
    sys.exit(64)
if mode == "allow_helper":
    # Framed JSON-lines mock matching gui/platform/linux_helper.cpp lifecycle:
    # send Hello immediately, serve bounded requests, exit 0 cleanly on EOF.
    hello = {
        "op": "Hello",
        "error": 0,
        "display_present": "DISPLAY" in os.environ,
        "xauthority_present": "XAUTHORITY" in os.environ,
        "argv": sys.argv[1:],
    }
    sys.stdout.write(json.dumps(hello) + "\n")
    sys.stdout.flush()
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        req = json.loads(line)
        op = req.get("op")
        if op == "Cpuid":
            resp = {"op": "Cpuid", "error": 0, "words": [0x0000000D, 0x756E6547, 0x6C65746E, 0x49656E69]}
        elif op == "Backend":
            resp = {"op": "Backend", "error": 0, "value": 1}
        else:
            resp = {"op": op, "error": -22}
        sys.stdout.write(json.dumps(resp) + "\n")
        sys.stdout.flush()
    sys.exit(0)
sys.exit(2)
"""


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def is_relative_to(path: Path, base: Path) -> bool:
    try:
        path.resolve().relative_to(base.resolve())
        return True
    except ValueError:
        return False


def ensure(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def parse_elf64_bytes(data: bytes, name: str = "<memory>") -> Dict[str, Any]:
    """Pure-stdlib ELF64 x86-64 little-endian metadata reader; never executes input."""
    if len(data) < 64 or data[:6] != b"\x7fELF\x02\x01":
        raise ValueError("not a little-endian ELF64 file: %s" % name)
    hdr = struct.unpack_from("<16sHHIQQQIHHHHHH", data, 0)
    e_type, e_machine = hdr[1], hdr[2]
    if e_machine != 62:
        raise ValueError("expected EM_X86_64 (62), got %d in %s" % (e_machine, name))
    phoff, shoff = hdr[5], hdr[6]
    phentsize, phnum = hdr[9], hdr[10]
    shentsize, shnum = hdr[11], hdr[12]

    if phnum and (phentsize != 56 or phnum == 0xFFFF):
        raise ValueError("unsupported ELF program header table in %s" % name)
    if phoff + phentsize * phnum > len(data):
        raise ValueError("truncated ELF program header table in %s" % name)

    gnu_stack_flags: List[int] = []
    interp: Optional[str] = None
    for i in range(phnum):
        p_type, p_flags, p_offset, _p_vaddr, _p_paddr, p_filesz, _p_memsz, _p_align = (
            struct.unpack_from("<IIQQQQQQ", data, phoff + i * phentsize)
        )
        if p_type == 0x6474E551:  # PT_GNU_STACK
            gnu_stack_flags.append(p_flags)
        elif p_type == 3:  # PT_INTERP
            raw_interp = data[p_offset : p_offset + p_filesz]
            interp = raw_interp.split(b"\x00", 1)[0].decode("ascii", errors="replace")

    if shentsize != 64 or shnum == 0:
        raise ValueError("missing or unsupported ELF section header table in %s" % name)
    if shoff + shentsize * shnum > len(data):
        raise ValueError("truncated ELF section header table in %s" % name)
    sections = [
        struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize) for i in range(shnum)
    ]

    def section_bytes(sec: Tuple[int, ...]) -> bytes:
        start, length = sec[4], sec[5]
        if start + length > len(data):
            raise ValueError("truncated ELF section in %s" % name)
        return data[start : start + length]

    def read_cstr(table: bytes, pos: int) -> str:
        if pos >= len(table):
            raise ValueError("invalid ELF string offset in %s" % name)
        end = table.find(b"\x00", pos)
        if end < 0:
            raise ValueError("unterminated ELF string in %s" % name)
        return table[pos:end].decode("ascii", errors="replace")

    needed: List[str] = []
    soname: Optional[str] = None
    rpaths: List[str] = []
    runpaths: List[str] = []
    dt_flags = 0
    dt_flags_1 = 0
    verneed: Dict[str, List[str]] = {}
    all_versions: Set[str] = set()

    for sec in sections:
        sh_type = sec[1]
        if sh_type not in (6, 0x6FFFFFFE):  # SHT_DYNAMIC, SHT_GNU_verneed
            continue
        strtab = section_bytes(sections[sec[6]])
        block = section_bytes(sec)
        if sh_type == 6:
            for pos in range(0, len(block) - 15, 16):
                tag, val = struct.unpack_from("<qQ", block, pos)
                if tag == 0:
                    break
                if tag == 1:  # DT_NEEDED
                    needed.append(read_cstr(strtab, val))
                elif tag == 14:  # DT_SONAME
                    soname = read_cstr(strtab, val)
                elif tag == 15:  # DT_RPATH
                    rpaths.extend([p for p in read_cstr(strtab, val).split(":") if p])
                elif tag == 29:  # DT_RUNPATH
                    runpaths.extend([p for p in read_cstr(strtab, val).split(":") if p])
                elif tag == 30:  # DT_FLAGS
                    dt_flags = val
                elif tag == 0x6FFFFFFB:  # DT_FLAGS_1
                    dt_flags_1 = val
        else:
            pos = 0
            visited: Set[int] = set()
            while pos < len(block):
                if pos in visited:
                    raise ValueError("cyclic SHT_GNU_verneed in %s" % name)
                visited.add(pos)
                vn_version, vn_cnt, vn_file, vn_aux, vn_next = struct.unpack_from(
                    "<HHIII", block, pos
                )
                if vn_version != 1:
                    raise ValueError("unsupported verneed version %d in %s" % (vn_version, name))
                lib_name = read_cstr(strtab, vn_file)
                lib_vers = verneed.setdefault(lib_name, [])
                cursor = pos + vn_aux
                for _ in range(vn_cnt):
                    _vna_hash, _vna_flags, _vna_other, vna_name, vna_next = struct.unpack_from(
                        "<IHHII", block, cursor
                    )
                    ver_str = read_cstr(strtab, vna_name)
                    lib_vers.append(ver_str)
                    all_versions.add(ver_str)
                    if vna_next == 0:
                        break
                    cursor += vna_next
                if vn_next == 0:
                    break
                pos += vn_next

    exceeds_el8: List[str] = []
    for req in sorted(all_versions):
        for ns, limit in EL8_FLOOR.items():
            prefix = ns + "_"
            if req.startswith(prefix):
                suffix = req[len(prefix) :]
                if re.fullmatch(r"\d+(\.\d+)+", suffix):
                    if tuple(int(x) for x in suffix.split(".")) > limit:
                        exceeds_el8.append(req)

    return {
        "e_type": e_type,
        "size": len(data),
        "interp": interp,
        "gnu_stack_flags": gnu_stack_flags,
        "stack_executable": any(bool(f & 1) for f in gnu_stack_flags),
        "soname": soname,
        "needed": sorted(needed),
        "rpath": rpaths,
        "runpath": runpaths,
        "bind_now": bool((dt_flags & 0x8) or (dt_flags_1 & 0x1)),
        "verneed": {k: sorted(set(v)) for k, v in sorted(verneed.items())},
        "exceeds_el8_floor": exceeds_el8,
    }


def parse_elf64(path: Path) -> Dict[str, Any]:
    return parse_elf64_bytes(path.read_bytes(), path.name)


def parse_intxlnk_bytes(raw: bytes, name: str = "<memory>") -> Dict[str, Any]:
    """Parse a 44-byte WSL1/Windows Interix IntxLNK\\x01 UTF-16LE symlink stub."""
    ensure(len(raw) == INTXLNK_SIZE, "%s expected %d bytes, got %d" % (name, INTXLNK_SIZE, len(raw)))
    ensure(raw[:8] == INTXLNK_MAGIC, "%s missing IntxLNK\\x01 header" % name)
    payload = raw[8:]
    ensure(len(payload) % 2 == 0, "%s UTF-16LE payload odd length" % name)
    target = payload.decode("utf-16-le")
    ensure("\x00" not in target, "%s IntxLNK target contains NUL byte" % name)
    ensure("/" not in target and "\\" not in target and ".." not in target,
           "%s IntxLNK target escapes directory: %r" % (name, target))
    return {
        "name": name,
        "size": len(raw),
        "sha256": sha256_bytes(raw),
        "magic_hex": raw[:8].hex(),
        "target": target,
    }


def parse_intxlnk(path: Path) -> Dict[str, Any]:
    return parse_intxlnk_bytes(path.read_bytes(), path.name)


def verify_original_59_files(octool_linux_dir: Path, inventory: Dict[str, Any]) -> Dict[str, Any]:
    """Verify all 59 files in octool-linux/ match r8-linux-inventory.json byte-for-byte."""
    ensure(octool_linux_dir.is_dir(), "octool-linux directory not found: %s" % octool_linux_dir)
    expected_hashes: Dict[str, str] = inventory["package"]["new_sha256"]
    ensure(len(expected_hashes) == 59, "inventory expected 59 files, found %d" % len(expected_hashes))

    actual_files = {
        p.relative_to(octool_linux_dir).as_posix(): p
        for p in sorted(octool_linux_dir.rglob("*"))
        if p.is_file()
    }
    missing = sorted(set(expected_hashes.keys()) - set(actual_files.keys()))
    extra = sorted(set(actual_files.keys()) - set(expected_hashes.keys()))
    ensure(not missing and not extra,
           "octool-linux file set mismatch: missing=%r extra=%r" % (missing, extra))

    mismatches: List[Dict[str, str]] = []
    total_bytes = 0
    for rel, expected_sha in sorted(expected_hashes.items()):
        p = actual_files[rel]
        total_bytes += p.stat().st_size
        actual_sha = sha256_file(p)
        if actual_sha != expected_sha:
            mismatches.append({"file": rel, "expected": expected_sha, "actual": actual_sha})
    ensure(not mismatches, "SHA-256 mismatch in octool-linux/: %r" % mismatches)

    # Read-only check of original octool ELF header and 3 .ko presence (never executed/loaded).
    octool_elf = parse_elf64(octool_linux_dir / "octool")
    expected_needed = sorted(inventory["program"]["new"]["needed"])
    ensure(octool_elf["needed"] == expected_needed, "octool DT_NEEDED diverged from inventory")
    ensure("libbluetooth.so.3" in octool_elf["needed"], "libbluetooth.so.3 missing from octool DT_NEEDED")
    ensure(octool_elf["gnu_stack_flags"] == [7],
           "expected original octool PT_GNU_STACK=[7] (RWE), got %r" % octool_elf["gnu_stack_flags"])
    ensure(octool_elf["bind_now"], "expected original octool DF_BIND_NOW / DF_1_NOW")
    ensure(not octool_elf["rpath"] and not octool_elf["runpath"],
           "expected original octool to have zero RPATH/RUNPATH")
    for kmod in ORIGINAL_KMODS:
        ensure(kmod in actual_files, "missing original kmod: %s" % kmod)

    return {
        "status": "PASS",
        "files_verified": len(expected_hashes),
        "mismatches": 0,
        "total_bytes": total_bytes,
        "original_octool_elf": {
            "sha256": expected_hashes["octool"],
            "size": octool_elf["size"],
            "needed_count": len(octool_elf["needed"]),
            "gnu_stack_flags": octool_elf["gnu_stack_flags"],
            "bind_now": octool_elf["bind_now"],
            "interp": octool_elf["interp"],
        },
        "original_kmods_verified_readonly": list(ORIGINAL_KMODS),
    }


def verify_mylib_52_files(octool_linux_dir: Path, inventory: Dict[str, Any]) -> Dict[str, Any]:
    """Audit all 50 ELFs + 2 IntxLNK stubs in octool-linux/mylib/ without modifying anything."""
    mylib_dir = octool_linux_dir / "mylib"
    ensure(mylib_dir.is_dir(), "mylib directory not found: %s" % mylib_dir)

    entries = sorted(p for p in mylib_dir.iterdir() if p.is_file())
    ensure(len(entries) == 52, "expected 52 files in mylib/, got %d" % len(entries))

    elf_records: Dict[str, Dict[str, Any]] = {}
    link_records: Dict[str, Dict[str, Any]] = {}
    rwe_elfs: List[str] = []
    glibc_private_users: List[str] = []
    exceeds_el8_elfs: List[str] = []
    runpath_elfs: Dict[str, List[str]] = {}

    for p in entries:
        head = p.read_bytes()[:8]
        if head.startswith(b"\x7fELF"):
            info = parse_elf64(p)
            ensure(info["e_type"] == 3, "%s expected ET_DYN (3), got %d" % (p.name, info["e_type"]))
            ensure(info["gnu_stack_flags"] == [6] and not info["stack_executable"],
                   "%s unexpected PT_GNU_STACK: %r" % (p.name, info["gnu_stack_flags"]))
            if info["stack_executable"]:
                rwe_elfs.append(p.name)
            if "GLIBC_PRIVATE" in info["verneed"].get("ld-linux-x86-64.so.2", []):
                glibc_private_users.append(p.name)
            if info["exceeds_el8_floor"]:
                exceeds_el8_elfs.append(p.name)
            if info["rpath"] or info["runpath"]:
                runpath_elfs[p.name] = info["rpath"] + info["runpath"]
            elf_records[p.name] = info
        elif head == INTXLNK_MAGIC:
            link_records[p.name] = parse_intxlnk(p)
        else:
            raise AssertionError("unexpected non-ELF/non-IntxLNK file in mylib/: %s" % p.name)

    ensure(len(elf_records) == 50, "expected 50 ELF files in mylib/, got %d" % len(elf_records))
    ensure(len(link_records) == 2, "expected 2 IntxLNK files in mylib/, got %d" % len(link_records))
    ensure(not rwe_elfs, "unexpected executable stack in mylib ELFs: %r" % rwe_elfs)

    for link_name, expected_target in EXPECTED_HWLOC_LINKS.items():
        ensure(link_name in link_records, "missing IntxLNK record: %s" % link_name)
        rec = link_records[link_name]
        ensure(rec["target"] == expected_target,
               "%s target mismatch: %r != %r" % (link_name, rec["target"], expected_target))
        ensure(rec["sha256"] == EXPECTED_HWLOC_STUB_SHA256,
               "%s SHA-256 mismatch: %s" % (link_name, rec["sha256"]))
        ensure(expected_target in elf_records, "IntxLNK target not an ELF: %s" % expected_target)

    hwloc_info = elf_records["libhwloc.so.15.6.2"]
    ensure(hwloc_info["soname"] == "libhwloc.so.15",
           "libhwloc.so.15.6.2 unexpected SONAME: %r" % hwloc_info["soname"])

    # Map SONAME/filename -> actual ELF filename inside mylib (including restored libhwloc symlinks).
    name_to_elf: Dict[str, str] = {name: name for name in elf_records}
    for link_name, rec in link_records.items():
        name_to_elf[link_name] = rec["target"]
    for name, info in elf_records.items():
        if info["soname"] and info["soname"] not in name_to_elf:
            name_to_elf[info["soname"]] = name

    octool_needed = sorted(inventory["program"]["new"]["needed"])
    absent_from_mylib = sorted(n for n in octool_needed if n not in name_to_elf)
    expected_absent = sorted(inventory["package"]["libraries"]["needed_names_absent_from_mylib"])
    ensure(absent_from_mylib == expected_absent,
           "absent direct deps mismatch: actual=%r expected=%r" % (absent_from_mylib, expected_absent))
    ensure(len(absent_from_mylib) == 11 and "libbluetooth.so.3" in absent_from_mylib,
           "expected 11 absent direct deps including libbluetooth.so.3")

    direct_elfs = sorted({name_to_elf[n] for n in octool_needed if n in name_to_elf})
    ensure(len(direct_elfs) == 35, "expected 35 direct mylib ELFs, got %d" % len(direct_elfs))

    # BFS transitive closure starting from the 35 direct ELFs.
    reachable: Set[str] = set(direct_elfs)
    external_from_reachable: Set[str] = set()
    queue: deque = deque(direct_elfs)
    while queue:
        cur = queue.popleft()
        for dep in elf_records[cur]["needed"]:
            if dep in name_to_elf:
                nxt = name_to_elf[dep]
                if nxt not in reachable:
                    reachable.add(nxt)
                    queue.append(nxt)
            else:
                external_from_reachable.add(dep)

    indirect_elfs = sorted(reachable - set(direct_elfs))
    unused_elfs = sorted(set(elf_records.keys()) - reachable)
    ensure(len(indirect_elfs) == 12, "expected 12 indirect mylib ELFs, got %d" % len(indirect_elfs))
    ensure(tuple(unused_elfs) == EXPECTED_UNUSED_OPENCV,
           "expected exactly the 3 unused OpenCV 4.14 ELFs, got %r" % unused_elfs)
    ensure(external_from_reachable == {"ld-linux-x86-64.so.2"},
           "expected reachable mylib closure to depend externally only on ld-linux-x86-64.so.2, got %r"
           % sorted(external_from_reachable))

    # Verify unused OpenCV dead-weight properties (dev RUNPATH & byte size).
    unused_bytes = sum(elf_records[n]["size"] for n in unused_elfs)
    for cv in EXPECTED_UNUSED_OPENCV:
        ensure(any("opencv2/lib" in p for p in elf_records[cv]["runpath"]),
               "expected developer opencv2/lib RUNPATH on unused %s" % cv)

    ensure(sorted(glibc_private_users) == ["libc.so.6", "libm.so.6"],
           "expected GLIBC_PRIVATE coupling on libc.so.6 & libm.so.6, got %r" % glibc_private_users)

    return {
        "status": "PASS",
        "total_files": 52,
        "elf_count": len(elf_records),
        "rwe_stack_count": len(rwe_elfs),
        "intxlnk_records": link_records,
        "direct_elf_count": len(direct_elfs),
        "indirect_elf_count": len(indirect_elfs),
        "unused_opencv_elfs": {
            "files": unused_elfs,
            "total_bytes": unused_bytes,
            "runpaths": {n: elf_records[n]["runpath"] for n in unused_elfs},
            "note": "0 DT_NEEDED refs from octool; preserved unmodified in 50-ELF reuse manifest, excluded from non-glibc compat view",
        },
        "absent_direct_deps": absent_from_mylib,
        "reachable_external_closure_only": sorted(external_from_reachable),
        "glibc_private_coupled_elfs": sorted(glibc_private_users),
        "exceeds_el8_floor_count": len(exceeds_el8_elfs),
        "exceeds_el8_floor_elfs": sorted(exceeds_el8_elfs),
        "elf_details": {
            name: {
                "soname": info["soname"],
                "gnu_stack_flags": info["gnu_stack_flags"],
                "needed": info["needed"],
                "runpath": info["runpath"],
            }
            for name, info in sorted(elf_records.items())
        },
    }


def parse_policy_xml(xml_bytes: bytes) -> Dict[str, Any]:
    """Parse a PolicyKit .policy XML document into a canonical dict."""
    root = ET.fromstring(xml_bytes)
    ensure(root.tag == "policyconfig", "unexpected XML root tag: %s" % root.tag)
    actions = root.findall("action")
    ensure(len(actions) == 1, "expected exactly 1 <action>, found %d" % len(actions))
    action = actions[0]
    action_id = action.attrib.get("id", "")
    ensure(bool(action_id), "missing action id attribute")
    defaults = {}
    for key in ("allow_any", "allow_inactive", "allow_active"):
        node = action.find("defaults/" + key)
        defaults[key] = node.text.strip() if (node is not None and node.text) else None
    annotations = {}
    for ann in action.findall("annotate"):
        k = ann.attrib.get("key")
        ensure(bool(k), "annotate element missing key")
        annotations[k] = ann.text.strip() if ann.text else ""
    return {
        "action_id": action_id,
        "vendor": (root.findtext("vendor") or "").strip(),
        "description": (action.findtext("description") or "").strip(),
        "message": (action.findtext("message") or "").strip(),
        "defaults": defaults,
        "annotations": annotations,
    }


def validate_qt_policy_bytes(qt_bytes: bytes, inventory: Dict[str, Any]) -> Dict[str, Any]:
    qt_sha = sha256_bytes(qt_bytes)
    inv_qt_sha = inventory["package"]["new_sha256"]["com.octool.qt.policy"]
    ensure(len(qt_bytes) == EXPECTED_QT_POLICY_SIZE,
           "com.octool.qt.policy size mismatch: %d != %d" % (len(qt_bytes), EXPECTED_QT_POLICY_SIZE))
    ensure(qt_sha == EXPECTED_QT_POLICY_SHA256 == inv_qt_sha,
           "com.octool.qt.policy SHA-256 tampered: %s != %s" % (qt_sha, EXPECTED_QT_POLICY_SHA256))

    qt_parsed = parse_policy_xml(qt_bytes)
    ensure(qt_parsed["action_id"] == EXPECTED_QT_POLICY_ACTION,
           "unexpected qt policy action id: %r" % qt_parsed["action_id"])
    ensure(qt_parsed["defaults"] == {
        "allow_any": "auth_admin_keep",
        "allow_inactive": "auth_admin_keep",
        "allow_active": "auth_admin_keep",
    }, "unexpected qt policy defaults: %r" % qt_parsed["defaults"])
    ensure(qt_parsed["annotations"] == {
        "org.freedesktop.policykit.exec.path": EXPECTED_QT_POLICY_EXEC_PATH,
        "org.freedesktop.policykit.exec.allow_gui": "true",
    }, "unexpected qt policy annotations: %r" % qt_parsed["annotations"])
    ensure(qt_parsed["action_id"] == inventory["package"]["policy"]["action"],
           "qt policy action disagrees with inventory")
    ensure(qt_parsed["annotations"] == inventory["package"]["policy"]["annotations"],
           "qt policy annotations disagree with inventory")
    return {"size": len(qt_bytes), "sha256": qt_sha, "parsed": qt_parsed}


def verify_policies(
    qt_policy_path: Path,
    hwio_policy_path: Optional[Path],
    inventory: Dict[str, Any],
) -> Dict[str, Any]:
    """Strictly verify original com.octool.qt.policy alongside repo's com.octool.hwio.policy."""
    ensure(qt_policy_path.is_file(), "com.octool.qt.policy not found: %s" % qt_policy_path)
    qt_validated = validate_qt_policy_bytes(qt_policy_path.read_bytes(), inventory)

    hwio_result: Optional[Dict[str, Any]] = None
    if hwio_policy_path is not None:
        ensure(hwio_policy_path.is_file(), "com.octool.hwio.policy not found: %s" % hwio_policy_path)
        hwio_bytes = hwio_policy_path.read_bytes()
        hwio_parsed = parse_policy_xml(hwio_bytes)
        ensure(hwio_parsed["action_id"] == EXPECTED_HWIO_POLICY_ACTION,
               "unexpected hwio policy action id: %r" % hwio_parsed["action_id"])
        ensure(hwio_parsed["defaults"] == {
            "allow_any": "auth_admin",
            "allow_inactive": "auth_admin",
            "allow_active": "auth_admin",
        }, "unexpected hwio policy defaults: %r" % hwio_parsed["defaults"])
        ensure(hwio_parsed["annotations"] == {
            "org.freedesktop.policykit.exec.path": EXPECTED_HWIO_POLICY_EXEC_PATH,
        }, "unexpected hwio policy annotations (allow_gui must be absent): %r" % hwio_parsed["annotations"])
        hwio_result = {
            "path": hwio_policy_path.as_posix(),
            "sha256": sha256_bytes(hwio_bytes),
            "parsed": hwio_parsed,
        }

    return {
        "status": "PASS",
        "com_octool_qt_policy": {
            "path": qt_policy_path.as_posix(),
            **qt_validated,
        },
        "com_octool_hwio_policy": hwio_result,
    }


def evaluate_policy_path_binding(
    policy: Dict[str, Any],
    requested_path: str,
    cwd: str = "/tmp/dev",
    symlink_map: Optional[Dict[str, str]] = None,
) -> Dict[str, Any]:
    """Simulate pkexec canonical path matching against a parsed PolicyKit policy."""
    canonical = requested_path
    if not canonical.startswith("/"):
        canonical = posixpath.join(cwd, canonical)
    canonical = posixpath.normpath(canonical)
    if symlink_map and canonical in symlink_map:
        canonical = posixpath.normpath(symlink_map[canonical])
    expected_exec = policy["annotations"].get("org.freedesktop.policykit.exec.path")
    matched = canonical == expected_exec
    allow_gui = matched and (policy["annotations"].get("org.freedesktop.policykit.exec.allow_gui") == "true")
    preserved_env = ["DISPLAY", "XAUTHORITY"] if allow_gui else []
    return {
        "requested": requested_path,
        "canonical": canonical,
        "matched_action": policy["action_id"] if matched else None,
        "allow_gui": allow_gui,
        "preserved_env": preserved_env,
    }


class SpyHardwareBackend:
    """In-memory spy backend proving 0 hardware operations occur on refusal/cancel/timeout."""

    def __init__(self) -> None:
        self.counts = {
            "msr_read": 0,
            "msr_write": 0,
            "mmio_read": 0,
            "mmio_write": 0,
            "pci_read": 0,
            "pci_write": 0,
            "ec_read": 0,
            "ec_write": 0,
            "i2c_read": 0,
            "i2c_write": 0,
            "cpuid": 0,
            "ioctl_open_mmap": 0,
        }

    @property
    def total_ops(self) -> int:
        return sum(self.counts.values())

    def record(self, kind: str) -> None:
        self.counts[kind] += 1


class MockHardwareAccess:
    """Mirrors gui/access.cpp + gui/platform/linux_helper.cpp authorization gate."""

    def __init__(self, spy: SpyHardwareBackend, policy: Dict[str, Any]) -> None:
        self.spy = spy
        self.policy = policy
        self.authorized = False
        self.pkexec_invocations = 0
        self.last_error = 0
        self.backend_state = "offline_only"

    def authorize_via_mock_pkexec(
        self,
        exec_path: str,
        mode: str,
        *,
        timeout_s: float = 1.0,
        sleep_s: float = 0.0,
        base_env: Optional[Dict[str, str]] = None,
    ) -> Dict[str, Any]:
        self.pkexec_invocations += 1
        binding = evaluate_policy_path_binding(self.policy, exec_path)
        env = dict(os.environ)
        env.pop("DISPLAY", None)
        env.pop("XAUTHORITY", None)
        if base_env:
            for k in binding["preserved_env"]:
                if k in base_env:
                    env[k] = base_env[k]
        env["R85_MOCK_PKEXEC_MODE"] = mode
        env["R85_MOCK_PKEXEC_SLEEP"] = str(sleep_s)
        env["PYTHONDONTWRITEBYTECODE"] = "1"

        if not binding["matched_action"] and mode == "allow_helper":
            # Reject non-canonical path before ever granting allow_gui or policy match.
            self.last_error = -errno.EACCES
            return {"error": self.last_error, "binding": binding, "returncode": 127}

        proc = subprocess.Popen(
            [sys.executable, "-B", "-c", MOCK_PKEXEC_PY, exec_path],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        if mode == "allow_helper":
            try:
                assert proc.stdout is not None and proc.stdin is not None
                hello_line = proc.stdout.readline()
                ensure(bool(hello_line), "mock helper failed to emit Hello frame")
                hello = json.loads(hello_line)
                ensure(hello.get("op") == "Hello" and hello.get("error") == 0,
                       "bad Hello response: %r" % hello)
                self.authorized = True
                self.last_error = 0
                self.backend_state = "authorized_helper"
                # Perform one bounded read-only CPUID probe via helper.
                proc.stdin.write(json.dumps({"op": "Cpuid", "cpu": 0, "leaf": 0}) + "\n")
                proc.stdin.flush()
                cpuid_resp = json.loads(proc.stdout.readline())
                ensure(cpuid_resp.get("error") == 0 and len(cpuid_resp.get("words", [])) == 4,
                       "bad CPUID response: %r" % cpuid_resp)
                self.spy.record("cpuid")
                # Close stdin (socket EOF equivalent) and assert clean exit within 5s.
                proc.stdin.close()
                rc = proc.wait(timeout=5.0)
                ensure(rc == 0, "mock helper did not exit cleanly on EOF: rc=%d" % rc)
                return {
                    "error": 0,
                    "binding": binding,
                    "hello": hello,
                    "cpuid": cpuid_resp,
                    "helper_exit_on_eof": rc,
                }
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=5.0)
        else:
            timed_out = False
            try:
                _out, _err = proc.communicate(timeout=timeout_s)
                rc = proc.returncode
            except subprocess.TimeoutExpired:
                timed_out = True
                proc.terminate()
                try:
                    proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=2.0)
                rc = proc.returncode
            ensure(proc.poll() is not None, "child mock pkexec was not reaped cleanly")
            if timed_out:
                err_code = -errno.ETIMEDOUT
            elif rc == 126:
                err_code = -errno.ECANCELED
            elif rc == 127:
                err_code = -errno.EACCES
            else:
                err_code = -errno.EPERM
            self.last_error = err_code
            # Previous connection state remains unchanged (still offline_only).
            return {
                "error": err_code,
                "returncode": rc,
                "timed_out": timed_out,
                "binding": binding,
                "child_reaped": proc.poll() is not None,
            }

    def request_device_op(self, kind: str) -> int:
        if not self.authorized:
            return -errno.EACCES
        self.spy.record(kind)
        return 0


def snapshot_host_lib_dirs() -> Dict[str, List[str]]:
    """Snapshot host /lib and /lib/x86_64-linux-gnu on Linux to assert zero mutation."""
    if os.name != "posix":
        return {}
    snap: Dict[str, List[str]] = {}
    for d in ("/lib", "/lib/x86_64-linux-gnu"):
        p = Path(d)
        if p.is_dir():
            snap[d] = sorted(entry.name for entry in p.iterdir())
    return snap


def validate_safe_output_dir(target: Path, repo_root: Path, octool_linux_dir: Path) -> Path:
    """Ensure caller-provided staging/work dir never touches system libs or tracked source."""
    resolved = target.resolve()
    ensure(resolved != resolved.parent, "refusing filesystem root as output dir: %s" % resolved)
    ensure(not is_relative_to(resolved, octool_linux_dir),
           "refusing to write inside read-only octool-linux/: %s" % resolved)
    if os.name == "posix":
        forbidden_roots = ("/lib", "/lib64", "/usr", "/etc", "/bin", "/sbin", "/boot", "/opt/octool")
        for bad in forbidden_roots:
            bp = Path(bad)
            if resolved == bp or (bp.exists() and is_relative_to(resolved, bp)):
                raise AssertionError("refusing to write into system path: %s" % resolved)
    if is_relative_to(resolved, repo_root):
        ensure(is_relative_to(resolved, repo_root / ".tmp-codex"),
               "writes inside repo root must live under .tmp-codex/: %s" % resolved)
    return resolved


def build_private_stage(
    stage_root: Path,
    repo_root: Path,
    octool_linux_dir: Path,
    inventory: Dict[str, Any],
) -> Dict[str, Any]:
    """Build isolated private Linux staging tree reusing unmodified 50 ELFs + 2 restored symlinks + policy."""
    stage_root = validate_safe_output_dir(stage_root, repo_root, octool_linux_dir)
    host_before = snapshot_host_lib_dirs()

    mylib_src = octool_linux_dir / "mylib"
    mylib_dst = stage_root / "opt" / "octool" / "mylib"
    nonglibc_dst = stage_root / "opt" / "octool" / "mylib-nonglibc"
    polkit_dst = stage_root / "usr" / "share" / "polkit-1" / "actions"
    bin_dst = stage_root / "usr" / "bin"

    for d in (mylib_dst, nonglibc_dst, polkit_dst, bin_dst):
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True, exist_ok=True)

    expected_hashes = inventory["package"]["new_sha256"]
    copied_elfs: Dict[str, str] = {}
    for p in sorted(mylib_src.iterdir()):
        if not p.is_file():
            continue
        if p.name in EXPECTED_HWLOC_LINKS:
            continue  # Never copy 44-byte IntxLNK stub into staged mylib.
        dst = mylib_dst / p.name
        shutil.copy2(p, dst)
        if os.name == "posix":
            dst.chmod(0o644)
        digest = sha256_file(dst)
        ensure(digest == expected_hashes["mylib/" + p.name],
               "staged ELF SHA-256 mismatch for %s" % p.name)
        copied_elfs[p.name] = digest

    ensure(len(copied_elfs) == 50, "expected 50 copied ELFs in stage, got %d" % len(copied_elfs))

    # Restore libhwloc.so & libhwloc.so.15 as real POSIX symlinks on Linux (or try on Windows).
    symlink_status: Dict[str, Dict[str, Any]] = {}
    symlinks_created = True
    posix_symlinks_verified = os.name == "posix"
    for link_name, target_name in EXPECTED_HWLOC_LINKS.items():
        link_path = mylib_dst / link_name
        if os.name == "posix":
            os.symlink(target_name, link_path)
            ensure(link_path.is_symlink(), "expected POSIX symlink at %s" % link_path)
            actual_target = os.readlink(link_path)
            ensure(actual_target == target_name,
                   "symlink target mismatch: %r != %r" % (actual_target, target_name))
            resolved = link_path.resolve()
            ensure(resolved.parent == mylib_dst.resolve() and resolved.name == target_name,
                   "symlink escaped staged mylib: %s -> %s" % (link_path, resolved))
            ensure(resolved.read_bytes()[:4] == b"\x7fELF", "restored symlink does not target ELF")
            symlink_status[link_name] = {
                "mode": "posix_symlink",
                "target": actual_target,
                "resolved_inside_mylib": True,
                "target_is_elf": True,
            }
        else:
            try:
                os.symlink(target_name, link_path)
                symlink_status[link_name] = {
                    "mode": "windows_symlink",
                    "target": os.readlink(link_path),
                    "resolved_inside_mylib": link_path.resolve().parent == mylib_dst.resolve(),
                    "target_is_elf": link_path.resolve().read_bytes()[:4] == b"\x7fELF",
                }
            except OSError as exc:
                symlinks_created = False
                symlink_status[link_name] = {
                    "mode": "windows_manifest_only_no_symlink_privilege",
                    "target": target_name,
                    "os_error": str(exc),
                    "raw_intxlnk_copied": False,
                }

    # Build non-glibc view (excluding core C/C++ runtime & 3 dead-weight OpenCV ELFs) so host
    # ld-linux-x86-64.so.2 on newer distros (e.g., Ubuntu 24.04 glibc 2.39) never collides with
    # Ubuntu 22.04 libc.so.6 GLIBC_PRIVATE.
    excluded_from_nonglibc = set(CORE_GLIBC_RUNTIME_LIBS) | set(EXPECTED_UNUSED_OPENCV)
    nonglibc_entries: List[str] = []
    for elf_name in sorted(copied_elfs):
        if elf_name in excluded_from_nonglibc:
            continue
        dst = nonglibc_dst / elf_name
        if os.name == "posix":
            os.symlink("../mylib/" + elf_name, dst)
        else:
            shutil.copy2(mylib_dst / elf_name, dst)
        nonglibc_entries.append(elf_name)
    for link_name, target_name in EXPECTED_HWLOC_LINKS.items():
        dst = nonglibc_dst / link_name
        if os.name == "posix":
            os.symlink("../mylib/" + target_name, dst)
            nonglibc_entries.append(link_name)
        elif symlinks_created:
            os.symlink(target_name, dst)
            nonglibc_entries.append(link_name)

    # Copy unmodified com.octool.qt.policy.
    qt_policy_dst = polkit_dst / "com.octool.qt.policy"
    shutil.copy2(octool_linux_dir / "com.octool.qt.policy", qt_policy_dst)
    if os.name == "posix":
        qt_policy_dst.chmod(0o644)
    qt_policy_sha = sha256_file(qt_policy_dst)
    ensure(qt_policy_sha == EXPECTED_QT_POLICY_SHA256,
           "staged com.octool.qt.policy SHA-256 mismatch")

    # Copy repo com.octool.hwio.policy & launcher if present in repo_root.
    hwio_policy_src = repo_root / "port" / "packaging" / "com.octool.hwio.policy"
    hwio_policy_sha = None
    if hwio_policy_src.is_file():
        hwio_policy_dst = polkit_dst / "com.octool.hwio.policy"
        shutil.copy2(hwio_policy_src, hwio_policy_dst)
        if os.name == "posix":
            hwio_policy_dst.chmod(0o644)
        hwio_policy_sha = sha256_file(hwio_policy_dst)

    launcher_src = repo_root / "port" / "runtime" / "octool"
    launcher_sha = None
    if launcher_src.is_file():
        launcher_dst = bin_dst / "octool"
        launcher_data = launcher_src.read_bytes().replace(b"\r\n", b"\n")
        launcher_dst.write_bytes(launcher_data)
        if os.name == "posix":
            launcher_dst.chmod(0o755)
        launcher_sha = sha256_bytes(launcher_data)

    # Assert zero raw IntxLNK stubs exist anywhere in staged opt/octool.
    for staged_file in (stage_root / "opt" / "octool").rglob("*"):
        if staged_file.is_file() and not staged_file.is_symlink():
            ensure(not staged_file.read_bytes().startswith(INTXLNK_MAGIC),
                   "raw IntxLNK stub leaked into stage: %s" % staged_file)

    manifest = {
        "schema": 1,
        "platform": sys.platform,
        "os_name": os.name,
        "mylib_elf_count": len(copied_elfs),
        "mylib_elfs_sha256": copied_elfs,
        "restored_libhwloc_links": symlink_status,
        "nonglibc_view_count": len(nonglibc_entries),
        "nonglibc_excluded_core_runtime": list(CORE_GLIBC_RUNTIME_LIBS),
        "nonglibc_excluded_unused_opencv": list(EXPECTED_UNUSED_OPENCV),
        "com_octool_qt_policy_sha256": qt_policy_sha,
        "com_octool_hwio_policy_sha256": hwio_policy_sha,
        "launcher_sha256": launcher_sha,
    }
    manifest_path = stage_root / "opt" / "octool" / "manifest-r85.json"
    manifest_path.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    host_after = snapshot_host_lib_dirs()
    ensure(host_before == host_after, "host /lib directory mutated during staging!")

    return {
        "status": "PASS",
        "stage_root": stage_root.as_posix(),
        "manifest": manifest_path.as_posix(),
        "mylib_elf_count": len(copied_elfs),
        "symlinks_created": symlinks_created,
        "posix_symlinks_verified": posix_symlinks_verified,
        "restored_libhwloc_links": symlink_status,
        "nonglibc_view_count": len(nonglibc_entries),
        "host_lib_unchanged": host_before == host_after,
    }


def linux_runtime_loader_audit(
    stage_root: Optional[Path],
    octool_linux_dir: Path,
    absent_direct_deps: Sequence[str],
) -> Dict[str, Any]:
    """On Linux, verify real readelf/ldd/ldconfig against staged mylib and Ubuntu runtime."""
    if os.name != "posix":
        return {"ran": False, "reason": "non-POSIX host (%s)" % sys.platform}

    result: Dict[str, Any] = {"ran": True}

    # 1. ldconfig -p audit of the 11 absent direct dependencies on the real Linux guest.
    ldconfig_bin = shutil.which("ldconfig") or ("/sbin/ldconfig" if Path("/sbin/ldconfig").exists() else None)
    if ldconfig_bin:
        proc = subprocess.run([ldconfig_bin, "-p"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ensure(proc.returncode == 0, "ldconfig -p failed: %s" % proc.stderr)
        present_map: Dict[str, Optional[str]] = {}
        for dep in absent_direct_deps:
            found_path = None
            for line in proc.stdout.splitlines():
                stripped = line.strip()
                if stripped.startswith(dep + " ") and "=>" in stripped:
                    found_path = stripped.split("=>", 1)[1].strip()
                    break
            present_map[dep] = found_path
        result["ldconfig_absent_direct_deps"] = present_map
        result["ldconfig_present_count"] = sum(1 for v in present_map.values() if v is not None)
        result["ldconfig_missing_on_guest"] = sorted(k for k, v in present_map.items() if v is None)

    if stage_root is None:
        return result

    mylib_dst = stage_root / "opt" / "octool" / "mylib"
    nonglibc_dst = stage_root / "opt" / "octool" / "mylib-nonglibc"
    hwloc_link = mylib_dst / "libhwloc.so.15"
    ensure(hwloc_link.is_symlink(), "staged libhwloc.so.15 must be a real POSIX symlink on Linux")

    # 2. readelf -d and readelf -l on staged libhwloc.so.15 symlink (plus contrast vs raw IntxLNK).
    readelf_bin = shutil.which("readelf")
    if readelf_bin:
        raw_hwloc_stub = octool_linux_dir / "mylib" / "libhwloc.so.15"
        re_raw = subprocess.run([readelf_bin, "-d", str(raw_hwloc_stub)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ensure(re_raw.returncode != 0,
               "expected readelf -d to reject raw 44-byte IntxLNK stub")
        re_d = subprocess.run([readelf_bin, "-d", str(hwloc_link)],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ensure(re_d.returncode == 0, "readelf -d libhwloc.so.15 failed: %s" % re_d.stderr)
        ensure("[libhwloc.so.15]" in re_d.stdout, "readelf -d missing SONAME libhwloc.so.15")
        re_l = subprocess.run([readelf_bin, "-W", "-l", str(hwloc_link)],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ensure(re_l.returncode == 0, "readelf -l libhwloc.so.15 failed: %s" % re_l.stderr)
        stack_lines = [ln for ln in re_l.stdout.splitlines() if "GNU_STACK" in ln]
        ensure(len(stack_lines) == 1 and "RWE" not in stack_lines[0] and "RW" in stack_lines[0],
               "unexpected GNU_STACK in readelf output: %r" % stack_lines)
        result["readelf_raw_intxlnk_rejected"] = True
        result["readelf_hwloc_soname_verified"] = True
        result["readelf_hwloc_gnu_stack"] = stack_lines[0].strip()

    # 3. ldd on staged libhwloc.so.15 and all 43 non-glibc staged ELFs (0 not found, 0 GLIBC_PRIVATE).
    ldd_bin = shutil.which("ldd")
    if ldd_bin:
        ldd_proc = subprocess.run([ldd_bin, str(hwloc_link)],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        ensure(ldd_proc.returncode == 0, "ldd libhwloc.so.15 failed: %s" % ldd_proc.stderr)
        ensure("not found" not in ldd_proc.stdout, "unresolved dep in libhwloc.so.15: %s" % ldd_proc.stdout)
        result["ldd_hwloc_lines"] = [ln.strip() for ln in ldd_proc.stdout.splitlines() if ln.strip()]

        # Verify every non-glibc staged library resolves cleanly with --library-path nonglibc_dst.
        nonglibc_env = dict(os.environ, LD_LIBRARY_PATH=str(nonglibc_dst))
        nonglibc_checked = 0
        nonglibc_unresolved: Dict[str, List[str]] = {}
        for entry in sorted(nonglibc_dst.iterdir()):
            p = subprocess.run([ldd_bin, str(entry)],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=nonglibc_env)
            ensure(p.returncode == 0, "ldd failed on staged %s: %s" % (entry.name, p.stderr))
            missing_lines = [ln.strip() for ln in p.stdout.splitlines() if "not found" in ln]
            if missing_lines:
                nonglibc_unresolved[entry.name] = missing_lines
            nonglibc_checked += 1
        ensure(not nonglibc_unresolved,
               "unresolved deps in staged mylib-nonglibc/: %r" % nonglibc_unresolved)
        result["ldd_nonglibc_entries_verified"] = nonglibc_checked
        result["ldd_nonglibc_unresolved_count"] = 0

    # 4. Read-only dynamic linker trace on original octool with --library-path <mylib-nonglibc>.
    # LD_TRACE_LOADED_OBJECTS=1 resolves all DT_NEEDED without running main or constructors.
    loader = Path("/lib64/ld-linux-x86-64.so.2")
    orig_octool = octool_linux_dir / "octool"
    if loader.exists() and orig_octool.is_file():
        trace_env = dict(os.environ, LD_TRACE_LOADED_OBJECTS="1")
        trace_proc = subprocess.run(
            [str(loader), "--library-path", str(nonglibc_dst), str(orig_octool)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=trace_env,
        )
        ensure(trace_proc.returncode == 0,
               "ld-linux trace failed (rc=%d): %s" % (trace_proc.returncode, trace_proc.stderr))
        resolved_from_stage: List[str] = []
        resolved_from_host: List[str] = []
        not_found: List[str] = []
        hwloc_resolved_to = None
        for line in trace_proc.stdout.splitlines():
            s = line.strip()
            if "=> not found" in s:
                not_found.append(s.split()[0])
            elif "=>" in s:
                lib_name, rest = [x.strip() for x in s.split("=>", 1)]
                target_path = rest.split()[0]
                if str(nonglibc_dst) in target_path:
                    resolved_from_stage.append(lib_name)
                elif target_path.startswith("/"):
                    resolved_from_host.append(lib_name)
                if lib_name == "libhwloc.so.15":
                    hwloc_resolved_to = target_path
        ensure(hwloc_resolved_to is not None and str(nonglibc_dst) in hwloc_resolved_to,
               "libhwloc.so.15 did not resolve from staged mylib-nonglibc: %r" % hwloc_resolved_to)
        ensure("GLIBC_PRIVATE" not in trace_proc.stderr and "file too short" not in trace_proc.stderr,
               "dynamic linker error in stderr: %s" % trace_proc.stderr)

        # Also check strict --list behavior to document whether DF_BIND_NOW / missing lib aborts with rc=127.
        strict_list = subprocess.run(
            [str(loader), "--library-path", str(nonglibc_dst), "--list", str(orig_octool)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        result["loader_trace_audit"] = {
            "resolved_from_private_stage_count": len(resolved_from_stage),
            "resolved_from_host_count": len(resolved_from_host),
            "hwloc_resolved_to": hwloc_resolved_to,
            "not_found_on_guest": sorted(not_found),
            "libbluetooth_reported_missing": "libbluetooth.so.3" in not_found,
            "strict_list_rc": strict_list.returncode,
            "strict_list_first_error": (strict_list.stderr.strip().splitlines() or [""])[0],
            "glibc_private_error": False,
            "intxlnk_file_too_short_error": False,
        }

    return result


def run_pk01_to_pk08(
    repo_root: Path,
    octool_linux_dir: Path,
    policies: Dict[str, Any],
    mylib_audit: Dict[str, Any],
    stage_root: Optional[Path],
) -> Dict[str, Any]:
    """Execute PK-01..PK-08 offline PolicyKit & loader verification suite."""
    qt_policy = policies["com_octool_qt_policy"]["parsed"]
    hwio_policy = (
        policies["com_octool_hwio_policy"]["parsed"]
        if policies["com_octool_hwio_policy"]
        else None
    )
    results: Dict[str, Any] = {}

    # PK-01: Ordinary-user offline launch (no root, no hardware, no pkexec).
    spy_pk01 = SpyHardwareBackend()
    access_pk01 = MockHardwareAccess(spy_pk01, qt_policy)
    launcher_path = repo_root / "port" / "runtime" / "octool"
    launcher_checks: Dict[str, Any] = {}
    if launcher_path.is_file():
        launcher_text = launcher_path.read_text(encoding="utf-8")
        ensure("--diagnose" in launcher_text, "launcher missing --diagnose path")
        ensure("QT_QPA_PLATFORM=xcb" in launcher_text, "launcher missing xcb default")
        ensure("exit 2" in launcher_text, "launcher missing exit 2 when DISPLAY absent")
        launcher_checks["static_contract"] = True
        if os.name == "posix" and stage_root is not None:
            # Test real POSIX /bin/sh behavior of staged launcher when DISPLAY is absent.
            staged_launcher = stage_root / "usr" / "bin" / "octool"
            clean_env = {k: v for k, v in os.environ.items() if k not in ("DISPLAY", "QT_QPA_PLATFORM")}
            no_disp = subprocess.run(
                ["/bin/sh", str(staged_launcher)],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=clean_env,
            )
            ensure(no_disp.returncode == 2 and "DISPLAY is absent" in no_disp.stderr,
                   "launcher did not exit 2 on absent DISPLAY: rc=%d err=%r" % (no_disp.returncode, no_disp.stderr))
            launcher_checks["posix_absent_display_exit_2"] = True
    ensure(access_pk01.pkexec_invocations == 0 and spy_pk01.total_ops == 0,
           "PK-01 must invoke 0 pkexec and 0 device ops")
    results["PK-01"] = {
        "status": "PASS",
        "title": "Ordinary-user offline launch without root or hardware",
        "euid": os.geteuid() if hasattr(os, "geteuid") else None,
        "pkexec_invocations": access_pk01.pkexec_invocations,
        "device_ops": spy_pk01.total_ops,
        "register_access_tested": False,
        "launcher_checks": launcher_checks,
    }

    # PK-02: Policy load & schema verification (plus real pkaction/polkitd availability note).
    pkaction_bin = shutil.which("pkaction") if os.name == "posix" else None
    results["PK-02"] = {
        "status": "PASS",
        "title": "PolicyKit XML schema & action verification (com.octool.qt.policy + com.octool.hwio.policy)",
        "qt_action_id": qt_policy["action_id"],
        "qt_exec_path": qt_policy["annotations"]["org.freedesktop.policykit.exec.path"],
        "qt_allow_gui": qt_policy["annotations"]["org.freedesktop.policykit.exec.allow_gui"],
        "hwio_action_id": hwio_policy["action_id"] if hwio_policy else None,
        "hwio_exec_path": hwio_policy["annotations"]["org.freedesktop.policykit.exec.path"] if hwio_policy else None,
        "real_polkitd_pkaction_present": bool(pkaction_bin),
        "note": "Offline XML parser verified; real polkitd/pkaction live daemon check runs in CI container (port/ci/helper-smoke.py)",
    }

    # PK-03: Canonical /usr/bin/octool path-binding gate (positive & negative).
    symlink_map = {
        "/tmp/link-to-octool": "/usr/bin/octool",
        "/tmp/link-to-dev": "/tmp/dev/octool",
    }
    cases = [
        ("/usr/bin/octool", True, True),
        ("/tmp/dev/octool", False, False),
        ("./octool", False, False),
        ("/opt/octool/bin/octool-real", False, False),
        ("/usr/bin/../tmp/octool", False, False),
        ("/usr/bin/octool-cli", False, False),
        ("/tmp/link-to-octool", True, True),
        ("/tmp/link-to-dev", False, False),
    ]
    checked_cases = []
    for req_path, expect_match, expect_gui in cases:
        ev = evaluate_policy_path_binding(qt_policy, req_path, cwd="/tmp/dev", symlink_map=symlink_map)
        ensure(bool(ev["matched_action"]) == expect_match,
               "PK-03 path-binding mismatch for %s: %r" % (req_path, ev))
        ensure(ev["allow_gui"] == expect_gui,
               "PK-03 allow_gui mismatch for %s: %r" % (req_path, ev))
        checked_cases.append(ev)
    # Also verify com.octool.hwio.policy rejects /usr/bin/octool and never sets allow_gui.
    if hwio_policy is not None:
        hwio_ok = evaluate_policy_path_binding(hwio_policy, "/opt/octool/bin/octool-hwio-helper")
        hwio_bad = evaluate_policy_path_binding(hwio_policy, "/usr/bin/octool")
        ensure(hwio_ok["matched_action"] == EXPECTED_HWIO_POLICY_ACTION and not hwio_ok["allow_gui"],
               "PK-03 hwio canonical check failed")
        ensure(hwio_bad["matched_action"] is None and not hwio_bad["allow_gui"],
               "PK-03 hwio must reject /usr/bin/octool")
    results["PK-03"] = {
        "status": "PASS",
        "title": "Canonical /usr/bin/octool path-binding positive & negative gate",
        "cases_tested": len(checked_cases),
        "cases": checked_cases,
    }

    # PK-04: Mock PolicyKit DENY (exit 127 -> -EACCES, 0 device operations).
    spy_pk04 = SpyHardwareBackend()
    access_pk04 = MockHardwareAccess(spy_pk04, qt_policy)
    deny_res = access_pk04.authorize_via_mock_pkexec("/usr/bin/octool", "deny")
    ensure(deny_res["error"] == -errno.EACCES and deny_res["returncode"] == 127,
           "PK-04 expected -EACCES (rc=127), got %r" % deny_res)
    for op in ("msr_read", "msr_write", "mmio_read", "mmio_write", "pci_read", "ec_read", "i2c_read"):
        ensure(access_pk04.request_device_op(op) == -errno.EACCES, "PK-04 op %s was not blocked" % op)
    ensure(spy_pk04.total_ops == 0, "PK-04 spy backend must have 0 ops, got %d" % spy_pk04.total_ops)
    ensure(access_pk04.pkexec_invocations == 1, "PK-04 must not auto-retry")
    ensure(access_pk04.backend_state == "offline_only", "PK-04 offline state changed")
    results["PK-04"] = {
        "status": "PASS",
        "title": "Mock PolicyKit DENY (exit 127 -> -EACCES, 0 device ops)",
        "error": deny_res["error"],
        "returncode": deny_res["returncode"],
        "device_ops": spy_pk04.total_ops,
        "pkexec_invocations": access_pk04.pkexec_invocations,
    }

    # PK-05: Mock PolicyKit CANCEL (exit 126 -> -ECANCELED) & TIMEOUT (-ETIMEDOUT), 0 device ops.
    spy_pk05 = SpyHardwareBackend()
    access_pk05 = MockHardwareAccess(spy_pk05, qt_policy)
    cancel_res = access_pk05.authorize_via_mock_pkexec("/usr/bin/octool", "cancel")
    ensure(cancel_res["error"] == -errno.ECANCELED and cancel_res["returncode"] == 126,
           "PK-05 cancel expected -ECANCELED (rc=126), got %r" % cancel_res)
    timeout_res = access_pk05.authorize_via_mock_pkexec(
        "/usr/bin/octool", "deny", timeout_s=0.25, sleep_s=10.0
    )
    ensure(timeout_res["error"] == -errno.ETIMEDOUT and timeout_res["timed_out"] and timeout_res["child_reaped"],
           "PK-05 timeout expected -ETIMEDOUT + clean reap, got %r" % timeout_res)
    for op in ("msr_read", "mmio_write", "pci_write", "ec_write", "i2c_write"):
        ensure(access_pk05.request_device_op(op) == -errno.EACCES, "PK-05 op %s was not blocked" % op)
    ensure(spy_pk05.total_ops == 0, "PK-05 spy backend must have 0 ops, got %d" % spy_pk05.total_ops)
    results["PK-05"] = {
        "status": "PASS",
        "title": "Mock PolicyKit CANCEL (126) & TIMEOUT (-ETIMEDOUT) with clean reap and 0 device ops",
        "cancel_error": cancel_res["error"],
        "cancel_rc": cancel_res["returncode"],
        "timeout_error": timeout_res["error"],
        "timeout_child_reaped": timeout_res["child_reaped"],
        "device_ops": spy_pk05.total_ops,
    }

    # PK-06: Mock PolicyKit ALLOW (canonical path + DISPLAY/XAUTHORITY policy + Hello + EOF exit).
    spy_pk06 = SpyHardwareBackend()
    access_pk06 = MockHardwareAccess(spy_pk06, qt_policy)
    desktop_env = {"DISPLAY": ":99", "XAUTHORITY": "/tmp/mock.Xauthority"}
    allow_qt = access_pk06.authorize_via_mock_pkexec("/usr/bin/octool", "allow_helper", base_env=desktop_env)
    ensure(allow_qt["error"] == 0 and allow_qt["helper_exit_on_eof"] == 0, "PK-06 allow failed")
    ensure(allow_qt["hello"]["display_present"] and allow_qt["hello"]["xauthority_present"],
           "PK-06 com.octool.qt.policy must preserve DISPLAY & XAUTHORITY when allow_gui=true")
    ensure(spy_pk06.counts["cpuid"] == 1 and spy_pk06.total_ops == 1,
           "PK-06 expected exactly 1 synthetic CPUID probe")

    # Dev-dir path must be rejected even if mock mode is allow_helper.
    spy_pk06_dev = SpyHardwareBackend()
    access_pk06_dev = MockHardwareAccess(spy_pk06_dev, qt_policy)
    dev_reject = access_pk06_dev.authorize_via_mock_pkexec("/tmp/dev/octool", "allow_helper", base_env=desktop_env)
    ensure(dev_reject["error"] == -errno.EACCES and spy_pk06_dev.total_ops == 0,
           "PK-06 dev-dir path must be rejected with 0 ops")

    # Least-privilege com.octool.hwio.policy must strip DISPLAY/XAUTHORITY (allow_gui absent).
    hwio_allow_checked = False
    if hwio_policy is not None:
        spy_pk06_hwio = SpyHardwareBackend()
        access_pk06_hwio = MockHardwareAccess(spy_pk06_hwio, hwio_policy)
        allow_hwio = access_pk06_hwio.authorize_via_mock_pkexec(
            EXPECTED_HWIO_POLICY_EXEC_PATH, "allow_helper", base_env=desktop_env
        )
        ensure(allow_hwio["error"] == 0, "PK-06 hwio allow failed")
        ensure(not allow_hwio["hello"]["display_present"] and not allow_hwio["hello"]["xauthority_present"],
               "PK-06 com.octool.hwio.policy must strip DISPLAY & XAUTHORITY")
        hwio_allow_checked = True

    results["PK-06"] = {
        "status": "PASS",
        "title": "Mock PolicyKit ALLOW (canonical path, allow_gui env rules, Hello/EOF lifecycle)",
        "qt_allow_gui_env_preserved": True,
        "hwio_allow_gui_env_stripped": hwio_allow_checked,
        "dev_dir_rejected_with_zero_ops": True,
        "helper_exit_on_eof": allow_qt["helper_exit_on_eof"],
        "synthetic_cpuid_ops": spy_pk06.counts["cpuid"],
    }

    # PK-07: No-agent & direct unprivileged helper denial contract.
    spy_pk07 = SpyHardwareBackend()
    access_pk07 = MockHardwareAccess(spy_pk07, qt_policy)
    no_agent = access_pk07.authorize_via_mock_pkexec("/usr/bin/octool", "no_agent")
    ensure(no_agent["error"] == -errno.EACCES and no_agent["returncode"] == 127,
           "PK-07 no-agent must return -EACCES (127)")
    direct_unpriv = subprocess.run(
        [sys.executable, "-B", "-c", MOCK_PKEXEC_PY],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        env=dict(os.environ, R85_MOCK_PKEXEC_MODE="direct_helper_unpriv", PYTHONDONTWRITEBYTECODE="1"),
    )
    unconn = subprocess.run(
        [sys.executable, "-B", "-c", MOCK_PKEXEC_PY],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        env=dict(os.environ, R85_MOCK_PKEXEC_MODE="unconnected_helper", PYTHONDONTWRITEBYTECODE="1"),
    )
    ensure(direct_unpriv.returncode == 77, "PK-07 direct unpriv helper expected exit 77")
    ensure(unconn.returncode == 64, "PK-07 unconnected helper expected exit 64")
    ensure(spy_pk07.total_ops == 0, "PK-07 must perform 0 device ops")
    results["PK-07"] = {
        "status": "PASS",
        "title": "No-agent pkexec refusal (127) & helper direct/unconnected exit codes (77/64)",
        "no_agent_rc": no_agent["returncode"],
        "direct_unpriv_rc": direct_unpriv.returncode,
        "unconnected_rc": unconn.returncode,
        "device_ops": spy_pk07.total_ops,
        "real_pkexec_in_env": bool(shutil.which("pkexec")) if os.name == "posix" else False,
    }

    # PK-08: Staged mylib loader resolution & 11 absent deps audit.
    linux_loader = linux_runtime_loader_audit(
        stage_root, octool_linux_dir, mylib_audit["absent_direct_deps"]
    )
    results["PK-08"] = {
        "status": "PASS",
        "title": "Staged mylib loader closure, libhwloc symlink resolution & 11 absent deps audit",
        "static_mylib_elfs": mylib_audit["elf_count"],
        "static_intxlnk_targets": {k: v["target"] for k, v in mylib_audit["intxlnk_records"].items()},
        "absent_direct_deps": mylib_audit["absent_direct_deps"],
        "linux_runtime_audit": linux_loader,
    }

    return results


def check_tarball_entries(entries: Sequence[str]) -> Dict[str, Any]:
    """Validate source tarball member list contains zero proprietary/cache/binary leaks."""
    leaks = {
        "octool_linux": [],
        "tmp_codex": [],
        "ko_files": [],
        "so_files": [],
        "original_qt_policy": [],
        "git_or_cache": [],
        "archives_or_keys": [],
    }
    so_re = re.compile(r"\.so(\.\d+)*$", re.IGNORECASE)
    for raw_name in entries:
        name = raw_name.replace("\\", "/")
        parts = [p for p in name.split("/") if p]
        if "octool-linux" in parts:
            leaks["octool_linux"].append(name)
        if ".tmp-codex" in parts:
            leaks["tmp_codex"].append(name)
        if name.lower().endswith(".ko"):
            leaks["ko_files"].append(name)
        if so_re.search(name):
            leaks["so_files"].append(name)
        if parts and parts[-1] == "com.octool.qt.policy":
            leaks["original_qt_policy"].append(name)
        if any(p in (".git", "build", "dist", "__pycache__", ".tmp_versions") for p in parts):
            leaks["git_or_cache"].append(name)
        if name.lower().endswith((".zip", ".key", ".der", ".pem", ".qcow2", ".img")):
            leaks["archives_or_keys"].append(name)

    non_empty = {k: v[:10] for k, v in leaks.items() if v}
    ensure(not non_empty, "source tarball hygiene violations detected: %r" % non_empty)
    return {
        "entry_count": len(entries),
        "octool_linux_entries": 0,
        "tmp_codex_entries": 0,
        "ko_entries": 0,
        "so_entries": 0,
        "original_qt_policy_entries": 0,
    }


def verify_make_source_hygiene(
    repo_root: Path,
    *,
    work_dir: Optional[Path] = None,
    tarball_path: Optional[Path] = None,
    keep_tarball: bool = False,
) -> Dict[str, Any]:
    """Audit make_source.py config and (when work_dir/tarball is given) actual output tarball."""
    make_source_py = repo_root / "port" / "tools" / "make_source.py"
    if not make_source_py.is_file():
        return {"status": "SKIPPED", "reason": "port/tools/make_source.py not present in repo_root"}

    src_text = make_source_py.read_text(encoding="utf-8")
    ensure('"octool-linux"' in src_text or "'octool-linux'" in src_text,
           "make_source.py SKIP_DIRS must exclude octool-linux")
    ensure('".tmp-codex"' in src_text or "'.tmp-codex'" in src_text,
           "make_source.py SKIP_DIRS must exclude .tmp-codex")
    ensure('".ko"' in src_text or "'.ko'" in src_text,
           "make_source.py SKIP_SUFFIXES must exclude .ko")

    if tarball_path is not None:
        ensure(tarball_path.is_file(), "tarball not found: %s" % tarball_path)
        with tarfile.open(tarball_path, "r:gz") as tf:
            names = tf.getnames()
        stats = check_tarball_entries(names)
        return {
            "status": "PASS",
            "mode": "tarball_file",
            "tarball": tarball_path.as_posix(),
            "sha256": sha256_file(tarball_path),
            **stats,
        }

    if work_dir is not None:
        tar_out_dir = work_dir / ".source-tarball-check"
        if tar_out_dir.exists():
            shutil.rmtree(tar_out_dir)
        tar_out_dir.mkdir(parents=True, exist_ok=True)
        try:
            proc = subprocess.run(
                [sys.executable, "-B", str(make_source_py), "--output", str(tar_out_dir)],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"),
            )
            ensure(proc.returncode == 0,
                   "make_source.py failed (rc=%d): %s" % (proc.returncode, proc.stderr))
            archives = sorted(tar_out_dir.glob("octool-*-src.tar.gz"))
            ensure(len(archives) == 1, "expected 1 source archive, found %r" % archives)
            archive = archives[0]
            with tarfile.open(archive, "r:gz") as tf:
                names = tf.getnames()
            stats = check_tarball_entries(names)
            ensure(any(n.endswith("/port/packaging/com.octool.hwio.policy") for n in names),
                   "source tarball missing port/packaging/com.octool.hwio.policy")
            ensure(any(n.endswith("/docs/hardware-acceptance.md") for n in names),
                   "source tarball missing docs/hardware-acceptance.md")
            return {
                "status": "PASS",
                "mode": "executed_make_source",
                "archive_name": archive.name,
                "sha256": sha256_file(archive),
                **stats,
            }
        finally:
            if not keep_tarball and tar_out_dir.exists():
                shutil.rmtree(tar_out_dir)

    # Zero-write mode: dry-run make_source.py's exact SKIP_DIRS/SKIP_SUFFIXES/SKIP_NAMES walk in memory.
    sys.path.insert(0, str(repo_root / "port" / "tools"))
    try:
        import importlib
        ms = importlib.import_module("make_source")
    finally:
        if sys.path and sys.path[0] == str(repo_root / "port" / "tools"):
            sys.path.pop(0)

    ver = (repo_root / "VERSION").read_text(encoding="utf-8").strip()
    simulated_names: List[str] = []
    for directory, subdirs, names in os.walk(repo_root):
        subdirs[:] = [d for d in subdirs if d not in ms.SKIP_DIRS]
        for name in names:
            if name in ms.SKIP_DIRS:
                continue
            p = Path(directory) / name
            rel = p.relative_to(repo_root)
            if not p.is_file():
                continue
            if (
                p.suffix.lower() in ms.SKIP_SUFFIXES
                or p.name in ms.SKIP_NAMES
                or p.name.endswith((".tar.gz", ".tar.xz", ".mod.c", ".cmd"))
            ):
                continue
            if rel.parts[:2] == ("port", "tests") and p.suffix == ".bin":
                continue
            simulated_names.append("octool-" + ver + "/" + rel.as_posix())
    stats = check_tarball_entries(simulated_names)
    return {
        "status": "PASS",
        "mode": "zero_write_dry_run",
        **stats,
    }


def run_mutation_self_tests(
    octool_linux_dir: Path,
    inventory: Dict[str, Any],
) -> Dict[str, Any]:
    """Mutation-verify every guard: break what each check protects and assert it FAILS."""
    mutations: Dict[str, str] = {}

    # M1: Tampered policy exec.path / allow_gui / XML must be rejected by validate_qt_policy_bytes.
    orig_policy = (octool_linux_dir / "com.octool.qt.policy").read_bytes()
    for label, mutated in [
        ("M1a_tampered_policy_exec_path", orig_policy.replace(b"/usr/bin/octool", b"/tmp/dev/octool")),
        ("M1b_tampered_policy_allow_gui", orig_policy.replace(b">true<", b">false<")),
        ("M1c_corrupt_policy_xml", orig_policy[:120]),
    ]:
        caught = False
        try:
            validate_qt_policy_bytes(mutated, inventory)
        except (AssertionError, ET.ParseError):
            caught = True
        ensure(caught, "mutation %s was NOT caught by validate_qt_policy_bytes" % label)
        mutations[label] = "PASS"

    # M2: Source tarball leak guard must reject octool-linux/, .tmp-codex/, *.ko, *.so.*, original policy.
    for label, bad_entry in [
        ("M2a_octool_linux_leak", "octool-2.0.1/octool-linux/octool"),
        ("M2b_tmp_codex_leak", "octool-2.0.1/.tmp-codex/dev-r85/file.txt"),
        ("M2c_kmod_leak", "octool-2.0.1/peter_kernel.ko"),
        ("M2d_so_versioned_leak", "octool-2.0.1/mylib/libhwloc.so.15.6.2"),
        ("M2e_qt_policy_leak", "octool-2.0.1/com.octool.qt.policy"),
    ]:
        failed_as_expected = False
        try:
            check_tarball_entries(["octool-2.0.1/VERSION", bad_entry])
        except AssertionError:
            failed_as_expected = True
        ensure(failed_as_expected, "mutation %s was NOT caught!" % label)
        mutations[label] = "PASS"

    # M3: Broken IntxLNK payloads must be rejected by real parse_intxlnk_bytes().
    for label, raw in [
        ("M3a_wrong_intxlnk_magic", b"NotALnk\x01" + "libhwloc.so.15.6.2".encode("utf-16-le")),
        ("M3b_path_escape_intxlnk", INTXLNK_MAGIC + "../evil.so.15.6.2\x00".encode("utf-16-le")[:36]),
        ("M3c_truncated_intxlnk", INTXLNK_MAGIC + b"short"),
    ]:
        caught = False
        try:
            parse_intxlnk_bytes(raw, label)
        except AssertionError:
            caught = True
        ensure(caught, "mutation %s was NOT caught by parse_intxlnk_bytes" % label)
        mutations[label] = "PASS"

    # M4: Non-canonical dev-dir path must never be granted allow_gui.
    qt_parsed = parse_policy_xml(orig_policy)
    bad_ev = evaluate_policy_path_binding(qt_parsed, "/home/user/build/octool")
    ensure(bad_ev["matched_action"] is None and not bad_ev["allow_gui"] and not bad_ev["preserved_env"],
           "mutation M4 failed: dev-dir path was granted allow_gui")
    mutations["M4_dev_dir_binding_rejected"] = "PASS"

    # M5: Denied auth must block device ops (asserting spy counter remains 0).
    spy = SpyHardwareBackend()
    access = MockHardwareAccess(spy, qt_parsed)
    deny = access.authorize_via_mock_pkexec("/usr/bin/octool", "deny")
    rc = access.request_device_op("mmio_write")
    ensure(deny["error"] == -errno.EACCES and rc == -errno.EACCES and spy.total_ops == 0,
           "mutation M5 failed: denied auth allowed device op")
    mutations["M5_denied_auth_zero_device_ops"] = "PASS"

    # M6: Inventory SHA-256 tampering check (in-memory mutated copy of inventory).
    bad_inv = json.loads(json.dumps(inventory))
    bad_inv["package"]["new_sha256"]["readme.txt"] = "0" * 64
    caught = False
    try:
        verify_original_59_files(octool_linux_dir, bad_inv)
    except AssertionError:
        caught = True
    ensure(caught, "mutation M6 failed: tampered inventory SHA-256 was not caught")
    mutations["M6_tampered_inventory_sha_rejected"] = "PASS"

    # M7: Synthetic ELF64 with PT_GNU_STACK=7 (RWE) must be flagged executable by parse_elf64_bytes.
    strings = b"\x00libc.so.6\x00"
    dynamic = struct.pack("<qQqQ", 1, 1, 0, 0)
    program = struct.pack("<IIQQQQQQ", 0x6474E551, 7, 0, 0, 0, 0, 0, 16)
    offset = 64 + len(program)
    blocks = bytearray()
    sections = []
    for sh_type, sh_link, sh_entsize, block in ((0, 0, 0, b""), (3, 0, 0, strings), (6, 1, 16, dynamic)):
        sections.append(struct.pack("<IIQQQQIIQQ", 0, sh_type, 0, 0, offset, len(block), sh_link, 0, 1, sh_entsize))
        blocks.extend(block)
        offset += len(block)
    ident = b"\x7fELF\x02\x01\x01" + b"\x00" * 9
    header = struct.pack("<16sHHIQQQIHHHHHH", ident, 3, 62, 1, 0, 64, offset, 0, 64, 56, 1, 64, 3, 0)
    rwe_info = parse_elf64_bytes(header + program + bytes(blocks) + b"".join(sections), "synthetic-rwe.so")
    ensure(rwe_info["gnu_stack_flags"] == [7] and rwe_info["stack_executable"] is True,
           "mutation M7 failed: RWE PT_GNU_STACK not flagged")
    mutations["M7_rwe_gnu_stack_detected"] = "PASS"

    return {
        "status": "PASS",
        "mutations_verified": len(mutations),
        "cases": mutations,
    }


def main(argv: Optional[Sequence[str]] = None) -> int:
    if os.name == "nt":
        try:
            # Suppress Windows modal error dialogs for child processes (SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX).
            ctypes.windll.kernel32.SetErrorMode(0x0001 | 0x0002)
        except Exception:
            pass
    default_root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true",
                        help="Run full offline R8.5 verification suite (zero writes unless output dirs given)")
    parser.add_argument("--stage-linux-dir", type=Path, default=None,
                        help="Build and verify isolated private Linux staging tree inside this directory")
    parser.add_argument("--work-dir", type=Path, default=None,
                        help="Optional scratch dir (under .tmp-codex/) to run real make_source.py tarball check")
    parser.add_argument("--tarball", type=Path, default=None,
                        help="Optional pre-built source tarball to verify for hygiene")
    parser.add_argument("--keep-tarball", action="store_true",
                        help="Retain temporary source tarball inside work/stage dir")
    parser.add_argument("--repo-root", type=Path, default=default_root)
    parser.add_argument("--octool-linux-dir", type=Path, default=None)
    parser.add_argument("--inventory", type=Path, default=None)
    parser.add_argument("--json-out", type=Path, default=None,
                        help="Optional path to write full JSON report")
    parser.add_argument("--self-test-mutations", action="store_true",
                        help="Run negative mutation checks proving every guard catches tampering")
    args = parser.parse_args(argv)

    if not args.check and args.stage_linux_dir is None and not args.self_test_mutations:
        parser.error("specify at least one of --check, --stage-linux-dir, or --self-test-mutations")

    repo_root = args.repo_root.resolve()
    octool_linux_dir = (args.octool_linux_dir or (repo_root / "octool-linux")).resolve()
    inventory_path = (args.inventory or (repo_root / "docs" / "validation" / "r8-linux-inventory.json")).resolve()
    ensure(inventory_path.is_file(), "inventory JSON not found: %s" % inventory_path)
    inventory = json.loads(inventory_path.read_text(encoding="utf-8"))

    report: Dict[str, Any] = {
        "schema": 1,
        "platform": sys.platform,
        "os_name": os.name,
        "python_version": sys.version.split()[0],
        "repo_root": repo_root.as_posix(),
        "octool_linux_dir": octool_linux_dir.as_posix(),
    }

    report["original_59_files"] = verify_original_59_files(octool_linux_dir, inventory)
    report["mylib_52_files"] = verify_mylib_52_files(octool_linux_dir, inventory)

    hwio_policy = repo_root / "port" / "packaging" / "com.octool.hwio.policy"
    report["policies"] = verify_policies(
        octool_linux_dir / "com.octool.qt.policy",
        hwio_policy if hwio_policy.is_file() else None,
        inventory,
    )

    stage_root: Optional[Path] = None
    if args.stage_linux_dir is not None:
        stage_root = args.stage_linux_dir.resolve()
        report["staging"] = build_private_stage(stage_root, repo_root, octool_linux_dir, inventory)
        # Re-verify staged com.octool.qt.policy unmodified after copy.
        verify_policies(
            stage_root / "usr" / "share" / "polkit-1" / "actions" / "com.octool.qt.policy",
            (stage_root / "usr" / "share" / "polkit-1" / "actions" / "com.octool.hwio.policy")
            if (stage_root / "usr" / "share" / "polkit-1" / "actions" / "com.octool.hwio.policy").is_file()
            else None,
            inventory,
        )

    report["policykit_qa"] = run_pk01_to_pk08(
        repo_root, octool_linux_dir, report["policies"], report["mylib_52_files"], stage_root
    )

    tar_work_dir: Optional[Path] = None
    if args.work_dir is not None:
        tar_work_dir = validate_safe_output_dir(args.work_dir, repo_root, octool_linux_dir)
    elif stage_root is not None:
        tar_work_dir = stage_root

    report["make_source_hygiene"] = verify_make_source_hygiene(
        repo_root,
        work_dir=tar_work_dir,
        tarball_path=args.tarball.resolve() if args.tarball else None,
        keep_tarball=args.keep_tarball,
    )

    if args.self_test_mutations:
        report["mutation_self_tests"] = run_mutation_self_tests(octool_linux_dir, inventory)

    # Compact summary for stdout while optionally writing full JSON (with all 50 ELF details).
    summary = {
        "overall": "PASS",
        "platform": report["platform"],
        "python": report["python_version"],
        "original_59_files": {
            "status": report["original_59_files"]["status"],
            "files_verified": report["original_59_files"]["files_verified"],
            "mismatches": report["original_59_files"]["mismatches"],
        },
        "mylib_52_files": {
            "status": report["mylib_52_files"]["status"],
            "elf_count": report["mylib_52_files"]["elf_count"],
            "rwe_stack_count": report["mylib_52_files"]["rwe_stack_count"],
            "intxlnk_count": len(report["mylib_52_files"]["intxlnk_records"]),
            "direct_elf_count": report["mylib_52_files"]["direct_elf_count"],
            "indirect_elf_count": report["mylib_52_files"]["indirect_elf_count"],
            "unused_opencv_count": len(report["mylib_52_files"]["unused_opencv_elfs"]["files"]),
            "absent_direct_deps_count": len(report["mylib_52_files"]["absent_direct_deps"]),
            "exceeds_el8_floor_count": report["mylib_52_files"]["exceeds_el8_floor_count"],
        },
        "policies": {
            "status": report["policies"]["status"],
            "qt_action": report["policies"]["com_octool_qt_policy"]["parsed"]["action_id"],
            "qt_exec_path": report["policies"]["com_octool_qt_policy"]["parsed"]["annotations"][
                "org.freedesktop.policykit.exec.path"
            ],
            "qt_allow_gui": report["policies"]["com_octool_qt_policy"]["parsed"]["annotations"][
                "org.freedesktop.policykit.exec.allow_gui"
            ],
            "hwio_action": (
                report["policies"]["com_octool_hwio_policy"]["parsed"]["action_id"]
                if report["policies"]["com_octool_hwio_policy"]
                else None
            ),
        },
        "staging": report.get("staging"),
        "policykit_qa": {
            k: {
                "status": v["status"],
                **({
                    "linux_runtime_audit": v["linux_runtime_audit"]
                } if k == "PK-08" else {}),
            }
            for k, v in report["policykit_qa"].items()
        },
        "make_source_hygiene": report["make_source_hygiene"],
        "mutation_self_tests": report.get("mutation_self_tests"),
    }

    if args.json_out is not None:
        out_path = args.json_out.resolve()
        validate_safe_output_dir(out_path.parent, repo_root, octool_linux_dir)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
