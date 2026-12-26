#!/usr/bin/env python3
"""Reproduce the R7 source audit, optionally repeating its four headless Ghidra imports."""

import argparse
from contextlib import nullcontext
from functools import partial
import hashlib
import io
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
from zipfile import ZipFile

from elftools.elf.elffile import ELFFile
import pefile


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
REPORTS = ROOT / "docs/validation"
FIRMWARE = ROOT / "build/firmware-input"
REPLAYS = ("wrx90-a", "x870e-a", "x870e-b", "x870e-c", "x870e-d")
MCU = "8051:BE:16:default"
XTENSA = "Xtensa:LE:32:default"
# Only original instruction starts on the bounded paths described by these reports.
# In particular, GPIO configuration records and Xtensa literal pools are data.
SITES = {
    "mbec-bank1": {
        0x2030: "checked-image reset jump",
        0x9A21: "initialize first register page",
        0x9A24: "initialize second register page",
        0xE042: "second register-page base",
        0x9A39: "initialize Timer0",
        0x0D84: "publish fallback selector bit",
        0x48AB: "bank-1 sibling channel call",
        0x49C1: "second bank-1 sibling channel call",
        0x3000: "dispatch selected event",
        0x84D9: "first state jump",
        0xB300: "phase-one service",
        0xB30D: "phase-three service",
        0xDF3C: "enter common slot service",
        0x20D7: "address completed pending mask",
        0x20DA: "publish completed pending mask",
        0x20E5: "publish next active low byte",
    },
    "mbec-bank7": {
        0x5CA8: "begin bank-7 selector check",
        0x5CB1: "load the setter's R3 argument",
        0x5CB3: "select TMC slot five",
        0x5CB5: "call common TMC slot setter",
    },
    "smu": {
        0x3815F: "save selector request low word",
        0x38165: "scan selector entries",
        0x3818D: "save chosen selector",
        0x37F52: "register periodic callback",
        0x37EA1: "submit prepared scheduler fields",
        0x38008: "read reply status",
        0x3801D: "publish first reply",
        0x1C92B: "store direct policy",
        0x1C934: "load previous sampled consumer",
        0x1C940: "store bounded sampled consumer",
        0x2CCAA: "save sampled maximum",
        0x2D13D: "iterate public-copy entries",
        0x2D149: "copy selected public word",
        0x2D14E: "clear sampling window after copy",
        0x1D8AA: "store startup packet target at offset zero",
        0x1D8CB: "store compact target ordinal at packet offset 0x18",
        0x1D8F6: "store target width at packet offset 0x11",
    },
    "mp5": {
        0x105F: "choose captured startup packet branch",
        0x1067: "call cold startup initializer",
        0x267AD: "call cold-parameter consumer",
        0x26D34: "call cold-parameter unpacker",
        0x26B9E: "save unpacked parameter",
        0x2D82C: "read coefficient snapshot",
        0x2D832: "store converted coefficient",
        0x2C1F4: "read prior core timer",
        0x2C2EC: "read core response during presence scan",
        0x2C482: "store elapsed core sample",
        0x2C569: "store core row 4",
        0x2C5EA: "store core row 12",
        0x2D637: "store target timer sample",
        0x2D63A: "store target counter sample",
        0x2CB67: "store target row 6",
        0x2F3A9: "collect core row 4",
        0x2F419: "collect core row 12",
        0x2F524: "accumulate target row 6",
        0x2F575: "normalize collected rows",
    },
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def require(value, message):
    if not value:
        raise ValueError(message)


def load_originals():
    r4 = runpy.run_path(str(TOOLS / "replay-r4-wrx90-tmc-firmware.py"))
    granite = runpy.run_path(str(TOOLS / "firmware-granite-input.py"))
    wrx_cap = (ROOT.parent / "BIOS-Parametrorum-Praedefinitorum/bios_raw/asus-pro-ws-wrx90e-sage-se"
               / "Pro-WS-WRX90E-SAGE-SE-ASUS-1405.CAP")
    pe = ROOT.parent / "octool-windows/Tool.exe"
    with ZipFile(ROOT / "dist/octool-linux.zip") as archive:
        elf = archive.read("octool-linux/octool")
    images = dict(elf=elf, windows=pe.read_bytes(), qtcore=pe.with_name("Qt5Core.dll").read_bytes(),
                  wrx90_cap=wrx_cap.read_bytes(), mbec=r4["firmware"](wrx_cap)[0],
                  x870e_cap=(FIRMWARE / granite["CAPSULE_NAME"]).read_bytes())
    containers = {"mbec": {"capsule_ffs_offset": "0x10ea0a0",
                           "decompressed_inner_ffs_offset": "0x131f688",
                           "raw_section_header_bytes": 4}}
    for name in ("smu", "mp5"):
        original, metadata = granite["extract"](images["x870e_cap"], name)
        require(original == (FIRMWARE / f"{name}-62-54-body.bin").read_bytes(), f"{name} capsule/local mismatch")
        images[name] = original
        containers[name] = {"duplicate_capsule_offsets": [hex(n) for n in metadata["capsule_offsets"]],
                            "packed_sha256": metadata["packed_sha256"]}
    pins = json.loads((REPORTS / "r6-evidence-audit.json").read_bytes())["original_sha256"]
    fingerprints = {key: {"bytes": len(data), "sha256": digest(data)} for key, data in sorted(images.items())}
    require(fingerprints.keys() == pins.keys()
            and all(row["sha256"] == pins[key] for key, row in fingerprints.items()), "eight original hashes")
    return images, fingerprints, containers


def view_data(name, images):
    if name == "mbec-bank1":
        return images["mbec"][:0x10000]
    if name == "mbec-bank7":
        return images["mbec"][:0x4000] + images["mbec"][0x1C000:] + images["mbec"][0x8000:0x10000]
    return images[name]


def headless_environment(work):
    env = os.environ.copy()
    for name in ("tmp", "home", "settings", "cache", "appdata", "localappdata"):
        (work / name).mkdir(exist_ok=True)
    env.update({key: str(work / "tmp") for key in ("TEMP", "TMP", "TMPDIR")})
    env.update(USERPROFILE=str(work / "home"), APPDATA=str(work / "appdata"),
               LOCALAPPDATA=str(work / "localappdata"), XDG_CONFIG_HOME=str(work / "settings"),
               XDG_CACHE_HOME=str(work / "cache"), GHIDRA_HEADLESS_MAXMEM="768M")
    options = {"user.home": "home", "java.io.tmpdir": "tmp", "application.tempdir": "tmp",
               "application.settingsdir": "settings", "application.cachedir": "cache"}
    env["JAVA_TOOL_OPTIONS"] = " ".join(f'-D{key}="{(work / value).as_posix()}"' for key, value in options.items())
    env["JAVA_TOOL_OPTIONS"] += " -XX:-UsePerfData"
    return env


def ghidra_project_path(path):
    # Ghidra rejects directory components beginning with a dot in project URLs.
    # Windows' short name addresses the very same private .tmp-codex directory.
    if os.name == "nt" and any(part.startswith(".") for part in path.parts):
        import ctypes
        target = ctypes.create_unicode_buffer(32768)
        length = ctypes.windll.kernel32.GetShortPathNameW(str(path), target, len(target))
        require(0 < length < len(target) and Path(target.value).samefile(path),
                f"Ghidra project directory needs a dot-free alias: {path}")
        return target.value
    return str(path)


def decode_views(headless, work, images):
    scripts = work / "scripts"
    scripts.mkdir()
    shutil.copyfile(TOOLS / "ghidra/R7FirmwareSites.java", scripts / "R7FirmwareSites.java")
    project_dir = work / "projects"
    project_dir.mkdir()
    for view, sites in SITES.items():
        raw = view_data(view, images)
        image_file = work / (view + ".bin")
        image_file.write_bytes(raw)
        scriptlog = work / (view + ".script.log")
        language = MCU if view.startswith("mbec-") else XTENSA
        args = [str(headless), ghidra_project_path(project_dir), view, "-import", str(image_file), "-loader", "BinaryLoader",
                "-processor", language, "-noanalysis", "-readOnly", "-scriptPath", str(scripts),
                "-postScript", "R7FirmwareSites.java", digest(raw), language, *[f"{pc:x}" for pc in sites],
                "-scriptlog", str(scriptlog), "-log", str(work / (view + ".application.log"))]
        with (work / (view + ".console.log")).open("wb") as out:
            subprocess.run(args, stdout=out, stderr=subprocess.STDOUT, env=headless_environment(work),
                           cwd=work, check=True)
    return read_decoder_logs(work, images)


def read_decoder_logs(work, images):
    captured = {}
    for view, sites in SITES.items():
        raw = view_data(view, images)
        language = MCU if view.startswith("mbec-") else XTENSA
        log = (work / (view + ".script.log")).read_text(encoding="utf-8")
        metadata = re.findall(r"\bR7-IMAGE ([\w.]+) ([\w:]+) ([0-9a-fA-F]{64})\b", log)
        endings = re.findall(r"\bR7-END (\d+)\b", log)
        require(len(metadata) == 1 and metadata[0][1:] == (language, digest(raw))
                and endings == [str(len(sites))], f"{view}: incomplete headless import, see {work}")
        rows = re.findall(r"\bR7-INS ([\da-f]+) ([\da-f]+) ([^\r\n]+)", log)
        require([int(pc, 16) for pc, _, _ in rows] == list(sites), f"{view}: incomplete script rows")
        captured[view] = {"ghidra_version": metadata[0][0], "language": language,
                          "view_sha256": digest(raw), "instructions": [
                              {"pc": hex(int(pc, 16)), "bytes": encoded, "instruction": ins.strip()}
                              for pc, encoded, ins in rows]}
    return captured


def intel_8051_instruction(pc, data):
    # Intel MCS-51 encodings represented by the chosen windows.
    op = data[0]
    if op in (0x02, 0x12):
        require(len(data) == 3, "MCS-51 absolute branch size")
        return ("LJMP" if op == 2 else "LCALL") + f" {int.from_bytes(data[1:], 'big'):#x}"
    if op == 0x73 and len(data) == 1:
        return "JMP @A+DPTR"
    if op == 0xF0 and len(data) == 1:
        return "MOVX @DPTR,A"
    if 0x78 <= op <= 0x7F and len(data) == 2:
        return f"MOV R{op - 0x78},#{data[1]:#x}"
    if op == 0x90 and len(data) == 3:
        return f"MOV DPTR,#{int.from_bytes(data[1:], 'big'):#x}"
    if op == 0xB4 and len(data) == 3:
        dest = (pc + 3 + int.from_bytes(data[2:], "big", signed=True)) & 0xFFFF
        return f"CJNE A,#{data[1]:#x},{dest:#x}"
    raise ValueError(f"Unexpected MCS-51 encoding at {pc:#x}")


def validate_decodes(images, captured):
    require(captured.keys() == SITES.keys(), "firmware decoder views")
    result = {}
    for view, sites in SITES.items():
        source_name = "mbec" if view.startswith("mbec-") else view
        language = MCU if source_name == "mbec" else XTENSA
        raw = view_data(view, images)
        verified = []
        observed = captured[view]
        rows = observed["instructions"]
        require(observed["view_sha256"] == digest(raw) and observed["language"] == language
                and observed["ghidra_version"] == "12.2"
                and [int(row["pc"], 16) for row in rows] == list(sites), f"{view}: Ghidra report identity")
        if source_name != "mbec":
            study = ROOT / "build/firmware-evidence" / view / "smu-study.json"
            old = json.loads(study.read_bytes())
            require(old["source_sha256"] == digest(raw), f"{view}: source of independent prior listing")
            prior = {int(ins["address"], 16): ins for f in old["functions"] for ins in f["instructions"]
                     if int(ins["address"], 16) in sites}
        for row in rows:
            pc = int(row["pc"], 16)
            offset = 0x1C000 + pc - 0x4000 if view == "mbec-bank7" else pc
            if view == "mbec-bank7":
                require(0x4000 <= pc < 0x8000, "bank-7 MCU window")
            encoded = bytes.fromhex(row["bytes"])
            require(1 <= len(encoded) <= 3 and raw[pc:pc + len(encoded)] == encoded
                    and images[source_name][offset:offset + len(encoded)] == encoded,
                    f"{view}: source bytes at {pc:#x}")
            if source_name == "mbec":
                expected = intel_8051_instruction(pc, encoded)
            else:
                require(prior[pc]["bytes"] == row["bytes"], f"{view}: listing bytes at {pc:#x}")
                expected = prior[pc]["text"]
            require(row["instruction"] == expected, f"{view}: instruction at {pc:#x}, expected {expected!r}")
            verified.append({"pc": hex(pc), "source_offset": hex(offset), "bytes": encoded.hex(),
                             "instruction": expected, "purpose": sites[pc]})
        result[view] = {"ghidra_version": observed["ghidra_version"], "language": language,
                        "source_image": source_name, "view_sha256": digest(raw), "instructions": verified}
    return result


def child_env(work):
    tmp = work / "tmp"
    tmp.mkdir(exist_ok=True)
    env = os.environ.copy()
    env.update({key: str(tmp) for key in ("TEMP", "TMP", "TMPDIR")})
    env.pop("PYTHONOPTIMIZE", None)
    env.update(PYTHONDONTWRITEBYTECODE="1", PIP_CACHE_DIR=str(work / "pip-cache"),
               UV_CACHE_DIR=str(work / "uv-cache"))
    return env


def run_script(work, script, args):
    proc = subprocess.run([sys.executable, str(TOOLS / script), *map(str, args)],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=child_env(work), cwd=ROOT)
    if proc.returncode:
        output = proc.stdout.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"{script} exited with {proc.returncode}\n{output}")


def regenerate(work):
    results, documents = {}, {}
    for track in (*REPLAYS, "qt-census"):
        if track == "qt-census":
            script, filename = "inventory-r7-project.py", "r7-project-qt-census.json"
        else:
            script, filename = f"replay-r7-{track}.py", f"r7-{track}-rea.json"
        output = work / filename
        run_script(work, script, ["--output", output])
        data = output.read_bytes()
        # Git checkouts may use CRLF for text files. Preserve all other differences.
        archived = (REPORTS / filename).read_bytes().replace(b"\r\n", b"\n")
        require(data == archived, f"{filename}: regenerated source evidence differs")
        documents[track] = json.loads(data)
        results[track] = {"generator": script, "report": filename, "lf_bytes": len(data), "lf_sha256": digest(data)}
    counts = {
        "wrx90-a": {"firmware_cases": documents["wrx90-a"]["original_scenarios"],
                    "paired_host_inputs": documents["wrx90-a"]["host_application"]["paired_edit_integers"]},
        "x870e-a": documents["x870e-a"]["replay_case_counts"],
        "x870e-b": documents["x870e-b"]["replay_case_counts"],
        "x870e-c": documents["x870e-c"]["replay_case_counts"],
        "x870e-d": documents["x870e-d"]["case_counts"],
    }
    for track, values in counts.items():
        results[track]["counts"] = values
    census = results.pop("qt-census")
    qt = documents["qt-census"]
    census.update(counts=qt["counts"], union_classes=qt["union_class_names"],
                  classes_in_both=qt["class_names_in_both_editions"], native_inventory=qt["native_inventory"])
    return {"replays": results, "qt_census": census}, documents


def native_windows(work, images):
    # Cross-check the published views a second way, using the ELF load segments
    # and PE sections through independent library implementations.
    elf = ELFFile(io.BytesIO(images["elf"]))
    pe = pefile.PE(data=images["windows"], fast_load=True)
    results = {}
    for batch, filename in (("panels", "r7-shared-rea.json"), ("routes", "r7-route-rea.json")):
        path = REPORTS / filename
        run_script(work, "check-r7-shared-rea.py", ["--batch", batch, "--check", path, "--scratch", work])
        archived = json.loads(path.read_bytes())
        batch_result = {}
        for name in ("elf", "windows"):
            base = 0 if name == "elf" else pe.OPTIONAL_HEADER.ImageBase
            rows = []
            for row in archived[name]["observations"]:
                va = int(row["address"], 16)
                rva = va - base
                data = bytes.fromhex(row["bytes"])
                require(len(data) == 16, "native source window length")
                if name == "elf":
                    offsets = list(elf.address_offsets(va, size=len(data)))
                    require(len(offsets) == 1, f"ambiguous file-backed ELF VA {va:#x}")
                    off = offsets[0]
                else:
                    off = pe.get_offset_from_rva(rva)
                    last = pe.get_offset_from_rva(rva + len(data) - 1)
                    require(last == off + len(data) - 1 and pe.get_rva_from_offset(off) == rva,
                            f"noncontiguous PE RVA {rva:#x}")
                require(images[name][off:off + len(data)] == data, f"{name} {row['name']}: source mapping")
                rows.append([row["name"], hex(va), hex(rva), hex(off), data.hex()])
            normalized = json.dumps(rows, separators=(",", ":")).encode("ascii")
            batch_result[name] = {"count": len(rows), "original_image_base": hex(base),
                                  "ordered_mappings_sha256": digest(normalized), "first_mapping": rows[0]}
        results[batch] = {"source_receipt": filename, **batch_result}
    return results


def firmware_windows(work, documents):
    from capstone import Cs, CS_ARCH_X86, CS_MODE_32, CS_MODE_64

    path = REPORTS / "r7-firmware-rea.json"
    run_script(work, "check-r7-shared-rea.py", ["--check-firmware", path])
    capsule = documents["x870e-d"]["capsule"]
    te = runpy.run_path(str(TOOLS / "firmware-te-pe.py"))
    sources = {row["file"]: row for row in capsule["modules"].values()}
    rows = []
    for row in json.loads(path.read_bytes())["windows"]:
        module = sources[row["source"]]
        data = (FIRMWARE / module["file"]).read_bytes()
        rva = int(row["rva"], 16)
        if module["family"] == "pei":
            parsed = te["parse_te"](data)
            offset = te["rva_to_offset"](parsed, rva, "te")
            base, mode = parsed["image_base"], CS_MODE_32
        else:
            parsed = pefile.PE(data=data, fast_load=True)
            offset = parsed.get_offset_from_rva(rva)
            base, mode = parsed.OPTIONAL_HEADER.ImageBase, CS_MODE_64
        raw = data[offset:offset + 16]
        require(offset == int(row["source_file_offset"], 16) and raw.hex() == row["bytes"]
                and digest(data) == module["sha256"] == row["source_sha256"]
                and base + rva == int(row["view_address"], 16), f"{row['role']}: original UEFI coordinates")
        ins = next(Cs(CS_ARCH_X86, mode).disasm(raw, base + rva, count=1))
        text = ins.mnemonic + " " + ins.op_str
        original = re.sub(r"0x([0-9a-f]+)", lambda m: str(int(m[1], 16)), row["instruction"].lower())
        original = re.sub(r",\s*", ", ", original)
        require(text == original, f"{row['role']}: original instruction mismatch")
        rows.append(dict(role=row["role"], file=module["file"], source_sha256=module["sha256"],
                         rva=hex(rva), source_offset=hex(offset), source_va=hex(base + rva),
                         instruction_bytes=ins.bytes.hex(), instruction=text))
    return {"source_receipt": path.name, "windows": rows}


def track_source_windows(documents, images):
    # Record occurrences by source and purpose. Report counts can overlap when
    # different tracks deliberately measure the same source byte independently.
    results = {}

    def check_group(key, name, body, rows, offset_for_rva=None):
        receipt = []
        for row in rows:
            rva = int(row["rva"], 16)
            encoded = bytes.fromhex(row["bytes"]) if "bytes" in row else None
            if "end_exclusive" in row:
                length = int(row["end_exclusive"], 16) - rva
            elif "length" in row:
                length = row["length"]
            else:
                require(encoded is not None, f"{key}: missing byte extent")
                length = len(encoded)
            off = offset_for_rva(rva) if offset_for_rva else rva
            if offset_for_rva:
                require(offset_for_rva(rva + length - 1) == off + length - 1,
                        f"{key}: section boundary at {rva:#x}")
            require(length > 0 and 0 <= off <= len(body) - length, f"{key}: invalid source extent")
            source = body[off:off + length]
            sha = digest(source)
            require((encoded is None or source == encoded) and (encoded is not None or "sha256" in row)
                    and ("sha256" not in row or sha == row["sha256"]), f"{key}: mismatch at {rva:#x}")
            receipt.append([rva, off, length, sha])
        require(bool(receipt), f"{key}: empty source group")
        results[key] = {"image": name, "record_count": len(receipt),
                        "ordered_rva_offset_length_sha256": digest(json.dumps(receipt, separators=(",", ":")).encode())}

    wrx = documents["wrx90-a"]["source"]
    check_group("wrx90-a.instruction_or_data", "mbec", images["mbec"], wrx["instruction_anchors"])
    check_group("wrx90-a.spans", "mbec", images["mbec"], wrx["spans"])
    for track in ("x870e-a", "x870e-b", "x870e-c"):
        for name in ("smu", "mp5"):
            src = documents[track]["sources"].get(name)
            if src is None:
                continue
            require(src["sha256"] == digest(images[name]), f"{track}: source image")
            for group in ("windows", "anchors", "literal_words"):
                if group in src:
                    check_group(f"{track}.{name}.{group}", name, images[name], src[group])
    for name in ("smu", "mp5"):
        tables = [r["table_data"] for r in documents["x870e-a"]["routes"] if r["source"] == name]
        check_group(f"x870e-a.{name}.dispatch_data", name, images[name], tables)

    doc = documents["x870e-d"]
    modules = doc["capsule"]["modules"]
    te = runpy.run_path(str(TOOLS / "firmware-te-pe.py"))
    roles = {"producer": "core-status-producer", "pei_consumer": "core-status-consumer",
             "pei_core_service": "core-status-allocator", "dxe_a": "topology-provider-a",
             "dxe_b": "topology-provider-b"}
    for role, name in roles.items():
        metadata = modules[name]
        body = (FIRMWARE / metadata["file"]).read_bytes()
        require(digest(body) == metadata["sha256"], f"{name}: capsule-derived module hash")
        if metadata["family"] == "pei":
            parsed = te["parse_te"](body)
            get_offset = partial(te["rva_to_offset"], parsed, source="te")
        else:
            get_offset = pefile.PE(data=body, fast_load=True).get_offset_from_rva
        if role == "producer":
            pub = doc["producer"]
            rows = list(pub["static_caller_anchors"])
            for guid in pub["guid_publications"].values():
                rows.extend(guid["instructions"])
        else:
            rows = doc["original_lookups"][role]["executed_anchors"]
        check_group("x870e-d." + role, name, body, rows, get_offset)
    return results


def audit(work, captures, originals, images, containers):
    reproduction, documents = regenerate(work)
    decodes = validate_decodes(images, captures)
    native = native_windows(work, images)
    uefi = firmware_windows(work, documents)
    measured = {key: len(group["instructions"]) for key, group in decodes.items()}
    return {
        "schema": "octool.r7.original-firmware-audit.v1",
        "baseline": "ef0846966ca380b03d87546c1da618b506dde429",
        "hardware_accessed": False, "same_boot_verified": False, "mp5_commit_verified": False,
        "originals": originals, "capsule_extractions": containers,
        "reproduction": reproduction,
        "native_source_windows": {"mapping_columns": ["name", "original_va", "original_rva", "file_offset", "bytes"],
                                  "batches": native, "uefi": uefi},
        "track_source_windows": track_source_windows(documents, images),
        "sleigh": {
            "observer": "Ghidra 12.2 PseudoDisassembler, BinaryLoader, read-only imports without auto-analysis",
            "observer_script_sha256": digest((TOOLS / "ghidra/R7FirmwareSites.java").read_bytes().replace(b"\r\n", b"\n")),
            "counts": measured, "total": sum(measured.values()),
            "coordinates": "SMU/MP5 PCs are flat uncompressed image offsets. MBEC common CODE retains its original offset. "
                           "Between CODE 0x4000 and 0x7fff the selected 16 KiB bank supplies the bytes.",
            "views": decodes,
        },
        "scope": {
            "native": "The two batches reproduce 16-byte application windows and verify original VA/RVA-to-file mappings. "
                      "The UEFI checks also decode each original TE/PE window's first x86 instruction with Capstone.",
            "source": "Track window counts are occurrences within a report. They include instruction spans, table records "
                      "and literal words. Each Ghidra row is one separately decoded instruction.",
            "qt": "The census counts original Qt metadata. Functional restoration requires separate behavioral evidence.",
            "replay": "The five generators replay bounded original paths with fixture inputs and documented substitutions. "
                      "Each report retains its own scenario unit.",
        },
        "unresolved": {
            "wrx90e": "GPIO function numbers, package pins, board nets, PWM/DAC identity, physical transfer, oscillator "
                      "frequency, Timer0 divider and elapsed service time remain unmeasured.",
            "x870e": "SMU sender sites and MP5 handler records do not establish a delivered transaction or committed setting. "
                     "Same-boot identity, external transport completion, selected DXE provider, physical core/rail bindings, "
                     "counter event, timer frequency and new physical units remain unverified.",
        },
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group(required=True)
    modes.add_argument("--check", type=Path, help="compare source audit to the published report")
    modes.add_argument("--output", type=Path, help="record source audit using Ghidra or existing headless script logs")
    decoders = parser.add_mutually_exclusive_group()
    decoders.add_argument("--headless", type=Path, help="Ghidra 12.2 analyzeHeadless or analyzeHeadless.bat")
    decoders.add_argument("--decoder-logs", type=Path, help="directory containing the four original Ghidra script logs")
    parser.add_argument("--scratch", type=Path, default=ROOT / ".tmp-codex", help="parent for all temporary outputs")
    parser.add_argument("--keep-work", action="store_true", help="retain new measurements and logs in scratch")
    args = parser.parse_args()
    if args.output and not (args.headless or args.decoder_logs):
        parser.error("--output requires --headless or --decoder-logs")
    scratch = args.scratch.resolve()
    scratch.mkdir(parents=True, exist_ok=True)
    previous = json.loads(args.check.read_bytes()) if args.check else None
    images, originals, containers = load_originals()
    if args.keep_work:
        context = nullcontext(tempfile.mkdtemp(prefix="r7-firmware-", dir=scratch))
    else:
        context = tempfile.TemporaryDirectory(prefix="r7-firmware-", dir=scratch)
    with context as tmp:
        work = Path(tmp)
        if args.keep_work:
            print(f"Retained work directory: {work}", flush=True)
        if args.headless:
            decodes = decode_views(args.headless.resolve(), work, images)
            decoder_mode = "new Ghidra imports"
        elif args.decoder_logs:
            decodes = read_decoder_logs(args.decoder_logs, images)
            decoder_mode = "Ghidra script logs"
        else:
            decodes = previous["sleigh"]["views"]
            decoder_mode = "archived Ghidra output checked against the originals"
        result = audit(work, decodes, originals, images, containers)
        if args.output:
            args.output.write_bytes((json.dumps(result, indent=2) + "\n").encode("utf-8"))
        if previous is not None:
            require(result == previous, "R7 firmware audit differs from the archived report")
    print(f"{len(originals)} fixed inputs, {len(REPLAYS)} replay reports, Qt census, both native batches, "
          f"three UEFI windows, {result['sleigh']['total']} SLEIGH instructions ({decoder_mode}).")


if __name__ == "__main__":
    main()
