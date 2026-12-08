#!/usr/bin/env python3
"""Regenerate and compare R7 offline evidence using fixed originals and compiled product probes."""

import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
from zipfile import ZipFile
import zlib


ROOT = Path(__file__).resolve().parents[2]
TOOLS = ROOT / "analysis/tools"
REPORTS = ROOT / "docs/validation"
BOARDS = ("wrx90", "w790", "w890", "trx50", "z790", "x870e")
PLATFORM = tuple(f"{board}-{part}" for board in BOARDS for part in "abcd")
GLOBAL = tuple(f"global-{name}" for name in (
    "dialogs", "ec", "init", "ioctl", "profiles", "registers", "route", "smbus"))
REVIEWS = tuple(f"{board}-{kind}" for board in BOARDS for kind in ("edition", "state"))
CROSS = tuple("boundary-" + name for name in ("w790-w890", "wrx90-trx50", "intel", "amd"))
ELF_REVIEW_ARGUMENT = {"wrx90-edition", "w790-edition", "w790-state", "w890-edition", "trx50-edition", "z790-edition",
                       "boundary-w790-w890", "boundary-wrx90-trx50"}
PROBE_SOURCE = {
    "wrx90-edition": "r6-workstation-boundary-probe", "wrx90-state": "r7-wrx90-state-probe",
    "w790-state": "r7-w790-state-probe", "w890-edition": "r7-trx50-state-probe",
    "w890-state": "r6-workstation-boundary-probe", "trx50-edition": "r6-workstation-boundary-probe",
    "trx50-state": "r7-trx50-state-probe", "z790-edition": "r3-boundary-probe",
    "x870e-state": "r7-x870e-state-probe",
    "boundary-w790-w890": "r7-trx50-state-probe", "boundary-wrx90-trx50": "r6-workstation-boundary-probe",
    "boundary-intel": "r7-boundary-intel-probe", "boundary-amd": "r7-x870e-edition-probe",
}
WINDOWS = ROOT.parent / "octool-windows/Tool.exe"
ELF_HASH = "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10"
IMPLEMENTATION = "ae3f0e18e069431663eeaf993e9e42478bb10169"
IMPLEMENTATION_TREE = "b28d817de4148e47b729b7d19af1f75c430bd71d"

# Count external operations at the level actually exercised by each observer. A path with
# an asterisk selects each original edition. Subordinate transfers and instruction visits
# remain available in the underlying report and do not inflate these totals.
ORIGINAL_GROUPS = {
    "wrx90-a": ("original_scenarios", "host_application.original_conversion_cases"),
    "wrx90-b": ("counts.elf_viewer_refreshes", "counts.windows_viewer_refreshes", "counts.windows_worker_sweeps_or_prefixes"),
    "wrx90-c": ("counts.constructors_including_first_refresh", "counts.metacall_slot_0"),
    "wrx90-d": ("counts.*.process_sequences",),
    "w790-a": ("counts.original_top_level_apply", "counts.original_top_level_refresh"),
    "w790-b": ("counts.original_slot_runs",), "w790-c": ("counts.original_entry_runs",),
    "w790-d": ("counts.original_function_entries.*.metacall",),
    "w890-a": ("counts.by_method.*",), "w890-b": ("counts.panel_invocations",),
    "w890-c": ("counts.panel_refresh_invocations",), "w890-d": ("counts.original_router_entries",),
    "trx50-a": ("counts.original_window_scenarios",), "trx50-b": ("case_counts.*",),
    "trx50-c": tuple("editions.*.counts." + field for field in (
        "complete_button_mask_cases", "complete_all_eight_witnesses", "zero_status_button_witnesses",
        "button_checkpoint_executions", "explicit_refresh_executions", "ordinary_formatted_decimal_button_executions",
        "mock_ocp_subset_button_executions")),
    "trx50-d": ("counts.native_menu_or_refresh_scenarios",), "z790-a": ("counts.total",),
    "z790-b": ("editions.*.original_scenarios",), "z790-c": ("new_original_executions",),
    "z790-d": ("counts.total_original_entry_runs",), "x870e-a": ("original_instruction_replays",),
    "x870e-b": ("replay_case_counts.total",), "x870e-c": ("replay_case_counts.total",),
    "x870e-d": ("case_counts.pei_consumer_calls", "case_counts.dxe_consumer_calls"),
    "global-dialogs": ("totals.original_scenarios",), "global-ec": ("counts.original_refreshes",),
    "global-init": ("counts_by_edition.*.original_scenarios",),
    "global-ioctl": ("counts.first_read_instruction_cases", "counts.gui_instruction_cases"),
    "global-profiles": ("execution.*.counts.save_slots", "execution.*.counts.load_slots"),
    "global-registers": ("counts.by_edition.*.original_scenarios",), "global-route": ("counts.*",),
    "global-smbus": ("counts.*.standalone_native_helpers", "counts.*.native_panel_refreshes"),
}

SUPPLEMENTAL = {
    "wrx90-a": ("host_application.paired_edit_integers", "host_application.execution_segments"),
    "wrx90-b": ("counts.original_integer_formatter_inputs_per_edition", "counts.original_row_formatter_inputs_per_edition"),
    "w790-a": ("counts.original_ctor_prefixes", "counts.original_grid_slices", "counts.original_qt_unsigned_conversions.*",
               "counts.original_caller_cap_slices", "counts.original_nested_refresh"),
    "w790-b": ("counts.original_constructor_address_prefixes", "counts.original_numeric_fragments", "counts.original_caller_handoffs"),
    "w790-d": ("counts.paired_scenarios", "counts.original_widget_geometry_fragments.*"),
    "w890-b": ("counts.unique_elf_qt_integer_format_replays", "counts.unique_pe_qt_integer_format_replays"),
    "w890-c": ("counts.native_target_constructor_sequences", "counts.distinct_original_Qt_uint_conversions", "counts.distinct_original_Qt_level_formatters"),
    "w890-d": ("counts.distinct_paired_fixtures", "counts.original_form_translation_entries", "counts.parse", "counts.distinct_original_qt_decimal_conversions"),
    "trx50-a": ("counts.original_panel_constructors", "counts.nested_original_amd_constructors", "counts.original_selector_initializer", "counts.original_status_tail_runs"),
    "trx50-c": ("editions.*.counts.original_constructor_presence_slices", "editions.*.counts.original_qstring_toUInt_calls"),
    "trx50-d": ("counts.original_retranslate_bodies",), "z790-c": ("archived_successful_channel_captures", "verified_rows"),
    "x870e-d": ("case_counts.complete_hob_lists", "case_counts.publisher_guid_copy_slices"),
    "global-ioctl": ("counts.port_source_fixture_cases.*",),
    "global-profiles": tuple("execution.*.counts." + field for field in (
        "amd_menu_runs", "title_and_initial_tab_slices", "form_field_binding_slices", "saved_path_init_slices",
        "visibility_suffix_runs", "qt_signed_conversions")),
    "global-registers": ("counts.offline_model_cases",),
}

EDITION_ORIGINALS = {
    "wrx90-edition": ("original_run_accounting.primary_behavior_runs",),
    "w790-edition": ("counts.original_full_action_runs", "counts.original_caller_only_slices"),
    "w890-edition": tuple("original_entry_and_nested_counts." + key for key in (
        "A/linux/board_refresh_entries", "A/linux/rail_refresh_entries", "A/windows/board_refresh_entries",
        "A/windows/rail_refresh_entries", "B/linux/board_refresh_entries", "B/windows/board_refresh_entries",
        "C/linux/button_entries", "C/linux/direct_refresh_entries", "C/windows/button_entries",
        "C/windows/direct_refresh_entries", "D/linux/router_button_entries", "D/windows/router_button_entries")),
    "trx50-edition": ("counts.original_successful_menu_dispatches", "counts.original_operation_scenarios"),
    "z790-edition": ("counts.fresh_original_scenarios",),
    "x870e-edition": ("application_ui.*.original_operations.*", *(
        "original_firmware_operations." + field for field in (
            "A_completed_smu_reply_sequences", "A_normal_mp5_cold_unpacks", "A_normal_smu_startup_packets",
            "B_completed_smu_publications", "C_completed_mp5_two_sample_sequences", "C_smu_packet_builder_runs",
            "D_dxe_a_lookups", "D_dxe_b_lookups", "D_pei_lookups"))),
    "wrx90-state": ("evidence.fresh_original_executions",), "w790-state": ("counts.new_original_runs",),
    "w890-state": ("evidence.fresh_original_executions",), "trx50-state": ("counts.new_original_executions",),
    "z790-state": ("counts.new_original_executions",), "x870e-state": ("counts.new_original_instruction_runs",),
}
MODEL_INPUTS = {
    "wrx90-edition": "counts.model_runs", "wrx90-state": "totals.public_cases",
    "w790-edition": "counts.actual_product_decodes", "w790-state": "counts.model_calls",
    "w890-edition": "counts.total_cpp_runs", "w890-state": "counts.model_calls",
    "trx50-edition": "counts.total_cpp_calls", "trx50-state": "counts.public_calls",
    "z790-edition": "counts.cpp_captures", "z790-state": "counts.scenarios",
    "x870e-edition": "compiled_comparison.total", "x870e-state": "counts.compiled_decoder_cases",
}
REUSED = {
    "wrx90-state": tuple(f"groups.{group}.public_cases" for group in (
        "A/original-service-receipts", "A/original-startup-receipts", "B/original-grid-receipts", "D/original-lifecycle-receipts")),
    "w790-state": ("counts.archived_paired_source_scenarios", "counts.native_comparisons_to_recorded_observations",
                   "counts.native_comparisons_to_older_split_clock_evidence"),
    "w890-state": ("groups.C/fixed-readback-examples.model_calls", "groups.D/fixed-original-examples.model_calls"),
    "trx50-state": ("distinct_source_records_referenced_by_cases.*",), "z790-edition": ("counts.reused_original_scenarios",),
    "z790-state": ("counts.fixed_output_comparisons",), "x870e-state": ("counts.model_cases_compared_with_archived_original_observations",),
}
COMPARISONS = {
    "wrx90-edition": ("counts.model_assertions",), "wrx90-state": ("totals.comparisons",),
    "w790-edition": ("counts.actual_comparison_assertions",), "w790-state": ("counts.assertions",),
    "w890-edition": ("counts.cpp_assertions",), "w890-state": ("counts.all_assertions",),
    "trx50-edition": ("counts.compared_output_records",), "trx50-state": ("counts.expected_value_assertions",),
    "z790-edition": ("counts.scalar_comparisons",), "z790-state": ("counts.assertions",),
    "x870e-edition": ("compiled_comparison.compared_scalar_values.*",), "x870e-state": ("counts.model_assertions",),
}
CROSS_MEASURES = {
    "boundary-w790-w890": ("counts.original_observation_records", None, "counts.public_capture_calls"),
    "boundary-wrx90-trx50": ("counts.original_scenarios", "counts.reused_original_scenarios", "counts.public_captures"),
    "boundary-intel": ("counts.fresh_original_calls", "counts.archived_original_samples", "counts.public_core_invocations"),
    "boundary-amd": ("counts.fresh_original_operations.*", "counts.reused_original_executions", "counts.public_calls"),
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def file_sha(path):
    return sha(path.read_bytes())


def text_sha(path):
    return sha(path.read_bytes().replace(b"\r\n", b"\n"))


def save(path, value):
    path.write_bytes((json.dumps(value, indent=2, ensure_ascii=False, allow_nan=False) + "\n").encode())


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unpack_elf(work):
    target = work / "octool.elf"
    if target.exists():
        require(file_sha(target) == ELF_HASH, f"existing {target} differs from the fixed release")
        return target
    with tempfile.TemporaryDirectory(prefix="elf-input-", dir=work) as temp:
        candidate = Path(temp) / target.name
        with ZipFile(ROOT / "dist/octool-linux.zip") as archive, archive.open("octool-linux/octool") as original, candidate.open("wb") as out:
            shutil.copyfileobj(original, out)
        require(file_sha(candidate) == ELF_HASH, "original ELF differs from the fixed release")
        if not target.exists():
            candidate.replace(target)
    return target


def original_arguments(name, elf, temp):
    if name in ("w790-a", "w790-d"):
        return [elf]
    if name == "w890-a":
        return [elf, "--pe", WINDOWS]
    if name in ("w890-b", "w890-c", "w890-d"):
        return ["--elf", elf, "--scratch", temp]
    if name in ("wrx90-b", "wrx90-c", "wrx90-d", "w790-b", "w790-c", "trx50-a", "trx50-b",
                "trx50-c", "trx50-d", "z790-a", "global-dialogs", "global-ec", "global-init",
                "global-profiles", "global-registers", "global-smbus"):
        return ["--elf", elf]
    return []


def environment(temp):
    temp.mkdir(parents=True, exist_ok=True)
    return dict(os.environ, TEMP=str(temp), TMP=str(temp), TMPDIR=str(temp), PYTHONDONTWRITEBYTECODE="1", PYTHONOPTIMIZE="0",
                PYTHONUTF8="1", PIP_CACHE_DIR=str(temp / "pip-cache"), UV_CACHE_DIR=str(temp / "uv-cache"))


def execute(script, arguments, work, log):
    command = [sys.executable, "-B", str(script), *map(str, arguments)]
    with log.open("wb") as stream:
        result = subprocess.run(command, cwd=ROOT, env=environment(work / "tmp"),
                                stdout=stream, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError(f"{script.name} exited {result.returncode}. See {log}")
    return command


def compare(tracked, generated):
    actual = generated.read_bytes()
    expected = tracked.read_bytes()
    require(actual.endswith(b"\n") and b"\r" not in actual, f"{generated.name} writer did not emit canonical LF")
    if expected != actual:
        offset = next((i for i, (a, b) in enumerate(zip(expected, actual)) if a != b), min(len(expected), len(actual)))
        raise ValueError(f"{tracked.name}: bytes differ at {offset}, archive {sha(expected)}, replay {sha(actual)}")
    return {"bytes": len(actual), "sha256": sha(actual)}


def generate(name, work, script, tracked, arguments, flag="--output"):
    # The generator must create its own new output. A stale successful file cannot satisfy this check.
    stamp = text_sha(script)
    dest = work / tracked.name
    with tempfile.TemporaryDirectory(prefix=name + "-", dir=work) as folder:
        candidate = Path(folder) / tracked.name
        command = execute(script, [*arguments, flag, candidate], work, work / (name + ".log"))
        require(text_sha(script) == stamp, f"{script.name} changed during generation")
        compare(tracked, candidate)
        candidate.replace(dest)
    command[-1] = str(dest)
    save(work / f"{name}.run.json", {"command": command, "script_sha256": stamp, "output_sha256": file_sha(dest)})
    return name


def original_run(name, work, elf):
    arguments = original_arguments(name, elf, work / "tmp")
    return generate(name, work, TOOLS / f"replay-r7-{name}.py", REPORTS / f"r7-{name}-rea.json", arguments)


def run_many(names, action, jobs):
    require(len(names) == len(set(names)), "duplicate generators in this run")
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        tasks = [(name, pool.submit(action, name)) for name in names]
        failures = []
        for name, task in tasks:
            try:
                print(task.result(), "passed", flush=True)
            except (OSError, ValueError, RuntimeError) as exc:
                failures.append(f"{name}: {exc}")
                print(failures[-1], file=sys.stderr, flush=True)
    if failures:
        raise SystemExit("\n".join(failures))


def inventory_run(work):
    script = TOOLS / "check-r7-panel-inventories.py"
    stamp = text_sha(script)
    sources = inventory_sources()
    log = work / "inventories.log"
    command = execute(script, [], work, log)
    lines = log.read_text(encoding="utf-8").splitlines()
    result = {}
    for board in BOARDS:
        report = REPORTS / f"r7-{board}-inventory.json"
        data = report.read_bytes()
        require(b"\r" not in data and data.endswith(b"\n"), f"{report.name} must use LF")
        require(lines.count(f"{board}: {sha(data)}  {report.name}") == 1, f"missing {board} inventory result")
        result[board] = sha(data)
    require(text_sha(script) == stamp, "inventory checker changed while running")
    require(sources == inventory_sources(), "an inventory observer changed while running")
    save(work / "inventories.run.json", {"command": command, "script_sha256": stamp, "outputs": result, "source_sha256_lf": sources})
    print(f"Verified {len(result)} platform inventories", flush=True)


def compile_probes(names, work, cxx, core):
    builds = {}
    for source in sorted({PROBE_SOURCE[name] for name in names if name in PROBE_SOURCE}):
        require(core and core.is_file(), "--core must be an integrated octool_core static archive")
        output = work / (source + (".exe" if os.name == "nt" else ""))
        cpp = TOOLS / (source + ".cpp")
        command = [str(cxx), "-std=c++11", "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wsign-conversion",
                   "-Igui/core", "-Icli", str(cpp), "cli/json.cpp", str(core), "-pthread"]
        if os.name == "nt":
            command.append("-Wl,--no-insert-timestamp")
        command.extend(["-o", str(output)])
        stamp = dict(command=command, archive_sha256=file_sha(core), source_sha256=text_sha(cpp),
                     json_cpp_sha256=text_sha(ROOT / "cli/json.cpp"))
        receipt = work / (source + ".build.json")
        if receipt.is_file() and output.is_file():
            previous = read(receipt)
            if previous == dict(stamp, binary_sha256=file_sha(output)):
                builds[source] = previous
                continue
        with (work / (source + ".build.log")).open("wb") as stream:
            subprocess.run(command, cwd=ROOT, env=environment(work / "tmp"), stdout=stream,
                           stderr=subprocess.STDOUT, check=True)
        require(file_sha(core) == stamp["archive_sha256"], "core archive changed during probe linking")
        builds[source] = dict(stamp, binary_sha256=file_sha(output))
        save(receipt, builds[source])
    return {name: Path(builds[source]["command"][-1]) for name, source in PROBE_SOURCE.items() if source in builds}


def review_arguments(name, work, probes, args):
    elf = work / "octool.elf"
    if name in ("w790-edition", "x870e-edition"):
        compiler = ["--cxx", args.cxx, "--scratch", work / "tmp"]
        if name == "w790-edition":
            return [*compiler, "--elf", elf]
        return [*compiler, "--core-library", args.core.resolve()] if args.core else compiler
    if name == "z790-state":
        require(sys.platform.startswith("linux"), "run the Z790 CLI state suite on Linux")
        require(bool(args.cli) == bool(args.z790_state_probe), "supply both Linux binaries or build both from source")
        binaries = (["--cli", args.cli, "--probe", args.z790_state_probe] if args.cli else
                    ["--build-dir", work / "z790-cli-build", "--build-jobs", str(args.jobs)])
        return [*binaries, "--scratch", work / "z790-state-inputs", "--root", ROOT,
                "--compiled-source-root", ROOT, "--build-scope", "integrated-product"]
    command = ["--probe", probes[name]]
    if name in ("wrx90-edition", "w890-edition", "trx50-edition", "z790-edition", "w790-state"):
        command.extend(["--elf", elf])
    if name == "w790-state":
        command.extend(["--pe", WINDOWS])
    if name == "w890-edition":
        command.extend(["--scratch", work / "tmp"])
    if name == "boundary-wrx90-trx50":
        command.extend(["--elf", elf, "--core-library", args.core.resolve()])
    if name == "boundary-w790-w890":
        command.extend(["--elf", elf, "--cxx", args.cxx, "--scratch", work / "tmp", "--archive", args.core.resolve(),
                        "--runtime-receipt", work / "boundary-w790-w890.runtime.json"])
    return command


def review_run(name, work, probes, args):
    script = TOOLS / f"check-r7-{name}.py"
    tracked = REPORTS / f"r7-{name}.json"
    arguments = review_arguments(name, work, probes, args)
    flag = "--report" if name == "z790-state" else "--output"
    artifacts = {}
    if name in probes:
        artifacts["probe"] = probes[name]
    if args.core and (name in probes or name == "x870e-edition"):
        artifacts["registered_library"] = args.core.resolve()
    hashes = {key: file_sha(path) for key, path in artifacts.items()}
    generate(name, work, script, tracked, arguments, flag)
    require(hashes == {key: file_sha(path) for key, path in artifacts.items()}, f"{name} compiled input changed during execution")
    receipt = work / f"{name}.run.json"
    save(receipt, dict(read(receipt), compiled_input_sha256=hashes))
    return name


def read(path):
    return json.loads(path.read_bytes())


def measures(data, paths):
    """Resolve explicit numeric ledger fields, retaining each expanded edition and unit."""
    values = {}
    for path in paths:
        nodes = [((), data)]
        for key in path.split("."):
            nodes = [(prefix + (child,), value[child]) for prefix, value in nodes
                     for child in (value.keys() if key == "*" else (key,))]
        for prefix, value in nodes:
            require(type(value) is int and value >= 0, f"expected an unsigned count at {'.'.join(prefix)}")
            values[".".join(prefix)] = value
    return values


def fixed_inputs():
    zip_path = ROOT / "dist/octool-linux.zip"
    fdir = ROOT / "build/firmware-input"
    cap = (ROOT.parent / "BIOS-Parametrorum-Praedefinitorum/bios_raw/asus-pro-ws-wrx90e-sage-se"
           / "Pro-WS-WRX90E-SAGE-SE-ASUS-1405.CAP")
    files = dict(linux_zip=zip_path, windows=WINDOWS, qtcore=WINDOWS.with_name("Qt5Core.dll"),
                 qtwidgets=WINDOWS.with_name("Qt5Widgets.dll"), wrx90_cap=cap,
                 x870e_cap=fdir / "ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP", smu=fdir / "smu-62-54-body.bin",
                 mp5=fdir / "mp5-62-54-body.bin")
    ioctl = read(REPORTS / "r7-global-ioctl-rea.json")
    expected = dict(read(REPORTS / "r6-evidence-audit.json")["original_sha256"], linux_zip=ioctl["package"]["sha256"],
                    qtwidgets=read(REPORTS / "r7-global-dialogs-rea.json")["sources"]["qtwidgets"]["sha256"])
    result = {name: {"bytes": path.stat().st_size, "sha256": file_sha(path)} for name, path in files.items()}
    with ZipFile(zip_path) as archive:
        for name, member in [("elf", "octool"), *((mod, mod) for mod in sorted(ioctl["packaged_modules"]))]:
            data = archive.read("octool-linux/" + member)
            result[name] = dict(bytes=len(data), sha256=sha(data))
            if name != "elf":
                expected[name] = ioctl["packaged_modules"][name]["sha256"]
    mbec, *_ = runpy.run_path(str(TOOLS / "replay-r4-wrx90-tmc-firmware.py"))["firmware"](cap)
    result["mbec"] = dict(bytes=len(mbec), sha256=sha(mbec))
    require({k: v["sha256"] for k, v in result.items()} == expected, "fixed original source identities differ")
    return dict(sorted(result.items()))


def product_fingerprint():
    entries = {}
    code_extensions = {".c", ".cpp", ".h", ".hpp", ".pri", ".pro"}
    for directory in ("gui", "cli", "port"):
        for path in (ROOT / directory).rglob("*"):
            name = path.relative_to(ROOT)
            if path.is_file() and path.suffix in code_extensions and "tests" not in name.parts and path.name not in ("tests.cpp", "tests.h"):
                entries[name.as_posix()] = text_sha(path)
    for path in (ROOT / "analysis/fixtures").glob("r7-*"):
        if path.is_file():
            entries[path.relative_to(ROOT).as_posix()] = text_sha(path) if path.suffix == ".json" else file_sha(path)
    contents = "".join(f"{stamp}  {path}\n" for path, stamp in sorted(entries.items())).encode()
    return {"code_and_fixture_paths": len(entries), "sha256": sha(contents)}


def archive_bytes(name, work, script, report):
    receipt = read(work / (name + ".run.json"))
    data = compare(report, work / report.name)
    require(receipt["script_sha256"] == text_sha(script) and receipt["output_sha256"] == data["sha256"],
            f"{name} script or output changed since its successful run")
    return {"report": report.relative_to(ROOT).as_posix(), **data, "verifier": script.relative_to(ROOT).as_posix(),
            "verifier_sha256_lf": receipt["script_sha256"], "reproduce": portable_command(receipt["command"], work)}


def portable_command(command, work):
    if isinstance(command, str):
        command = command.split()
    if Path(command[2]).name == "check-r7-z790-state.py":
        return ["python", "-B", "analysis/tools/check-r7-z790-state.py", "--build-dir", "$WORK/z790-cli-build",
                "--root", ".", "--compiled-source-root", ".", "--scratch", "$WORK/z790-state-inputs",
                "--report", "$WORK/r7-z790-state.json", "--build-scope", "integrated-product"]
    result = ["python", "-B"]
    core_flags = {"--core-library", "--archive", "--public-core"}
    for pos in range(2, len(command)):
        word = command[pos]
        if command[pos - 1] == "--cxx":
            result.append("$CXX")
        elif command[pos - 1] == "--probe":
            result.append("$PROBE")
        elif command[pos - 1] in core_flags:
            result.append("$CORE")
        elif Path(word).is_absolute():
            path = Path(word)
            if path.is_relative_to(work):
                result.append("$WORK/" + path.relative_to(work).as_posix())
            elif path.is_relative_to(ROOT):
                result.append(path.relative_to(ROOT).as_posix())
            elif path == WINDOWS:
                result.append("../octool-windows/Tool.exe")
            else:
                raise ValueError("unidentified absolute command argument " + word)
        else:
            result.append(word)
    return result


def collect_original(name, work):
    report = REPORTS / f"r7-{name}-rea.json"
    row = archive_bytes(name, work, TOOLS / f"replay-r7-{name}.py", report)
    data = read(report)
    groups = measures(data, ORIGINAL_GROUPS[name])
    row.update(fresh_original_operations=sum(groups.values()), counted_operations=groups)
    reported = {"w790-a": "counts.original_qt_metacall", "w890-a": "counts.original_replays",
                "trx50-b": "original_instruction_cases", "z790-b": "counts.original_scenarios",
                "x870e-d": "case_counts.original_lookup_calls", "global-init": "original_scenarios",
                "global-registers": "counts.original_scenarios", "global-route": "total_original_invocations"}
    if name in reported:
        require(row["fresh_original_operations"] == sum(measures(data, (reported[name],)).values()), f"{name} operation total")
    if name == "wrx90-a":
        host = data["host_application"]
        require(sum(data["counts"].values()) == data["original_scenarios"] and
                host["original_conversion_cases"] == 2 * host["paired_edit_integers"], "WRX90E paired host and firmware totals")
    if name.startswith("x870e-"):
        require(data["same_boot_verified"] is False and data["mp5_commit_verified"] is False, f"{name} firmware provenance")
    if name in SUPPLEMENTAL:
        row["supplemental_measures_excluded_from_total"] = measures(data, SUPPLEMENTAL[name])
    if name == "z790-c":
        require(row["fresh_original_operations"] == 0 and data["archived_successful_channel_captures"] == len(data["pages"])
                and data["verified_rows"] == sum(len(p["rows"]) for p in data["pages"]), "Z790 C archived display accounting")
    return row


def collect_review(name, work):
    report = REPORTS / f"r7-{name}.json"
    row = archive_bytes(name, work, TOOLS / f"check-r7-{name}.py", report)
    data = read(report)
    groups = measures(data, EDITION_ORIGINALS[name])
    cases = measures(data, (MODEL_INPUTS[name],))
    row.update(fresh_original_operations=sum(groups.values()), counted_operations=groups,
               compiled_product_cases=sum(cases.values()), product_count_field=MODEL_INPUTS[name],
               comparison_measures=measures(data, COMPARISONS[name]))
    if name in REUSED:
        row["archived_observation_measures"] = measures(data, REUSED[name])
    source = PROBE_SOURCE.get(name, "r7-" + name + "-probe")
    row["probe_source"] = f"analysis/tools/{source}.cpp"
    row["probe_source_sha256_lf"] = text_sha(ROOT / row["probe_source"])
    if name == "z790-state":
        require(data["probe_source_sha256_lf"] == row["probe_source_sha256_lf"], "Z790 measured probe source differs")
        for path, expected in data["compiled_source_sha256"].items():
            require(text_sha(ROOT / path) == expected, f"Z790 compiled source moved since the Linux run: {path}")
        row["compiled_input_sha256"] = data["binary_sha256"]
    else:
        row["compiled_input_sha256"] = read(work / (name + ".run.json"))["compiled_input_sha256"]
    return row


def inventory_sources():
    folder = TOOLS / "r7_panel_inventory"
    return {p.relative_to(folder).as_posix(): text_sha(p) for p in sorted(folder.rglob("*")) if p.suffix in (".py", ".json")}


def inventory_results(work):
    receipt = read(work / "inventories.run.json")
    checker = TOOLS / "check-r7-panel-inventories.py"
    require(receipt["script_sha256"] == text_sha(checker), "panel inventory checker changed since regeneration")
    require(receipt["source_sha256_lf"] == inventory_sources(), "inventory observation sources changed since regeneration")
    rows = {}
    for board in BOARDS:
        path = REPORTS / f"r7-{board}-inventory.json"
        require(receipt["outputs"][board] == file_sha(path), f"{board} inventory changed since regeneration")
        rows[board] = dict(report=path.relative_to(ROOT).as_posix(), bytes=path.stat().st_size, sha256=file_sha(path),
                           counts=read(path)["counts"])
    return {"verifier": checker.relative_to(ROOT).as_posix(), "verifier_sha256_lf": text_sha(checker),
            "observer_sources_sha256_lf": receipt["source_sha256_lf"], "platforms": rows}


def firmware_run(work):
    script = TOOLS / "check-r7-firmware-audit.py"
    report = REPORTS / "r7-firmware-audit.json"
    script_sha = text_sha(script)
    report_sha = file_sha(report)
    command = execute(script, ["--check", report, "--scratch", work / "tmp"], work, work / "firmware-audit.log")
    require(script_sha == text_sha(script) and report_sha == file_sha(report), "firmware audit changed during verification")
    save(work / "firmware-audit.run.json", dict(command=command, script_sha256=script_sha, output_sha256=report_sha))
    print("Verified the independent firmware decoder receipt", flush=True)


def firmware_result(work):
    script = TOOLS / "check-r7-firmware-audit.py"
    path = REPORTS / "r7-firmware-audit.json"
    run = read(work / "firmware-audit.run.json")
    doc = read(path)
    require(text_sha(script) == run["script_sha256"] and file_sha(path) == run["output_sha256"], "firmware receipt drift")
    names = {"wrx90-a", "x870e-a", "x870e-b", "x870e-c", "x870e-d"}
    require(set(doc["reproduction"]["replays"]) == names, "firmware replay coverage")
    require(sum(doc["sleigh"]["counts"].values()) == doc["sleigh"]["total"], "SLEIGH aggregate")
    native = doc["native_source_windows"]
    qt = doc["reproduction"]["qt_census"]
    return dict(report=path.relative_to(ROOT).as_posix(), sha256=file_sha(path),
                verifier=script.relative_to(ROOT).as_posix(), verifier_sha256_lf=text_sha(script),
                reproduce=portable_command(run["command"], work), original_reports_already_counted=sorted(names),
                source_record_occurrences=sum(item["record_count"] for item in doc["track_source_windows"].values()),
                application_byte_windows=sum(batch[abi]["count"] for batch in native["batches"].values() for abi in ("elf", "windows")),
                uefi_instruction_windows=len(native["uefi"]["windows"]), qt_census_sha256_lf=qt["lf_sha256"],
                independent_decoder_instructions=doc["sleigh"]["counts"], sleigh_total=doc["sleigh"]["total"],
                mode="Verified the archived Ghidra decodes against the fixed original bytes.")


def public_w790(work):
    archived = {kind: read(REPORTS / f"r7-w790-{kind}.json") for kind in ("edition", "state")}
    paths = {kind: work / f"w790-{kind}-public.json" for kind in archived}
    public = {kind: read(path) for kind, path in paths.items()}
    edition = public["edition"]
    require(edition["entry"] == "decodeBoardPanelCapture" and dict(archived["edition"], entry=edition["entry"]) == edition,
            "W790 public and direct edition comparisons differ")
    direct, routed = archived["state"], public["state"]
    require(routed["entry"] == "public capture/edit functions in the integrated board core", "W790 public state entry")
    require(direct["by_group"].keys() == routed["by_group"].keys() and all(
        direct["by_group"][key] == value for key, value in routed["by_group"].items() if key != "board_isolation"),
        "W790 public and direct state comparison groups differ")
    extra = routed["counts"]["model_calls"] - direct["counts"]["model_calls"]
    require(extra == routed["counts"]["rejected"] - direct["counts"]["rejected"] ==
            routed["by_group"]["board_isolation"]["model_calls"] - direct["by_group"]["board_isolation"]["model_calls"],
            "W790 public routing supplement count")
    return dict(edition_sha256=file_sha(paths["edition"]), state_sha256=file_sha(paths["state"]),
                repeated_edition_cases=edition["counts"]["actual_product_decodes"], repeated_state_cases=direct["counts"]["model_calls"],
                additional_public_board_routing_rejections=extra, state_public_calls=routed["counts"]["model_calls"])


def run_w790_variants(work, args):
    require(args.core and args.core.is_file(), "an integrated --core is required for the public W790 checks")
    unpack_elf(work)
    probes = compile_probes(("w790-state",), work, args.cxx, args.core.resolve())
    for kind, flag in (("edition", ["--public-core", args.core.resolve()]), ("state", ["--public"])):
        name = "w790-" + kind
        script = TOOLS / f"check-r7-{name}.py"
        arguments = review_arguments(name, work, probes, args)
        path = work / f"{name}-public.json"
        execute(script, [*arguments, *flag, "--output", path], work, work / f"{name}-public.log")
    print(json.dumps(public_w790(work)), flush=True)


def import_linux_run(work, serial):
    """Import exact output from a separate Linux run of the CLI-file checker."""
    lines = serial.read_bytes().splitlines()
    require(b"R7-GUEST-EXIT=0" in lines, "Linux guest did not finish successfully")
    def marker(key):
        prefix = b"R7-EVIDENCE-" + key + b"="
        matches = [line[len(prefix):] for line in lines if line.startswith(prefix)]
        require(len(matches) == 1 and matches[0], "missing or duplicate Linux output " + key.decode())
        return matches[0]
    name = "z790-state"
    script = TOOLS / f"check-r7-{name}.py"
    stamp = marker(b"SCRIPT").decode("ascii")
    require(stamp == text_sha(script), "Linux copy of the checker differs")
    tracked = REPORTS / f"r7-{name}.json"
    inflater = zlib.decompressobj()
    data = inflater.decompress(base64.b64decode(marker(b"REPORT"), validate=True), tracked.stat().st_size + 1)
    require(inflater.eof and not inflater.unused_data and data == tracked.read_bytes(), "Linux report differs from tracked bytes")
    require(marker(b"SHA256").decode("ascii") == sha(data), "Linux report transfer digest mismatch")
    path = work / f"r7-{name}.json"
    result = json.loads(data)
    require(result["build_scope"] == "integrated-product" and result["compiled_source_sha256"]
            and set(result["binary_sha256"]) == {"cli", "probe"}, "Linux build provenance is incomplete")
    path.write_bytes(data)
    compare(tracked, path)
    save(work / f"{name}.run.json", dict(command=marker(b"COMMAND").decode("utf-8"), script_sha256=stamp,
                                        output_sha256=sha(data), serial_log_sha256=file_sha(serial)))


def collect_cross(name, work):
    report = REPORTS / f"r7-{name}.json"
    row = archive_bytes(name, work, TOOLS / f"check-r7-{name}.py", report)
    data = read(report)
    observed, prior, model = CROSS_MEASURES[name]
    fresh = measures(data, (observed,))
    fields = {**fresh, **measures(data, (model,))}
    previous = 0
    if prior:
        fields.update(measures(data, (prior,)))
        previous = fields[prior]
    else:
        # All four categories originate in this run of its fixed ELF/PE observer.
        measured = measures(data, ("counts.original_menu_calls", "counts.original_primary_apply_calls",
                                   "counts.original_VRM_trials", "counts.original_form_translations"))
        require(sum(measured.values()) == sum(fresh.values()), "workstation original observation provenance")
    cpp = TOOLS / (PROBE_SOURCE[name] + ".cpp")
    row.update(fresh_original_operations=sum(fresh.values()), reused_original_observations=previous,
               compiled_product_cases=fields[model], counted_fields=fields, probe_source=cpp.relative_to(ROOT).as_posix(),
               probe_source_sha256_lf=text_sha(cpp), reported_counts=data["counts"],
               compiled_input_sha256=read(work / (name + ".run.json"))["compiled_input_sha256"])
    return row


def collect(work):
    platform = {name: collect_original(name, work) for name in PLATFORM}
    shared = {name: collect_original(name, work) for name in GLOBAL}
    inventories = inventory_results(work)
    reviews = {name: collect_review(name, work) for name in REVIEWS}
    cross = {name: collect_cross(name, work) for name in CROSS}
    firmware = firmware_result(work)
    supplement = public_w790(work)
    products = {}
    for name in (*PLATFORM, "global-host", "global-bus", "global-route", "global-profiles"):
        report = REPORTS / f"r7-{name}-sim.json"
        read(report)
        products[name] = {"report": report.relative_to(ROOT).as_posix(), "sha256_lf": text_sha(report)}
    def total(group, key):
        return sum(row[key] for row in group.values())
    totals = dict(platform_original_reports=len(platform), global_original_reports=len(shared),
                  baseline_inventories=len(inventories["platforms"]), compiled_edition_state_reports=len(reviews),
                  compiled_cross_board_reports=len(cross), exact_report_byte_comparisons=len(platform) + len(shared) + len(inventories["platforms"]) + len(reviews) + len(cross),
                  report_byte_discrepancies=0, platform_primary_original_operations=total(platform, "fresh_original_operations"),
                  global_primary_original_operations=total(shared, "fresh_original_operations"),
                  edition_state_primary_original_operations=total(reviews, "fresh_original_operations"),
                  edition_state_compiled_product_cases=total(reviews, "compiled_product_cases"),
                  cross_board_primary_original_operations=total(cross, "fresh_original_operations"),
                  cross_board_archived_samples=total(cross, "reused_original_observations"),
                  cross_board_compiled_product_cases=total(cross, "compiled_product_cases"),
                  firmware_independent_decoder_instructions=firmware["sleigh_total"], indexed_product_simulation_reports=len(products))
    return dict(schema="octool.r7.evidence-audit.v1", baseline="ef0846966ca380b03d87546c1da618b506dde429",
                implementation_commit=IMPLEMENTATION, implementation_tree=IMPLEMENTATION_TREE,
                product_fingerprint=product_fingerprint(), verifier_sha256_lf=text_sha(Path(__file__)),
                hardware_accessed=False, totals=totals, fixed_inputs=fixed_inputs(),
                count_scope=[
                    "Each original report contributes one independent generation. The counted paths identify the exact operation and edition. An operation can be a normal UI action, fixed firmware sequence, or separately invoked helper. Individual instruction visits and nested calls have their own source counters.",
                    "The six inventories describe the earlier baseline. Their platform-specific counts include metadata, native calls and observations with different units.",
                    "Edition and state cases count one complete run per suite. The archived observation fields retain their source units, including distinct captures and repeated C++ comparisons. Comparisons of fields, ordered records and scalar properties are recorded separately.",
                    "The Z790 C report rechecks four prior channel displays and two original publication windows. It contributes zero new original executions. The firmware verifier independently cross-checks five original reports already included above.",
                    "Cross-board reports exercise additional mixed sequences. Their native calls, observation reuse and compiled product cases have separate totals. Historical compiler repetitions and the supplementary W790 public reruns are excluded from those totals.",
                    "The 28 implementation report digests identify the delivered simulation evidence. Their previously published test counts are excluded from this replay audit."],
                digest_scope="Generated JSON and the corresponding tracked JSON must be identical UTF-8 bytes ending in LF. Fixed images use their source bytes. Verifier source and the implementation report index use LF for repository text.",
                reproduce={
                    "work": "Use one private directory beneath .tmp-codex as $WORK. Run from the repository root with the fixed inputs and Python replay dependencies available.",
                    "product": "Set $CORE to the registered octool_core static library and $CXX to its matching compiler. The W790/W890 cross-board report identifies the measured timestamp-free host probe and Clang build. The Z790 state verifier can build both Linux binaries from the ordinary source checkout using --build-dir.",
                    "host_commands": [
                        "python -B analysis/tools/check-r7-evidence.py originals --work $WORK",
                        "python -B analysis/tools/check-r7-evidence.py inventories --work $WORK",
                        "python -B analysis/tools/check-r7-evidence.py reviews --work $WORK --cxx $CXX --core $CORE --only " +
                        " ".join(name for name in REVIEWS if name != "z790-state"),
                        "python -B analysis/tools/check-r7-evidence.py cross --work $WORK --cxx $CXX --core $CORE",
                        "python -B analysis/tools/check-r7-evidence.py w790-public --work $WORK --cxx $CXX --core $CORE",
                        "python -B analysis/tools/check-r7-evidence.py firmware --work $WORK"],
                    "linux_command": "python3 -B analysis/tools/check-r7-evidence.py reviews --work $WORK --only z790-state",
                    "linux_state": "Use Ubuntu 24.04 x86-64, CMake 3.28.3 and GCC/G++ 13.3.0 for the recorded binary hashes. The Linux stage builds both programs from source. Copy its r7-z790-state.json and z790-state.run.json into the host audit directory.",
                    "compare": "python -B analysis/tools/check-r7-evidence.py collect --work $WORK --check docs/validation/r7-evidence-audit.json"},
                platform_originals=platform, shared_originals=shared, panel_inventories=inventories,
                edition_and_state=reviews, cross_board=cross, w790_public_routing_supplement=supplement,
                independent_firmware_audit=firmware, implementation_report_index=products)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", choices=("originals", "inventories", "reviews", "cross", "firmware", "w790-public", "import-linux", "collect"))
    parser.add_argument("--work", type=Path, required=True, help="private audit directory beneath .tmp-codex")
    parser.add_argument("--jobs", type=int, default=1, choices=range(1, 9))
    parser.add_argument("--only", nargs="+", help="specific reports to regenerate in this stage")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"), help="GNU-compatible C++ compiler for probes")
    parser.add_argument("--core", type=Path, help="fully registered octool_core static library")
    parser.add_argument("--cli", type=Path, help="Linux octool-cli built from the integrated product")
    parser.add_argument("--z790-state-probe", type=Path, help="Linux batch probe linked to the same CLI command library")
    parser.add_argument("--guest-log", type=Path, help="successful offline Linux guest log containing the Z790 report and its digest")
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--output", type=Path, help="write the complete audit after all stages have passed")
    output.add_argument("--check", type=Path, help="compare the complete audit with an existing canonical file")
    args = parser.parse_args()
    work = args.work.resolve()
    require((ROOT / ".tmp-codex").resolve() in work.parents, "work must be inside the project .tmp-codex directory")
    work.mkdir(parents=True, exist_ok=True)
    require(sys.flags.optimize == 0, "run without Python optimization to keep every observer assertion active")
    if args.stage == "inventories":
        inventory_run(work)
    elif args.stage == "firmware":
        firmware_run(work)
    elif args.stage == "w790-public":
        run_w790_variants(work, args)
    elif args.stage == "import-linux":
        require(args.guest_log is not None, "--guest-log is required for Linux import")
        import_linux_run(work, args.guest_log)
    elif args.stage == "collect":
        require(args.output or args.check, "collect requires --output or --check")
        report = collect(work)
        if args.output:
            save(args.output, report)
        else:
            candidate = work / "r7-complete-audit.json"
            save(candidate, report)
            compare(args.check, candidate)
        print(json.dumps(report["totals"], sort_keys=True), flush=True)
    elif args.stage in ("reviews", "cross"):
        group = REVIEWS if args.stage == "reviews" else CROSS
        names = args.only or group
        require(set(names) <= set(group), "unknown report in group")
        if set(names) & ELF_REVIEW_ARGUMENT:
            unpack_elf(work)
        probes = compile_probes(names, work, args.cxx, args.core.resolve() if args.core else None)
        run_many(names, lambda name: review_run(name, work, probes, args), args.jobs)
    else:
        names = args.only or PLATFORM + GLOBAL
        require(set(names) <= set(PLATFORM + GLOBAL), "unknown original report")
        elf = unpack_elf(work)
        run_many(names, lambda name: original_run(name, work, elf), args.jobs)


if __name__ == "__main__":
    main()
