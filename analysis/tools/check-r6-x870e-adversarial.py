#!/usr/bin/env python3
"""Replay mixed Granite context, Curve Shaper and PM observations and check the public decoders."""

import argparse
from collections import deque
import errno
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIXTURES = ROOT / "analysis/fixtures"
HOB_FILES = ("granite-hob-pm-target1.hob", "granite-hob-pm-dual.hob")
A = runpy.run_path(str(HERE / "replay-r6-x870e-a.py"))
B = runpy.run_path(str(HERE / "replay-r6-x870e-b.py"))
TOPOLOGY = A["TOPOLOGY"]
bits = A["bits"]
f32 = A["f32"]
MASK = 0xffffffff
FALSE_FLAGS = {"same_boot_verified": False, "mp5_commit_verified": False}
COLS = (0, 0x44, 0x88, 0xcc, 0x110)


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def packed(obj):
    return json.dumps(obj, separators=(",", ":"), sort_keys=True, allow_nan=False).encode()


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def model_input(n, variant):
    # The independent axis arrays are deliberately unsorted and contain both signed zeros.
    slots = []
    for slot in range(8):
        k = slot % 3
        raw = [bits(-2.5 + 0.25 * i + slot) for i in range(36)]
        for j, (axis, anchors, slopes) in enumerate(((0x19c, 0x1cc, 0x1fc), (0x1b4, 0x1e4, 0x210))):
            for i, val in enumerate(((2.5, -0.0, -1.0, 2.5, 4.0, 0.0),
                                     (-0.0, 2.0, 0.0, 3.5, -2.0, 4.0))[j]):
                raw[(axis - 0x194) // 4 + i] = bits(val if i % 2 else val + k if val else val)
            for i in range(5):
                raw[(anchors - 0x194) // 4 + i] = bits((3 + 5 * j) * (i + 1) + k / 2)
                raw[(slopes - 0x194) // 4 + i] = bits(((-1) ** (i + j)) * (i + k + 1) / 8)
        prior = [[bits(3000 + 256 * slot + 26 * col + i) for i in range(17)] for col in range(5)]
        slots.append(dict(record_words=raw, prior_columns=prior))
    selectors = ((0, 2), (3, 1), (1, 3), (3, 3))[variant]
    temperature = [(-16) & 255, 0, 16]
    freq = ([0, 20, 10, 30, 40], [20, 0, 20, 20, 40], [5, 15, 10, 25, 45],
            [0, 0, 20, 10, 40])[variant]
    cells = [bits((17 * i % 43 - 16) / 8) for i in range(15)]
    return dict(fuse_pairs=[[3 + i, 7 + i] if i < n else [0, 29]
                            for i in range(min(n + 1, 6))], temperature_codes=temperature,
                temperature_selectors=list(selectors), frequency_codes=freq,
                margin_codes=[(i * 79 + 451) & 1023 for i in range(15)],
                receiver_words=cells, slots=slots)


def original_model(images, n, variant):
    body, code = images
    m = model_input(n, variant)
    vm = A["ModelSlice"](body, code)
    vm.r["a1"] = 0x52000
    for addr in range(A["MODEL"], A["MATRIX"] + 60, 4):
        vm.put(addr, bits(-4096))
    vm.put(0x18b6c, A["u32"](body, 0x18b6c))
    vm.put(0x19ade, n, 1)
    for i, value in enumerate(m["receiver_words"]):
        vm.put(A["MATRIX"] + i * 4, value)
    for i, record in enumerate(m["slots"]):
        base = A["CORE"] + i * 0x520
        for k, value in enumerate(record["record_words"]):
            vm.put(base + 0x194 + k * 4, value)
        for offset, prior in zip(COLS, record["prior_columns"]):
            for k, value in enumerate(prior):
                vm.put(base + offset + 4 * k, value)
    fuses = {(0x267d + j * 8, 8): val for j, val in enumerate(m["temperature_codes"])}
    fuses.update({(0x2695, 2): m["temperature_selectors"][0],
                  (0x2697, 2): m["temperature_selectors"][1], (0x1fb7, 5): 25, (0x1fae, 9): 0})
    for t in range(5):
        fuses[(0x25c9 + 6 * t, 6)] = m["frequency_codes"][t]
        for j, start in enumerate((0x25e7, 0x2619, 0x264b)):
            fuses[(start + 10 * t, 10)] = m["margin_codes"][5 * j + t]
    recips = []

    def read_fuse(w):
        w.r["a10"] = fuses[(w.r["a10"], w.r["a11"])]

    def reciprocal(w):
        den = w.f["f0"]
        # Reciprocal silicon is supplied at its original call boundary. For zero
        # a specific finite response is an explicit observation, never a hardware claim.
        w.f["f0"] = f32(1.0 / den if den else 0.125)
        recips.append(bits(w.f["f0"]))

    def signed(w):
        w.r["a10"] = A["child"](w, 0x24a34).r["a2"]

    def coefficient(w):
        w.f["f0"] = A["child"](w, 0x24ae4).f["f0"]

    def first(w):
        A["child"](w, 0x29b14, hooks={0x2e554: read_fuse, 0x24a34: signed,
                                       0x24ae4: coefficient, 0x327b0: reciprocal}, stack_size=0x30)

    def mailbox(w):
        require(w.r["a10"] == 0x778, "unexpected MP5 mailbox")
        w.r["a10"] = 0x80

    vm.r["a2"] = 0x778
    vm.run(0x2a048, 0x2a058, hooks={0x11b4: mailbox, 0x29b14: first})
    require(len(recips) == 16 and recips[4:8] == recips[8:12] == recips[12:16],
            "original reciprocal calls differ across the three matrix rows")
    m["reciprocal_words"] = recips[:3] + recips[4:8]
    selected = [vm.get(0x19acc + 4 * i) for i in range(2)]
    require(selected == [vm.get(0x19ae0 + 4 * ix) for ix in m["temperature_selectors"]], "selector load")
    expected = dict(common_words=A["table_words"](vm, 0x19b5c, 15), slope_words=A["table_words"](vm, 0x19b98, 15),
                    temperature_words=A["table_words"](vm, 0x19b34, 3), frequency_words=A["table_words"](vm, 0x19b48, 5))
    for i, slot in enumerate(m["slots"]):
        require([A["table_words"](vm, A["CORE"] + i * 0x520 + c, 17) for c in COLS] == slot["prior_columns"],
                "stage one wrote stage two outputs")

    def evaluate(w):
        w.f["f0"] = A["child"](w, 0x297a0).f["f0"]

    def second(w):
        A["child"](w, 0x29f9c, stack_size=0x50, hooks={0x29f2c: lambda child: A["child"](child, 0x29f2c),
                                                        0x297a0: evaluate})

    vm.run(0x2a058, None, hooks={0x29f9c: second, 0x2e834: lambda _: None})
    count = vm.get(0x19adf, 1)
    require(count == 5 + n * 2, "unexpected point count")
    slots = [[A["table_words"](vm, A["CORE"] + i * 0x520 + c, 17) for c in COLS] for i in range(8)]
    for i, slot in enumerate(m["slots"]):
        for col in range(5):
            require(slots[i][col][count:] == slot["prior_columns"][col][count:], "tail overwritten")
    expected.update(point_count=count, slot_columns_sha256=digest(packed(slots)),
                    first_coordinates=slots[0][0][:count], selected_temperature_words=selected,
                    first_slot_first_values=[column[0] for column in slots[0]],
                    last_slot_last_values=[column[count - 1] for column in slots[-1]])
    return m, expected


def model_rows(images):
    result = []
    for n, variant in ((0, 0), (0, 1), (1, 1), (1, 3), (2, 0), (2, 1), (2, 2),
                       (3, 3), (4, 0), (4, 2), (5, 3), (6, 1), (6, 2)):
        model, answer = original_model(images, n, variant)
        result.append(dict(n=n, variant=variant, reciprocal_words=model["reciprocal_words"], output=answer))
    return result


def context_rows(smu, mp5):
    body, code = mp5
    template = body[A["DESCRIPTORS"]:A["DESCRIPTORS"] + 0x60]
    spans = A["cache_list"](body, code, 0x77)
    rows = []
    for mask, restore, zeros, seed in ((0, 0, [], 3), (0, 3, [], 9), (1, 2, [0x25, 0x29], 2),
                                       (2, 1, [0x1b, 0x27], 8), (0, 2, [0x27, 0x28], 4),
                                       (3, 3, [0x27, 0x1b, 0x29], 2), (3, 3, [0x26, 0x2a], 8),
                                       (2, 3, [0x28, 0x12], 11), (0, 1, [0x2a, 0x26], 23),
                                       (1, 3, [0x27, 0x2a], 6), (2, 0, [0x17, 0x12], 7)):
        order = [0x12] + [0x13 + 12 * t + k for t in range(2) if restore & (1 << t) for k in range(12)]
        # A later zero can never be reached from the earlier infinite self-branch.
        first = next((tag for tag in order if tag in zeros), None)
        case = A["context_case"](*smu, template, spans, mask, restore, first, seed)
        def ints(key):
            return [int(v, 16) for v in case[key]]
        inputs = dict(save_mask=mask, restore_mask=restore, zero_slots=zeros,
                      before_save=ints("words_before_save"), previous_save=ints("words_in_previous_save"),
                      before_restore=ints("words_before_restore"))
        target = ints("target_words")
        expected = dict(target_words=target, restored_targets=case["restored_targets"], stopped_slot=first,
                        broadcasts=case["broadcasts"], factor_words_if_reinitialized=[
                            int(A["consume"](*mp5, word), 16) for word in target])
        rows.append(dict(input=inputs, output=expected))
    return rows


def service_input(i):
    first = {"op": "service", "gate": 0, "status": (0x127700 if i % 2 else 0), "second_latch": 0 if i % 3 else 0x80}
    second = {"op": "service", "gate": 0, "status": (5, 1, 0, 0x112,
               None, 0x122300)[i % 6]}
    events = [first, {"op": "arm"}, {"op": "arm"}, second, {"op": "service", "gate": 0, "status": 0}]
    return dict(word_288=dict(before=(MASK - 1 + i) & MASK, latch=(i * 17) & 255, events=events),
                word_289=dict(before=(0x7ffffffe + 0x10000000 * i) & MASK, caller_flag=(0, i+1, 0x80)[i % 3],
                              ready=([0x1000, 0x7fffffff, 0xf0100000, 0], [], [0x7000000],
                                     [0x80000001])[i % 4],
                              busy=([0x1000, 0x3000, 0xcfff, 0x2000], [], [0x3fff], [0x6000])[i % 4]),
                word_294=dict(before_bits=(0x80000000, 0x7f800001)[i % 2],
                              before_mirror_bits=[bits(41+i), bits(-7-i), bits(1/16)],
                              state=(3, 3, 3, 2)[i % 4], status=(1, 1, 3)[i % 3],
                              reply_word=((0, 137, 255, 0)[i % 4] << 24) | (0x4a9200+i),
                              fallback_index=(15+29*i) & 255, fallback_byte=(53+37*i) & 255))


def original_services(images, index):
    inp = service_input(index)
    s288, s289, s294 = (inp["word_" + str(n)] for n in (288, 289, 294))
    machine = B["Machine"](*images)
    machine.put(B["COUNT288"], s288["before"])
    machine.put(B["COUNT289"], s289["before"])
    machine.put(B["TARGET294"], s294["before_bits"])
    for address, val in zip(B["MIRRORS"], s294["before_mirror_bits"]):
        machine.put(address, val)
    machine.put(B["LATCH"], s288["latch"], 1)
    machine.put(B["CALLER_FLAG"], s289["caller_flag"], 1)
    states = []
    stop288 = None
    for event in s288["events"]:
        if event["op"] == "arm":
            machine.run(0x3d0f2, 0x3d0fa)
        elif event["status"] is None:
            machine.put(B["ENABLE_GATE"], 0, 1)
            machine.streams[B["EVENT_STATUS"]] = deque()
            try:
                calls = (0x2e72c, 0x3bb64, 0x2326c, 0x3bc38, 0x300a0, 0x30118, 0x30ab8)
                machine.run(0x3117c, None, hooks={pc: B["no_effect"] for pc in calls})
            except B["EndOfCapture"] as exc:
                require(exc.args[0] == B["EVENT_STATUS"], "wrong missing status register")
                stop288 = "pending_status"
                break
            raise ValueError("missing event status returned")
        else:
            diagnostic = B["service_288"](machine, event["gate"], event["status"], event.get("second_latch"))
            if diagnostic:
                stop288 = "diagnostic_branch"
                break
        states.append([machine.get(B["LATCH"], 1), machine.get(B["COUNT288"])])

    # Three entry points observe shared synthetic RAM independently. The input
    # contains no evidence of their real scheduling order or of a common boot.
    clock = B["Machine"](*images)
    clock.ram = machine.ram
    clock.r.update(a3=0x82e4, a2=0x41000)
    clock.streams = {B["READY"]: deque(s289["ready"]), B["BUSY"]: deque(s289["busy"])}
    ack = []

    def worker(w):
        calls = (0x2e72c, 0x2b70, 0x2be4, 0x1dcf4, 0x2f1c, 0x3ce98, 0x3cbf0,
                 0x3cc20, 0x3d3f8, 0x3e308, 0x3eee0, 0x3ec18, 0x3ead4, 0x1d62c,
                 0x22fd0, 0x23504, 0x3cbd4, 0x1c000)
        hooks = {pc: B["no_effect"] for pc in calls}
        hooks[0x2bbec] = lambda c: c.r.update(a10=1)
        B["timed_ready"](w, hooks)

    missing = None
    try:
        clock.run(0x1f35b, None, hooks={0x14ec: lambda w: ack.append((w.r["a10"], w.r["a11"])), 0x3cd78: worker})
    except B["EndOfCapture"] as exc:
        missing = hex(exc.args[1])
    require(ack == [(0x41000, 1)], "original caller acknowledgement")
    tag = B["Machine"](*images)
    tag.ram = machine.ram
    tag.r["a1"] = 0x51000
    tag.put(B["STATE"], s294["state"], 1)
    tag.put(B["STATE"] + 2, 1, 1)
    tag.put(0xd20b, s294["fallback_index"], 1)
    tag.put(0xd24c + s294["fallback_index"], s294["fallback_byte"], 1)

    def reply(w):
        w.put(w.r["a10"], s294["reply_word"])
        w.put(w.r["a11"], index % 2 << 20)
        w.r["a10"] = s294["status"]

    tag.run(0x37db8, None, hooks={0x3bb64: B["no_effect"], 0x3bc38: B["no_effect"], 0x37ff4: reply})
    copied = list(B["publish"](tag))
    updated = 0x37f05 in tag.trace or 0x37f17 in tag.trace
    fallback = 0x37f05 in tag.trace
    expected = dict(word_288=dict(completed_event_states=states, stop=stop288,
                                  remaining_latch=tag.get(B["LATCH"], 1), counter_at_boundary=copied[0]),
                    word_289=dict(ack_seen=True, remaining_caller_flag=clock.get(B["CALLER_FLAG"], 1),
                                  consumed_register_replies=len(clock.reads), pending_read_rva=missing,
                                  counter_at_boundary=copied[1]),
                    word_294=dict(updated=updated, pm_bits=copied[2],
                                  mirror_bits=[tag.get(p) for p in B["MIRRORS"]],
                                  fallback_address=0xd24c + s294["fallback_index"] if fallback else None,
                                  legacy_quirk=B["QUIRK"] if fallback else None))
    return dict(index=index, published=copied, expected=expected)


def source_image(input_dir, study_dir, kind):
    source = (input_dir / (kind + "-62-54-body.bin")).read_bytes()
    path = study_dir / kind / "smu-study.json"
    listing = TOPOLOGY["instructions"](path, source, TOPOLOGY[kind.upper() + "_SHA"])
    return (source, listing), digest(path.read_bytes())


def windows(images, addresses):
    body, code = images
    result = []
    for pc in addresses:
        octets = bytes.fromhex(code[pc]["bytes"])
        require(octets == body[pc:pc + len(octets)], "firmware instruction " + hex(pc))
        result.append(dict(rva=hex(pc), bytes=octets.hex(), text=code[pc]["text"]))
    return result


def originals(input_dir, study_dir):
    mp5, ml = source_image(input_dir, study_dir, "mp5")
    smu, sl = source_image(input_dir, study_dir, "smu")
    cap = input_dir / "ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP"
    require(digest(cap.read_bytes()) == A["CAP_SHA"], "BIOS 2503 capsule")
    contexts = context_rows(smu, mp5)
    models = model_rows(mp5)
    services = [original_services(smu, i) for i in range(12)]
    runner = "python3 analysis/tools/check-r6-x870e-adversarial.py"
    archive = "docs/validation/r6-x870e-adversarial.json"
    return dict(schema="octool.r6.x870e.adversarial.v1", platform="ASUS ProArt X870E-CREATOR WIFI",
                bios="2503", firmware="98.84.0", hardware_accessed=False,
                same_boot_verified=False, mp5_commit_verified=False,
                reproduce=dict(originals=runner + " --check " + archive + " --cli <octool-cli> --scratch <scratch-dir>",
                    offline_cli=runner + " --from-archive " + archive + " --cli <octool-cli> --scratch <scratch-dir>",
                    shared_core=runner + " --check " + archive + " --probe <linked-probe> --scratch <scratch-dir>",
                    probe="Build analysis/tools/r6-x870e-adversarial-probe.cpp with the gui/core include directory and link octool_core.",
                    original_inputs="The --input-dir default is build/firmware-input. The --study-dir default is build/firmware-evidence with smu/smu-study.json and mp5/smu-study.json."),
                sources=dict(bios_2503_file=cap.name, bios_2503_sha256=A["CAP_SHA"],
                    hob_sha256={name: digest((FIXTURES / name).read_bytes()) for name in HOB_FILES},
                    smu=dict(file="smu-62-54-body.bin", sha256=digest(smu[0]), listing_sha256=sl,
                        entry_points=dict(context_save="0x3d878", context_restore="0x3d940", counter_288="0x3117c",
                                          counter_289_worker="0x3cd78", word_294_publisher="0x37db8"),
                        windows=windows(smu, (0x3d878, 0x3d940, 0x353c6, 0x3117c, 0x3122f, 0x31289, 0x1f35f, 0x3cd78, 0x3cdba,
                                              0x3ce14, 0x37db8, 0x37e05, 0x37f05, 0x37f17, 0x2d144))),
                    mp5=dict(file="mp5-62-54-body.bin", sha256=digest(mp5[0]), listing_sha256=ml,
                        entry_points=dict(receiver="0x2a048", fuse_rebuild="0x29b14", slot_rebuild="0x29f9c",
                                          coordinate_sort="0x29f2c", interpolator="0x297a0"),
                        windows=windows(mp5, (0x2a048, 0x29b14, 0x29b4e, 0x29b67, 0x29b74,
                                              0x29b77, 0x29b7a, 0x29c77, 0x29f9c, 0x29f2c, 0x29f7e,
                                              0x29fd8, 0x297a0, 0x297d8, 0x2d8b1)))),
                counts=dict(original_scenarios=len(contexts)+len(models)+len(services),
                            context_sequences=len(contexts), receiver_rebuild_sequences=len(models),
                            mixed_common_service_sequences=len(services)),
                context_cases=contexts, model_cases=models, service_cases=services,
                legacy_quirk=["x870e_smu_restore_zero_offset_spins",
                              "x870e_mp5_short_fuse_prefix_uses_preceding_anchor",
                              "x870e_mp5_temperature_selector_three_reads_reciprocal", B["QUIRK"]],
                scope=[
                    "Separate source and target words are synthetic. Later zero directory entries are unreachable after the first executed infinite self-branch.",
                    "The MP5 receiver, model arithmetic, all eight column sets, sorting, base lookup and interpolators execute original bytes. Fuse data, finite reciprocal replies and local RAM are supplied. Duplicate, signed-zero and out-of-order frequency coordinates are explicit inputs.",
                    "With simulated unsigned 2-bit selector 3, 0x29b77 loads 0x19aec adjacent to the three temperature words. For -16,0,16 this word is binary32 0.0625. The occurrence of selector 3 on real silicon is unknown.",
                    "The three independent SMU entry points retain distinct RAM locations. Real scheduling, physical meaning and common-boot/commit provenance are unobserved."],
                r7="Trace the fuse map behind 0x2695/0x2697, the runtime source of the coefficient word and the producer of 0x37ff4 replies.")


def pm_capture(data, version, model=None, services=None):
    record = dict(format="octool-amd-pm", schema=1, version=f"0x{version:08x}",
                  captured_bytes=len(data), bclk_mhz=None, raw_hex=data.hex())
    if model is not None:
        record["granite_context_model_input"] = model
    if services is not None:
        record["granite_common_services_input"] = services
    return record


def raw_table(words, size, length, generation):
    data = bytearray(size)
    for j, (index, value) in enumerate(zip((288, 289, 294), words)):
        # An independently captured file may disagree at just one byte.
        flip = (0x100 << (8 * (generation % 3))) if (j + generation) % 3 == 0 else 0
        struct.pack_into("<I", data, 4 * index, value ^ flip)
    return bytes(data[:length])


def word_fields(result, data):
    for name, value in FALSE_FLAGS.items():
        require(result[name] is value, "raw PM provenance " + name)
    for index in (288, 289, 294):
        row = result["word_" + str(index)]
        part = data[4 * index:4 * index + 4]
        require(row["byte_offset"] == 4 * index and row["raw_bytes"] == part.hex()
                and row["byte_count"] == len(part), "PM prefix " + str(index))
        require(row["raw_word"] == (int.from_bytes(part, "little") if len(part) == 4 else None),
                "unconfirmed PM word " + str(index))


def check_table_status(error, size, data):
    if len(data) != size:
        require(error != 0 and error != -errno.EDOM, "short PM table length status")
        return
    # The common counters preserve every unsigned pattern. Word 294 is a
    # binary32 stored field and may independently make a full-file decode partial.
    bits294 = struct.unpack_from("<I", data, 4 * 294)[0]
    expected = -errno.EDOM if (bits294 & 0x7f800000) == 0x7f800000 else 0
    require(error == expected, f"PM table word 294 {bits294:#x}, error {error}")


def flags(obj):
    for name in FALSE_FLAGS:
        require(obj[name] is False, "unsupported provenance " + name)


def check_model(got, row):
    expected = row["output"]
    for key in ("common_words", "slope_words", "temperature_words", "frequency_words",
                "point_count", "selected_temperature_words"):
        require(got[key] == expected[key], "MP5 " + key + " for variant " + str(row["variant"]))
    require(digest(packed(got["slot_columns"])) == expected["slot_columns_sha256"],
            f"MP5 full binary32 matrix at prefix {row['n']}, variant {row['variant']}")
    names = []
    if row["n"] < 2:
        names.append("x870e_mp5_short_fuse_prefix_uses_preceding_anchor")
    if row["variant"]:
        names.append("x870e_mp5_temperature_selector_three_reads_reciprocal")
    require(sorted(got["legacy_quirk"]) == sorted(names), "MP5 quirk conditions")


def check_context(got, row):
    for k, value in row["output"].items():
        require(got[k] == value, "SMU context " + k)


def check_services(result, row, raw):
    services = result["granite_common_services_comparison"]
    flags(services)
    word_fields(result["common_service_words"], raw)
    for name, expected in row["expected"].items():
        got = services[name]
        for key, value in expected.items():
            require(got[key] == value, f"service {row['index']} {name} {key}: {got[key]!r} vs {value!r}")
        index = int(name.rsplit("_", 1)[1])
        part = raw[index * 4:index * 4 + 4]
        matched = None if len(part) < 4 else int.from_bytes(part, "little") == row["published"][(288, 289, 294).index(index)]
        require(got["matches_table"] is matched, "independent PM file and source " + name)


def public_checks(report, workdir, cli=None, probe=None):
    counts = dict(context_files=0, model_files=0, mixed_service_files=0, combined_files=0,
                  hob_pairs=0, guarded_hob_pairs=0, rejected_pm_files=0)
    binary = str((cli or probe).resolve())
    snapshot = workdir / "pm.json"
    table = workdir / "common.pm"

    def invoke(command):
        run = subprocess.run([binary] + list(map(str, command)), capture_output=True)
        require(not run.stderr, "unexpected decoder stderr " + run.stderr.decode(errors="replace")[:150])
        parsed = json.loads(run.stdout)
        if cli:
            require((run.returncode == 0) == (parsed["error"] == 0), "CLI exit status")
        else:
            require(run.returncode == 0, "public probe failed")
        return parsed

    def pm(record, group):
        snapshot.write_bytes(packed(record))
        parsed = invoke(("amd-pm-decode", "--file", snapshot)) if cli else invoke(("pm", snapshot))
        counts[group] += 1
        return parsed["error"], (parsed["data"]["pm"] if cli else parsed["pm"])

    def pair(hob, data, version, label):
        table.write_bytes(data)
        if cli:
            result = invoke(("amd-core-status-decode", "--file", hob, "--pm-file", table,
                             "--pm-version", hex(version), "--pm-target-row", "8"))
            data_obj = result["data"]
            field = (data_obj.get("pm_target_row_comparison") or {}).get("common_service_words")
            if field is None:
                field = data_obj.get("pm_target_common_service_words")
            if data_obj.get("pm_target_row_comparison"):
                require(data_obj["pm_target_row_comparison"]["same_boot_verified"] is False, "paired HOB provenance")
            error = result["error"]
        else:
            result = invoke(("hob", hob, table, hex(version)))
            error, field = result["error"], result.get("common_service_words")
        counts[label] += 1
        return error, field

    full, version = bytes(0x724), 0x620105
    for row in report["context_cases"]:
        err, view = pm(pm_capture(full, version, {"context": row["input"]}), "context_files")
        require(err == 0, "public context capture")
        result = view["granite_context_model"]
        flags(result)
        check_context(result["context"], row)

    for row in report["model_cases"]:
        model = model_input(row["n"], row["variant"])
        model["reciprocal_words"] = row["reciprocal_words"]
        err, view = pm(pm_capture(full, version, {"model": model}), "model_files")
        require(err == 0, "public model capture")
        flags(view["granite_context_model"])
        check_model(view["granite_context_model"]["model"], row)

    for row in report["service_cases"]:
        i = row["index"]
        v, size = (version, 0x724) if i % 2 == 0 else (0x620205, 0x994)
        for generation, length in enumerate((size, 0x480 + (i % 9), 0x498 + i % 5)):
            raw = raw_table(row["published"], size, length, i + generation)
            err, view = pm(pm_capture(raw, v, services=service_input(i)), "mixed_service_files")
            check_table_status(err, size, raw)
            check_services(view, row, raw)

    for i in (0, 3, 6):
        service = report["service_cases"][i]
        context = report["context_cases"][i]
        row = report["model_cases"][i]
        model = model_input(row["n"], row["variant"])
        model["reciprocal_words"] = row["reciprocal_words"]
        raw = raw_table(service["published"], 0x724, 0x724, i)
        inputs = dict(context=context["input"], model=model)
        err, view = pm(pm_capture(raw, version, inputs, service_input(i)), "combined_files")
        check_table_status(err, 0x724, raw)
        check_services(view, service, raw)
        flags(view["granite_context_model"])
        check_context(view["granite_context_model"]["context"], context)
        check_model(view["granite_context_model"]["model"], row)

    for v, size, name in ((version, 0x724, "granite-hob-pm-target1.hob"),
                          (0x620205, 0x994, "granite-hob-pm-dual.hob")):
        hob = FIXTURES / name
        observed = report["service_cases"][3]["published"]
        for cut in (0x481, 0x484, 0x487, 0x497, 0x498, 0x499, 0x49a, 0x49b, 0x49c, size):
            raw = raw_table(observed, size, cut, 3)
            err, words = pair(hob, raw, v, "hob_pairs")
            require((err == 0) == (cut == size), "public HOB length boundary")
            word_fields(words, raw)
        wrong = 0x620205 if v == version else version
        err, words = pair(hob, raw, wrong, "guarded_hob_pairs")
        require(err != 0 and (words is None or not words["word_288"]["byte_count"]), "incorrect HOB/PM layout")
        bad = workdir / "truncated.hob"
        bad.write_bytes(hob.read_bytes()[:27])
        err, words = pair(bad, raw, v, "guarded_hob_pairs")
        require(err != 0 and (words is None or not words["word_294"]["byte_count"]), "truncated HOB")

    ctx = dict(report["context_cases"][0]["input"])
    wrong = model_input(0, 1)
    wrong["slots"] = wrong["slots"][:7]
    for data in (pm_capture(full, version, {"context": dict(ctx, zero_slots=[0x2b])}),
                 pm_capture(full, version, {"context": dict(ctx, restore_mask=4)}),
                 pm_capture(full, version, {"model": wrong}),
                 pm_capture(full, version, services={"word_288": {"before": 0, "latch": 256, "events": []}}),
                 dict(pm_capture(full, version), captured_bytes=len(full)-1)):
        err, _ = pm(data, "rejected_pm_files")
        require(err != 0, "malformed capture accepted")
    return dict(**counts, public_calls=sum(counts.values()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, default=ROOT / "build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    parser.add_argument("--scratch", type=Path, required=True)
    engine = parser.add_mutually_exclusive_group(required=True)
    engine.add_argument("--probe", type=Path, help="r6-x870e-adversarial-probe linked with the shared core")
    engine.add_argument("--cli", type=Path, help="octool-cli executable")
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--output", type=Path)
    action.add_argument("--check", type=Path)
    action.add_argument("--from-archive", type=Path, help="replay public inputs from prior original observations")
    args = parser.parse_args()
    if not __debug__:
        parser.error("Original firmware playback requires assertions")
    source = args.from_archive
    result = json.loads(source.read_bytes()) if source else originals(args.input_dir, args.study_dir)
    for name in HOB_FILES:
        require(digest((FIXTURES / name).read_bytes()) == result["sources"]["hob_sha256"][name], name)
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as folder:
        checked = public_checks(result, Path(folder), args.cli, args.probe)
    if source:
        require(result["public"] == checked, "different public case count")
    result["public"] = checked
    raw = (json.dumps(result, indent=2, allow_nan=False) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(raw)
    if args.check:
        require(raw == args.check.read_bytes(), "regenerated review differs from archive")
    print(f"{result['counts']['original_scenarios']} original scenarios, {checked['public_calls']} public calls")


if __name__ == "__main__":
    main()
