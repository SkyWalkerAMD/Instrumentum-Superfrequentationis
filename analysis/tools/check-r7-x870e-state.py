#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise only the offline X870E product capture decoders on bounded states.

Link r7-x870e-state-probe.cpp and cli/json.cpp to the registered octool_core
with gui/core and cli on the include path. Run this script with --probe PATH
and either --output or --check. Only the fixed known source windows below are
read from the originals. No negative inputs are submitted to original software.
"""
import argparse
from collections import Counter
from copy import deepcopy
from dataclasses import dataclass
import hashlib
import itertools
import json
import math
from pathlib import Path
import runpy
import struct
import subprocess
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[2]
FIX = ROOT / "analysis/fixtures"
DOC = ROOT / "docs/validation"
W = 0xffffffff
VERSIONS = {0x620105: 1828, 0x620205: 2452}
PROVENANCE = {"same_boot_verified": False, "mp5_commit_verified": False}
RATE_FLAGS = {**PROVENANCE, "physical_unit_verified": False, "physical_core_binding_verified": False,
              "counter_event_verified": False, "timer_hz_verified": False,
              "runtime_write_enabled": False, "hardware_accessed": False}
POLICY_FLAGS = {**PROVENANCE, "physical_rail_verified": False, "runtime_write_enabled": False,
                "acquisition_status_verified": False}
HOB_FLAGS = {**PROVENANCE, "installed_dxe_provider_verified": False, "pointer_dereferenced": False,
             "physical_core_binding_verified": False, "hardware_accessed": False}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def compact(obj):
    return json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False)


def verify(condition, message):
    if not condition:
        raise AssertionError(message)


def fixture(name):
    return json.loads((FIX / ("r7-x870e-" + name + ".json")).read_bytes())


def u32(data, at):
    return struct.unpack_from("<I", data, at)[0]


def word(value):
    return f"0x{value:08x}"


def bits(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def value(raw):
    return struct.unpack("<f", struct.pack("<I", raw))[0]


def f32(number):
    return value(bits(number))


def flags_as_text(flags):
    return {name: str(flag).lower() for name, flag in flags.items()}


@dataclass
class Case:
    group: str
    name: str
    mode: str
    payload: object
    expected: dict
    reference: bool = False

    def wire(self):
        if isinstance(self.payload, bytes):
            text = self.payload.hex()
        elif isinstance(self.payload, str):
            text = self.payload
        else:
            text = compact(self.payload)
        return (self.mode + "\t" + text + "\n").encode("ascii")


def source_inputs(args, reports):
    """Verify four existing code anchors, the two flat images, and their CAP slices."""
    src = runpy.run_path(str(ROOT / "analysis/tools/check-r4-evidence.py"))["Source"]
    a, d = reports["a"], reports["d"]
    with ZipFile(args.linux_zip) as archive:
        elf = archive.read("octool-linux/octool")
    anchors = {}
    for name, data in (("elf", elf), ("windows", args.windows.read_bytes())):
        entry = a["application"][name]
        image = src(name, data, entry["sha256"])
        rows = []
        for label, location, encoded in [
            ("C0 Residency reference", entry["rva"], entry["bytes"]),
            ("X870 VRM label reference", d["applications"][name]["lea_rva"], d["applications"][name]["bytes"])
        ]:
            reference = bytes.fromhex(encoded)
            verify(image.read(int(location, 16), len(reference)) == reference, f"{name} {location} changed")
            rows.append({"context": label, "rva": location, "bytes": encoded})
        anchors[name] = {"sha256": entry["sha256"], "windows": rows}
    cap = (args.firmware_dir / "ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP").read_bytes()
    verify(sha(cap) == a["capsule_sha256"], "Unexpected BIOS capsule")
    extract = runpy.run_path(str(ROOT / "analysis/tools/firmware-granite-input.py"))["extract"]
    images = {}
    for key in ("smu", "mp5"):
        item = a["sources"][key]
        data = (args.firmware_dir / f"{key}-62-54-body.bin").read_bytes()
        verify(sha(data) == item["sha256"], key + " digest")
        unpacked, provenance = extract(cap, key)
        verify(unpacked == data and provenance["capsule_offsets"] == [int(n, 16) for n in item["capsule_offsets"]],
               key + " CAP image")
        images[key] = data
    # The image contains five u32 values in each table followed by five fallback bytes.
    smu = images["smu"]
    tables = list(zip(*(struct.unpack_from("<5I", smu, at) for at in (0xd224, 0xd210, 0xd238)),
                      smu[0xd24c:0xd251]))
    return tables, u32(images["mp5"], 0x7cac), anchors


def board_expected(**fields):
    return {"status": "ok", "editors": 0, "fields": {**fields, **flags_as_text(PROVENANCE)}}


def a_cases(tables, parameter, report):
    cold = fixture("a-cold")
    alternate = fixture("a-cold-alternate")
    pm = fixture("a-pm-ready")

    def reply(events):
        return {**pm, "inputs": {**pm["inputs"], "events": events}}

    def select(query):
        return {"op": "select", "id_word": word(query)}

    def cold_input(words, index):
        return {**cold, "inputs": {**cold["inputs"], "source_words": words, "record_index": index}}

    expected_image = dict(image_parameter_bits=word(parameter), unpacker_wrote_parameter="false",
                          runtime_calibration_source="unresolved")
    copies = report["cold_observations"][0]["two_derived_copy_bits"]
    # Build the input as a byte stream and read independent 3-byte groups for the expected output.
    for name, tail in (("zero", bytes(480)), ("stride", bytes((i * 37 + 147) % 256 for i in range(480)))):
        header = list(struct.unpack("<7I", bytes((255 - i * 7) % 256 for i in range(28))))
        stored = header + list(struct.unpack("<120I", tail))
        decoded = header + [int.from_bytes(tail[i:i + 3], "little") for i in range(0, len(tail), 3)]
        last = max([6] + [i for i in range(7, len(decoded)) if decoded[i]])
        for i, expected in enumerate(decoded):
            yield Case("A cold bytes", f"{name}/{i}", "A", cold_input(stored, i), board_expected(
                **expected_image, cold_unpacker_entered="true", record_index=str(i), record_word=word(expected),
                record_tail_index=str(last), record_word_count="167", source_word_count="127",
                coefficient_copy_1=copies[0], coefficient_copy_2=copies[1]))
    for i in range(160):
        last_only = bytearray(480)
        last_only[3 * i + (i % 3)] = 0x81
        stored = [0] * 7 + list(struct.unpack("<120I", last_only))
        yield Case("A cold last nonzero", str(i), "A", cold_input(stored, 7 + i), board_expected(
            **expected_image, record_tail_index=str(7 + i), record_word=word(0x81 << (8 * (i % 3)))))
    yield Case("A original alternate", "zero-presence", "A", alternate, board_expected(
        **expected_image, cold_unpacker_entered="false", packet_mode="1", record_word_count="0",
        source_word_count="0"), True)

    # The archived sequence includes successful queries between misses; retain its order.
    events = []
    for n, obs in enumerate(report["selection"]["observations"]):
        events.append(select(int(obs["transport_word"], 16)))
        yield Case("A original selectors", str(n), "A", reply(list(events)), board_expected(
            selector_row=str(obs["selector"]), selector_valid=str(bool(obs["valid"])).lower(),
            selector_id=f"0x{int(obs['stored_id'], 16):04x}", external_reply_producer="unresolved"), True)
    # Every low halfword in the table's interval plus one on either side, with two high halfwords.
    start = min(x for lo, hi, alias, _ in tables for x in (lo, hi, alias) if x) - 1
    end = max(x for lo, hi, alias, _ in tables for x in (lo, hi, alias)) + 1
    for short, high in itertools.product(range(start, end + 1), (0, 0xd123)):
        previous = high % len(tables)
        match = next((i for i, (lo, hi, alias, _) in enumerate(tables)
                      if lo <= short <= hi or (alias and alias == short)), None)
        sequence = [select(tables[previous][0]), select((high << 16) | short), {"op": "enable"}]
        rows = f"{previous},{'miss' if match is None else match}"
        yield Case("A selector interval", f"{short:x}/{high:x}", "A", reply(sequence), board_expected(
            selector_row=str(previous if match is None else match), selection_rows=rows,
            selector_id=f"0x{short:04x}", selector_valid=str(match is not None).lower(),
            enable_replies="255" if match is None else "1", pending="false",
            external_reply_producer="unresolved"))

    request = pm["inputs"]["events"][3]
    prior = pm["inputs"]["prior_pm_294_bits"]
    for first, next_id, polls, completion in itertools.product(range(5), [row[0] for row in tables] + [end],
                                                               (0, 1, 3), ("pending", "denied", "zero", "positive")):
        new = next((i for i, row in enumerate(tables) if row[0] == next_id), None)
        retained = first if new is None else new
        events = [select(tables[first][0]), {"op": "enable"}, {"op": "countdown", "ticks": 5}, request,
                  select(next_id), {"op": "enable"}] + [{"op": "reply", "status": word(0)}] * polls
        codes = ["3"] * polls
        reads = ["submit-status"] + ["reply-status"] * polls
        pm_raw, fallback, mirror = prior, [first], word(bits(tables[first][3]))
        if completion != "pending":
            reads.append("reply-status")
            if completion == "denied":
                events.append({"op": "reply", "status": word(0x100)})
                codes.append("2")
            else:
                upper = 0 if completion == "zero" else 33
                arg = (upper << 24) | 0x2a1234
                events.append({"op": "reply", "status": word(1), "first_word": word(arg), "second_word": word(0)})
                reads.extend(("first-word", "second-word"))
                codes.append("1")
                pm_raw = word(bits(upper * f32(0.1)))
                if upper == 0:
                    fallback.append(retained)
                    mirror = word(bits(tables[retained][3]))
                else:
                    mirror = pm_raw
        yield Case("A pending and reselect", f"{first}/{next_id:x}/{polls}/{completion}", "A", reply(events),
                   board_expected(selector_row=str(retained), selector_valid=str(new is not None).lower(),
                                  pm_fallback_rows=",".join(map(str, fallback)), pm_294_bits=pm_raw, mirror_bits=mirror,
                                  pending=str(completion == "pending").lower(), reply_codes=",".join(codes),
                                  ordered_reads=",".join(reads), external_reply_producer="unresolved"))

    bad = {"status": "invalid", "fields": {}, "editors": 0}
    for n in range(129):
        if n != 127:
            yield Case("A denied cold lengths", str(n), "A", cold_input([0] * n, 0), bad)
    for i in (-1, 167, 168):
        yield Case("A denied record indices", str(i), "A", cold_input([0] * 127, i), bad)
    for length in (0, 1, 63, 64, 65):
        cap = reply([select(tables[0][0])] * length)
        expected = board_expected(selector_row="0", pending="false") if 1 <= length <= 64 else bad
        yield Case("A event count", str(length), "A", cap, expected)
    for name, events in (("early-submit", [select(tables[0][0]), {"op":"enable"}, request]),
                         ("reply-missing-word", pm["inputs"]["events"][:-1] + [{"op":"reply","status":word(1),
                                                                                "first_word":word(1)}])):
        yield Case("A denied transitions", name, "A", reply(events), bad)
    for cap in (cold, pm):
        yield Case("A read-only fields", cap["action"], "X", cap, bad)
        for key, invalid in (("pci_vendor", 0x8086), ("dmi_product", "Different board")):
            yield Case("A board identity", f"{cap['action']}/{key}", "A", {**cap, key: invalid}, bad)


def pm_input(raw, version, **extras):
    return {"format":"octool-amd-pm", "schema":1, "version":word(version), "captured_bytes":len(raw),
            "raw_hex":raw.hex(), "bclk_mhz":None, **extras}


def common_words(raw):
    result = dict(PROVENANCE)
    for index in (288, 289, 294):
        fragment = raw[index*4:index*4 + 4]
        result[f"word_{index}"] = {"byte_count":len(fragment), "raw_bytes":fragment.hex(),
                                   "raw_word":int.from_bytes(fragment, "little") if len(fragment) == 4 else None}
    return result


def expected_policy(raw, fields):
    result = {}
    kinds = {"direct binary32":"direct", "binary32 mean":"sample_mean",
             "binary32 maximum from zeroed accumulator":"sample_maximum"}
    for key, source in fields.items():
        stored = u32(raw, source["byte_offset"])
        finite = math.isfinite(value(stored))
        unit = source["unit"]
        result[key] = {**POLICY_FLAGS, "word":stored, "status":"ok" if finite else "nonfinite",
                       "value":value(stored) if finite else None, "unit":unit, "kind":kinds[source["storage"]],
                       "source":int(source["source"], 16), "scaled":False,
                       "unit_evidence":"" if unit == "unverified" else "granite-smu-98.84.0-static"}
    result["64"].update(firmware_channel=0, mean_word=50)
    result["271"].update(measurement=False, software_request_mirror=True, mean_word=19)
    return result


def b_cases(report):
    base = (FIX / "r7-x870e-b-policy-late-rise.bin").read_bytes()
    keys = report["fields"]
    patterns = (0, 0x80000000, 1, 0x00800000, 0x3f800001, 0xbf400000, 0x7f7fffff,
                0x7f800000, 0xff800000, 0x7fc00011, 0x7fa00021)
    for version, size in VERSIONS.items():
        raw = base[:1204] + bytes(size - 1204)
        ref_file = report["file_witnesses"]["files"][f"x870e-{version:x}-capped_half-late_rise.bin"]
        verify(sha(raw) == ref_file["sha256"], "PM file differs from original output")
        yield Case("B original PM files", str(version), "B", pm_input(raw, version),
                   {"status":"ok", "bytes":size, "policy":expected_policy(raw, keys), "common":common_words(raw)}, True)
        for i, pattern in itertools.product(map(int, keys), patterns):
            changed = bytearray(raw)
            struct.pack_into("<I", changed, i*4, pattern)
            yield Case("B individual wire words", f"{version:x}/{i}/{pattern:x}", "B", pm_input(changed, version),
                       {"status":"ok" if math.isfinite(value(pattern)) else "nonfinite",
                        "policy":expected_policy(changed, keys)})
        # Use an explicit distinct byte at each position of the partial-service words.
        tagged = bytearray(raw)
        for n, i in enumerate((288,289,294)):
            tagged[i*4:i*4+4] = bytes((0x21+n, 0x43+n, 0x65+n, 0x37+n))
        boundaries = {0, 1, 1203, 1204, size - 1, size + 1}
        for i in map(int, list(keys) + ["288","289","294"]):
            boundaries.update(range(4*i - 1, 4*i + 6))
        for n in sorted(boundaries):
            incomplete = (tagged + b"\x00")[:n]
            yield Case("B partial words", f"{version:x}/{n}", "B", pm_input(incomplete, version),
                       {"status":"length", "bytes":n, "policy":{}, "common":common_words(incomplete)})
        yield Case("B incompatible input", f"{version:x}/bclk", "B", pm_input(raw, version, bclk_mhz=100),
                   {"status":"unsupported", "bytes":size, "policy":{}})
        yield Case("B incompatible input", f"{version:x}/unknown-version", "B", pm_input(raw, version + 1),
                   {"status":"unsupported", "bytes":size, "policy":{}})


def rate_offset(width, ordinal, row, slot=None):
    # The pinned SMU layouts place 18 eight-slot rows before the target rows.
    index = (144 + row) * width + ordinal if slot is None else row * 8 * width + ordinal * 8 + slot
    return 1204 + 4 * index


def c_sample(mask, target, selected, scenario, latch_held):
    """Closed-form single-window expectations. Distinct counters cross the u32 rollover."""
    width = mask.bit_count()
    ordinal = 0 if width == 1 else target
    version = 0x620105 if width == 1 else 0x620205
    raw = bytearray(VERSIONS[version])
    initial, capture_rows, after_rows, exported = [], [], [], []
    gates = {"status27", "status28", "empty", "gated-overflow"}
    carries = {"remembered-carry", "overflow", "gated-overflow"}
    for slot in range(8):
        case = scenario if slot == selected else "fresh"
        before10, before12 = W - slot, W - slot - 7
        add10, add12 = 7 + slot, 19 + 2 * slot
        now10, now12 = (before10 + add10) & W, (before12 + add12) & W
        prior4, prior12 = bits(1.125 + slot), bits(4.25 + slot)
        overflow = case in ("overflow", "gated-overflow")
        pending = W - 7 if overflow else 0
        flag = {"status27":1 << 27, "status28":1 << 28, "gated-overflow":3 << 27,
                "adjacent-bit":1 << 26}.get(case, 0)
        initial.append({"timer":W-7, "pending_ticks":pending, "elapsed_carry":case == "remembered-carry",
                        "word10":before10, "word12":before12, "row4_bits":prior4, "row12_bits":prior12})
        response = [0] * 30
        if case != "empty":
            response[29], response[10], response[12] = 1, now10, now12
        capture_rows.append({"timer":8, "completion_status":flag, "response":response})
        if case in gates:
            act, row4, row12 = "gated_zero", 0, 0
        elif case in carries:
            act, row4, row12 = "retained_elapsed_carry", prior4, prior12
        else:
            act = "updated"
            row4 = bits(f32(add10 * 6.25) * f32(0.001))
            row12 = bits(add12 * 6.25)
        held = act != "updated"
        after_rows.append({"local_slot":slot, "action":act, "status_gated":bool(flag & (3 << 27)),
                           "empty_response":case == "empty", "timer":8, "interval_ticks":16,
                           "pending_ticks":((pending + 16) & W) if held else 0, "rate_ticks":0 if held else 16,
                           "elapsed_carry":case == "gated-overflow", "accepted_word10":before10 if held else now10,
                           "accepted_word12":before12 if held else now12, "row4_bits":row4, "row12_bits":row12})
        exported.append((row4,row12))

    prior_target = {"timer":W-7, "counter":W-5, "row6_bits":bits(3.5)}
    latch = {"timer":(W-7 if latch_held else 8), "counter":10}
    tgt_bits = prior_target["row6_bits"] if latch_held else bits(f32(16 * f32(0.1)) / 16)
    target_after = {"action":"retained_zero_elapsed" if latch_held else "updated", "timer":latch["timer"],
                    "interval_ticks":0 if latch_held else 16, "accepted_counter":W-5 if latch_held else 10,
                    "row6_bits":tgt_bits}
    rates = {**RATE_FLAGS, "width":width, "target":target, "compact_ordinal":ordinal, "sample_count":1,
             "samples":[{"cores":after_rows, "target":target_after}]}
    cases = [(row, slot, exported[slot][index]) for index, row in enumerate((4,12)) for slot in range(8)]
    cases.append((6, None, tgt_bits))
    # The captured data is an independent observation. Change one slot to a
    # finite mismatch or a NaN even when the response state predicts valid output.
    mismatch = (selected * 2 + int(latch_held)) % len(cases)
    for i, (row, slot, simulated) in enumerate(cases):
        at = rate_offset(width, ordinal, row, slot)
        actual = simulated if i != mismatch else (0x7fc00031 if latch_held else bits(41.625))
        struct.pack_into("<I", raw, at, actual)
        cell = {"byte_offset":at, "simulated_word":simulated, "captured_word":actual,
                "matches_table":actual == simulated}
        if not math.isfinite(value(actual)):
            cell["captured_value"] = None
        if slot is None:
            rates["target_row6"] = cell
        else:
            rates.setdefault(f"core_row{row}", []).append(cell)
    units = {str(rate_offset(width, other, row, slot)):"unverified" for other in range(width)
             for row in (4,12) for slot in range(8)}
    units.update({str(rate_offset(width, other, 6)):"unverified" for other in range(width)})
    inp = {"presence_mask":mask, "target":target, "initial_cores":initial, "initial_target":prior_target,
           "samples":[{"cores":capture_rows, "target":latch}]}
    cap = pm_input(raw, version, granite_counter_rates_input=inp)
    return cap, {"status":"nonfinite" if latch_held else "ok", "bytes":len(raw), "rates":rates, "units":units}


def export_projection(out):
    # Parse product export separately from the probe's small per-case projection.
    def index(fields):
        return {str(int(f["offset"], 16)//4):f for f in fields}
    policies = [field for field in out["fields"] if field.get("group") == "granite_policy_publication"]
    return {**out, "policy":index(policies)}


def c_cases(report, policy):
    base = fixture("c-counter-rates-gated")
    for n, witness in enumerate(report["original_cases"]["gated_witnesses"]):
        cap = deepcopy(base)
        for gate, sample in zip(witness["gates"], cap["granite_counter_rates_input"]["samples"]):
            core = sample["cores"][witness["local_slot"]]
            core["completion_status"] = {"status27":1 << 27, "status28":1 << 28}.get(gate, 0)
            if gate == "empty":
                core["response"] = [0] * 30
        # For changed gates the separately supplied PM file still contains the
        # original status27 fixture. Compare simulated rows to the archived outputs.
        partial = {**RATE_FLAGS, "target":witness["target"], "width":witness["width"],
                   "compact_ordinal":witness["compact_ordinal"], "sample_count":len(witness["gates"]),
                   "target_row6":{"simulated_word":int(witness["exported_target6"], 16)}}
        for i, row in enumerate((4,12)):
            wants = {str(witness["local_slot"]):{"simulated_word":int(witness["exported_core4_and_12"][i],16),
                              "byte_offset":int(witness["core4_and_12_file_offsets"][i],16)}}
            partial[f"core_row{row}"] = wants
        samples = {}
        for i, (ticks, state) in enumerate(zip(witness["ticks_used_by_core_rate"], witness["core4_and_12_before_collect"])):
            samples[str(i)] = {"cores":{str(witness["local_slot"]):{"rate_ticks":ticks,
                  "row4_bits":int(state[0],16), "row12_bits":int(state[1],16)}}}
        partial["samples"] = samples
        yield Case("C original gated windows", str(n), "C", cap, {"status":"ok", "rates":partial}, True)

    scenarios = ("fresh", "adjacent-bit", "status27", "status28", "empty",
                 "remembered-carry", "overflow", "gated-overflow")
    for (mask, target), slot, state, held in itertools.product(((1,0),(2,1),(3,0),(3,1)),
                                                             range(8), scenarios, (False,True)):
        cap, expected = c_sample(mask, target, slot, state, held)
        yield Case("C wrap gate carry and target", f"{mask}/{target}/{slot}/{state}/{int(held)}", "C", cap, expected)

    key = "granite_counter_rates_input"
    for mask, target in ((0,0),(0,1),(1,1),(2,0),(3,1),(4,0),(2,2)):
        cap = deepcopy(base)
        cap[key].update(presence_mask=mask, target=target)
        yield Case("C missing target or layout", f"{mask}/{target}", "C", cap,
                   {"status":"invalid", "rates":None, "units":{}, "bytes":0})
    for n in range(32):
        if n == 30:
            continue
        cap = deepcopy(base)
        cap[key]["samples"][-1]["cores"][-1]["response"] = [1] * n
        yield Case("C last response width", str(n), "C", cap, {"status":"invalid", "rates":None, "units":{}, "bytes":0})
    for k in ("samples","initial_cores","initial_target","presence_mask","target"):
        cap = deepcopy(base)
        del cap[key][k]
        yield Case("C missing input", k, "C", cap, {"status":"invalid", "rates":None, "bytes":0})
    for k in ("same_boot_verified","mp5_commit_verified","physical_core_binding_verified","physical_unit_verified"):
        cap = deepcopy(base)
        cap[key][k] = True
        yield Case("C denied identity in producer input", k, "C", cap, {"status":"invalid", "rates":None, "bytes":0})
    one = fixture("c-counter-rates-retained")
    clean = {k:v for k,v in one.items() if k != key}
    forged_rates = {k:True for k in RATE_FLAGS}
    for has_input, cap in ((False, clean), (True, one)):
        forged = {**cap, "fields":[{"name":"forged","unit":"Hz","physical_rail_verified":True}],
                  "granite_counter_rates_comparison":forged_rates, "same_boot_verified":True,
                  "mp5_commit_verified":True, "firmware_arrays_targets_verified":True}
        # amdPmJson returns the normal product serialization. Supplying cached
        # conclusions or claimed units never licenses a physical binding.
        expected = {"error":0, "firmware_arrays_units_verified":False, "firmware_arrays_targets_verified":False,
                    "firmware_arrays_labels_verified":False, "policy":{}}
        for n, src in policy["fields"].items():
            expected["policy"][n] = {**POLICY_FLAGS, "unit":src["unit"], "physical_unit_verified":False,
              "capture_firmware_verified":False, "freshness_verified":False, "setting_readback_verified":False}
        expected["has_producer"] = has_input
        if has_input:
            expected["granite_counter_rates_comparison"] = {**RATE_FLAGS, "samples":{"0":{
                "cores":{"0":{"action":"retained_elapsed_carry","pending_ticks":8,"elapsed_carry":False}},
                "target":{"action":"retained_zero_elapsed"}}}}
        yield Case("BC serialized provenance", str(has_input), "E", forged, expected)
    for n in (0, 1, 1203, 1204, 1824, 1825, 1826, 1827):
        raw = bytes.fromhex(base["raw_hex"])[:n]
        cap = pm_input(raw, 0x620105, granite_counter_rates_input=base[key])
        yield Case("C partial PM input", str(n), "C", cap, {"status":"length","rates":None,"units":{},"bytes":n})


def d_cases(report):
    # The names below identify the independently generated fixed source records,
    # including two one-byte-different foreign GUIDs and the non-GUID CPU record.
    source = (FIX / "r7-x870e-d-mixed-target1-first.hoblist").read_bytes()
    records = {}
    pos = 56
    for name in ("FC","CPU","FA","C1","A0","C0","A1"):
        width = struct.unpack_from("<H", source, pos + 2)[0]
        records[name] = source[pos:pos+width]
        pos += width
    verify(pos == len(source) - 8, "Unexpected source HOB record count")
    for key in ("C0","C1","A0","A1"):
        verify(sha(records[key]) == report["synthetic_records"][key]["sha256"], f"{key} source record")
    # A product-only case retains a recorded address behind disabled support.
    disabled = bytearray(records["A1"])
    disabled[24] = 0
    records["AD"] = bytes(disabled)
    core_ref = report["observed_core_projections"]
    desc_ref = dict(report["observed_apob_projections"])
    desc_ref["AD"] = {**desc_ref["A1"], "supported":0, "native_loaded_address":None}
    prefix_names = ("FC","CPU","FA")
    original = {w["name"]:w for w in report["cases"]}

    def expand(order):
        block = b"".join(records[key] for key in order)
        phit = bytearray(source[:56])
        end = 56 + len(block)
        base = struct.unpack_from("<Q", phit, 24)[0]
        struct.pack_into("<QQ", phit, 40, base + end + 8, base + end)
        return bytes(phit) + block + source[-8:]

    def first(order, choices):
        at = 56
        comparisons = []
        for key in order:
            if key != "CPU":
                comparisons.append(at)
                if key in choices:
                    return key, at, comparisons
            at += len(records[key])
        return None, None, comparisons

    def complete(order, group, witness=None):
        case = expand(order)
        c, off, cmps = first(order, core_ref)
        a, aoff, acmps = first(order, desc_ref)
        if witness:
            verify(sha(case) == witness["hoblist_sha256"], "HOB input digest " + witness["name"])
            verify((off, cmps, aoff, acmps) == (witness["first_core_offset"], witness["core_guid_comparisons"],
                   witness["first_apob_offset"], witness["apob_guid_comparisons"]), "HOB ordinary first-match oracle")
        core = {"found":c is not None, "record_offset":off, "guid_comparisons":cmps, "presence_mask":None,
                "target_local_states":None}
        if c:
            core.update(presence_mask=core_ref[c]["present_mask"],target_local_states=core_ref[c]["target_local_states"])
        desc = {"found":a is not None, "record_offset":aoff, "guid_comparisons":acmps, "support_byte":None,
                "declared_bytes":None, "recorded_address":None, "loaded_address":None}
        if a:
            data = desc_ref[a]
            desc.update(support_byte=data["supported"], declared_bytes=data["file_declared_bytes"],
                        recorded_address=data["file_recorded_address"], loaded_address=data["native_loaded_address"])
        expects = {**HOB_FLAGS, "captured_bytes":len(case), "end_offset":len(case)-8,
                   "core_status":core, "apob_descriptor":desc}
        return Case(group, "-".join(order) or "empty-list", "D", case, {"status":"ok", "lookups":expects,
                    "core_selected":c is not None, "descriptor_bytes":len(records[a]) if a else 0,
                    "core_guid_count":len(cmps), "descriptor_guid_count":len(acmps)}, bool(witness))

    for order in itertools.permutations(("C0","C1","A0","A1")):
        yield complete(prefix_names + order, "D original full orders", original["-".join(order)])
    for length in range(4):
        for order in itertools.product(("C0","C1","A0","A1","AD"), repeat=length):
            yield complete(prefix_names + order, "D duplicate missing and disabled records")
    # Fully closed prefixes are ordinary complete lists. The same bytes without
    # the final END, even after a first match, must clear both search results.
    path = ("FC","CPU","FA","C1","A0","C0","A1")
    for n in range(len(path) + 1):
        yield complete(path[:n], "D complete record prefixes")
    small = expand(("C1",))
    boundaries = set(range(len(small)))
    for n in sorted(boundaries):
        yield denied_hob(small[:n], "D all byte prefixes of one-core list", str(n))
    pos = 0
    cuts = set()
    while pos < len(source):
        width = struct.unpack_from("<H", source, pos + 2)[0]
        cuts.update(pos + delta for delta in (0,1,3,7,8,width//2,width-1) if pos + delta < len(source))
        pos += width
    for n in sorted(cuts):
        yield denied_hob(source[:n], "D mixed file truncation", str(n))
    yield denied_hob(source + b"\x00", "D closed file bounds", "trailing byte")
    yield denied_hob(bytes((1 << 20) + 1), "D closed file bounds", "one over cap", "too_large")


def denied_hob(data, group, name, status="invalid"):
    return Case(group,name,"D",data,{"status":status,"captured":len(data),"lookups":None,
                "core_selected":False,"descriptor_bytes":0,"core_guid_count":0,"descriptor_guid_count":0})


def expect(actual, expected, path):
    """Count explicit leaf comparisons; indexed subsets leave unrelated PM data unconstrained."""
    if isinstance(expected, dict):
        if isinstance(actual, list):
            actual = {str(n):item for n, item in enumerate(actual)}
        verify(isinstance(actual, dict), f"{path} expected an object")
        if not expected:
            verify(not actual, f"{path} unexpected retained fields {list(actual)[:6]}")
            return 1
        total = 0
        for key, wanted in expected.items():
            verify(key in actual, f"{path}.{key} missing")
            total += expect(actual[key], wanted, path + "." + key)
        return total
    if isinstance(expected, list):
        verify(isinstance(actual,list) and len(actual) == len(expected), f"{path} array length")
        return 1 + sum(expect(got, want, f"{path}[{i}]") for i,(got,want) in enumerate(zip(actual,expected)))
    verify(actual == expected and (type(actual) is bool) == (type(expected) is bool),
           f"{path} expected {expected!r}, got {actual!r}")
    return 1


def unique_keys(pairs):
    obj = {}
    for key, item in pairs:
        verify(key not in obj, f"Product JSON repeats {key}")
        obj[key] = item
    return obj


def file_provenance(obj, board=False):
    """Scan every emitted same-boot/commit claim, including normal exported PM JSON."""
    if isinstance(obj, list):
        return sum(file_provenance(item, board) for item in obj)
    if not isinstance(obj, dict):
        return 0
    count = 0
    for key, item in obj.items():
        if key in PROVENANCE:
            verify(item == "false" if board else item is False, f"{key} incorrectly published as {item!r}")
            count += 1
        else:
            count += file_provenance(item, board)
    return count


def run(args):
    reports = {key:json.loads((DOC / f"r7-x870e-{key}-rea.json").read_bytes()) for key in "abcd"}
    tables, parameter, app_anchors = source_inputs(args, reports)
    generators = (a_cases(tables, parameter, reports["a"]), b_cases(reports["b"]),
                  c_cases(reports["c"], reports["b"]), d_cases(reports["d"]))
    groups, statuses = {}, Counter()
    reference_cases = provenance_observations = 0
    evidence = hashlib.sha256()
    cases = itertools.chain.from_iterable(generators)
    while batch := list(itertools.islice(cases, 32)):
        lines = [case.wire() for case in batch]
        process = subprocess.run([args.probe], input=b"".join(lines), stdout=subprocess.PIPE, check=True)
        outputs = process.stdout.splitlines()
        verify(len(batch) == len(outputs), f"Unexpected probe line count near {batch[0].name}")
        for case, line, output in zip(batch, lines, outputs):
            actual = json.loads(output, object_pairs_hook=unique_keys)
            provenance_observations += file_provenance(actual, case.mode in ("A", "X"))
            if case.mode == "E":
                actual = export_projection(actual)
                actual["has_producer"] = "granite_counter_rates_comparison" in actual
            name = case.group + "/" + case.name
            checks = expect(actual, case.expected, name)
            if case.mode == "B":
                verify(set(actual["policy"]) == set(case.expected["policy"]), name + " unexpected policy words")
                checks += 1
            if case.mode == "E":
                verify(set(actual["policy"]) == set(case.expected["policy"]), name + " serialized policy words")
                checks += 1
            stat = groups.setdefault(case.group, Counter())
            stat["model_cases"] += 1
            stat["assertions"] += checks
            reference_cases += int(case.reference)
            statuses[actual.get("status","ok")] += 1
            # Hash the ordered inputs and independent checked observations, not volatile process paths.
            evidence.update(name.encode() + b"\0" + line + compact(case.expected).encode() + b"\n")
    total = sum(row["model_cases"] for row in groups.values())
    assertions = sum(row["assertions"] for row in groups.values())
    return {
        "schema":"octool.r7.x870e.state.v1", "platform":"ASUS ProArt X870E-CREATOR WIFI",
        "bios":"2503", "firmware":"98.84.0", "baseline":reports["a"]["compared_baseline"],
        "counts":{"compiled_decoder_cases":total, "model_assertions":assertions,
                  "model_cases_compared_with_archived_original_observations":reference_cases,
                  "same_boot_or_commit_output_fields_scanned":provenance_observations,
                  "new_original_instruction_runs":0, "static_application_instruction_windows":4,
                  "static_firmware_data_windows":2, "hardware_runs":0},
        "model_results":dict(sorted(statuses.items())), "groups":dict(sorted(groups.items())),
        "ordered_inputs_and_checked_expectations_sha256":evidence.hexdigest(),
        "application_context":app_anchors,
        "fixed_firmware":{"capsule_sha256":reports["a"]["capsule_sha256"],
                  "smu_sha256":reports["a"]["sources"]["smu"]["sha256"],
                  "mp5_sha256":reports["a"]["sources"]["mp5"]["sha256"],
                  "smu_selector_data":"0xd210..0xd250 inclusive, five table rows and fallback bytes",
                  "mp5_image_parameter":"0x7cac, observed image word " + word(parameter)},
        "original_reports":{key:{"file":f"docs/validation/r7-x870e-{key}-rea.json",
                                 "sha256":sha((DOC / f"r7-x870e-{key}-rea.json").read_bytes().replace(b"\r\n",b"\n"))}
                            for key in reports},
        "methods":{
            "A":"Compiled board capture and edit API. Unpack independently with Python byte slicing, tag every tail position, traverse each 16-bit selector in the table interval with two high halfwords, then vary selection, pending polls and full/rejected replies. Compare archived selector and alternate-boot observations separately.",
            "B":"Compiled PM capture parser. Check two ordinary recorded buffers, eleven binary32 encodings one word at a time across all fifteen policy words and both layouts. Inspect contiguous byte prefixes independently of producer metadata. The fixed reference supports A for word 64 and V for word 271. Other thirteen units remain unverified.",
            "C":"Compiled PM capture parser. Independently calculate one-window rollover, gated, carry and held-latch results for each target layout and local slot. Compare four archived two-window observations, all seventeen output word positions, isolated wire mismatches, truncated final responses and denied identity claims. Inspect normal PM export with and without producer evidence.",
            "D":"Compiled offline complete-list parser. Reconstruct each archived four-record permutation with a hash check and use independent first-match searches for both GUIDs. Cross all ordered zero-to-three-record combinations including repeats and disabled support. Reclose valid prefixes and separately deny incomplete byte prefixes, including every prefix of a complete one-core list."
        },
        "surface":"C++ board capture/edit, parseAmdPmCapture/amdPmJson and inspectGraniteHobLookups from the registered R7 octool_core. The same field comparisons also passed an independently linked baseline with the proposed board/PM registrations. GUI/CLI-process acceptance is tracked separately.",
        "limits":["The two application LEA pairs establish monitor and panel context. Direct original application ownership of the firmware model remains unresolved.",
                  "Available source observations come from fixed BIOS 2503 and SMU/MP5 images. External reply production, installed DXE provider, live target and rail identity, physical event units and timer frequency remain unresolved.",
                  "Synthetic wraps, missing inputs, incomplete records, denied edits and provenance claims were supplied only to the owned offline parsers. A bounded run does not establish behavior outside its stated domains."],
        **PROVENANCE, "hardware_accessed":False
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--firmware-dir", type=Path, default=ROOT/"build/firmware-input")
    parser.add_argument("--linux-zip", type=Path, default=ROOT/"dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent/"octool-windows/Tool.exe")
    output = parser.add_mutually_exclusive_group(required=True)
    output.add_argument("--output", type=Path)
    output.add_argument("--check", type=Path)
    args = parser.parse_args()
    args.probe = args.probe.resolve(strict=True)
    report = run(args)
    if args.check:
        verify(json.loads(args.check.read_bytes()) == report, "Fresh owned-model results differ from receipt")
    else:
        args.output.write_bytes((json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode())
    print(compact(report["counts"]))


if __name__ == "__main__":
    main()
