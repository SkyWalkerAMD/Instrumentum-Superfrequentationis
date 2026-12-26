#!/usr/bin/env python3
"""Replay the fixed Granite selector, status-3 reply and MP5 parameter paths offline."""
import argparse
import hashlib
import json
import runpy
import struct
from collections import deque
from pathlib import Path
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
R6 = runpy.run_path(str(HERE / "replay-r6-x870e-b.py"))
EXTRACT = runpy.run_path(str(HERE / "firmware-granite-input.py"))
ORIGINAL = runpy.run_path(str(HERE / "check-r4-evidence.py"))
STATE, CONTROL, KEY = 0xd1c0, 0xd1e0, 0x7cac
PM294 = 0x15b40 + 4 * 294
MIRRORS = (0xd11c, 0x9e84, 0x9ec4)
CALLBACK, SLOT = 0x37db8, 0x2a
BASELINE = "ef0846966ca380b03d87546c1da618b506dde429"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def word(data, at):
    return struct.unpack_from("<I", data, at)[0]


def records_digest(rows):
    return digest(json.dumps(rows, separators=(",", ":"), sort_keys=True).encode())


class Machine(R6["Machine"]):
    """Execute the fixed image on private RAM, including two MP5 funnel-shift pairs."""

    def __init__(self, body, code):
        super().__init__(body, code)
        self.fallback_reads = []

    def get(self, address, size=4):
        if self.trace and self.trace[-1] in (0x38221, 0x37ef9) and size == 1:
            assert 0xd24c <= address <= 0xd250
            self.fallback_reads.append(address)
        return super().get(address, size)

    def run(self, pc, stop=None, *, hooks=None):
        if hooks is None:
            hooks = {}
        # The four additional instructions are in a software-controlled loop.
        # The original Xtensa hardware loop occurs only after this block.
        for _ in range(1000):
            try:
                return super().run(pc, stop, hooks=hooks)
            except ValueError as exc:
                pc = self.trace[-1]
                if not str(exc).startswith("Unmodeled instruction at") or pc not in (
                        0x26b8d, 0x26ba8, 0x26bad, 0x26bb0):
                    raise
                ins = self.code[pc]
                raw = bytes.fromhex(ins["bytes"])
                assert self.body[pc:pc + len(raw)] == raw
                op, operands = ins["text"].split()
                if pc in (0x26b8d, 0x26bad):
                    assert op == "ssai"
                    self.shift = int(operands, 0)
                else:
                    assert op == "src"
                    dest, hi, lo = operands.split(",")
                    self.r[dest] = ((self.r[hi] << 32 | self.r[lo]) >> self.shift) & 0xffffffff
                pc += len(raw)
        raise AssertionError("Unexpected shift count in the fixed MP5 unpacker")


def call(parent, pc, hooks=None, stop=None):
    """Rotate the six CALL8 argument registers and execute the callee's original frame."""
    callee = Machine(parent.body, parent.code)
    entry = parent.code[pc]["text"]
    assert entry.startswith("entry a1,")
    callee.r["a1"] = parent.r["a1"] - int(entry.partition(",")[2], 0)
    for i in range(6):
        callee.r[f"a{i + 2}"] = parent.r[f"a{i + 10}"]
    callee.ram, callee.streams, callee.reads = parent.ram, parent.streams, parent.reads
    callee.f, callee.b, callee.trace = parent.f, parent.b, parent.trace
    callee.fallback_reads = parent.fallback_reads
    callee.run(pc, stop, hooks=hooks)
    for i in range(6):
        parent.r[f"a{i + 10}"] = callee.r[f"a{i + 2}"]


def quiet(_):
    pass


def new(images):
    vm = Machine(*images)
    vm.r["a1"] = 0x55000
    return vm


def selector(vm, raw, expected):
    old = vm.get(CONTROL + 0x2b, 1)
    vm.r["a2"] = 0
    answers = []
    # Execute the actual route-0 input reader. Only its captured input word is supplied.
    input_cell = vm.get(0x6abc)
    vm.streams[input_cell] = deque([raw])
    begin = len(vm.trace)
    vm.run(0x38148, hooks={0x15dc: lambda w: call(w, 0x15dc),
                           0x14ec: lambda w: answers.append(w.r["a11"])})
    visited = vm.trace[begin:].count(0x38168)
    selected = vm.get(CONTROL + 0x2b, 1)
    valid = vm.get(CONTROL + 0x2e, 1)
    assert vm.get(CONTROL + 0x2c, 2) == raw & 0xffff
    assert valid == int(expected is not None)
    assert (answers, selected, visited) == (([1], expected, expected + 1) if valid else ([255], old, 5))
    assert not vm.streams[input_cell]
    return dict(transport_word=hex(raw), rows_tested=visited, response=answers[0],
                stored_id=hex(raw & 0xffff), previous_selector=old, selector=selected, valid=valid)


def selector_cases(images, tally):
    body, _ = images
    rows = [tuple(word(body, CONTROL + off + 4*i) for off in (0x44, 0x30, 0x58))
            for i in range(5)]
    assert rows == [(0x73c0, 0x73df, 0), (0x73e0, 0x73ff, 0), (0x7440, 0x745f, 0x73bf),
                    (0x7460, 0x747f, 0x73df), (0x7480, 0x749f, 0x73f0)]
    assert body[0xd24c:0xd251] == bytes([2] * 5)
    # Fixed interface examples: interval endpoints/interiors, known alias collisions and
    # three ordinary unsupported IDs. Each new query follows the preceding one in RAM.
    queries = sorted({value for low, high, _ in rows for value in (low, (low+high)//2, high)}
                     | {0, 0x73bf, 0x73f0, 0x7400, 0x74a0})
    queries += [0xaa557480, 0x7400, 0x73df, 0x73f0, 0x73bf]
    vm = new(images)
    evidence = []
    for v in queries:
        key = v & 0xffff
        # legacy_quirk x870e_smu_selector_first_match_shadows_alias
        expected = next((i for i, (lo, hi, alias) in enumerate(rows)
                         if lo <= key <= hi or (key != 0 and key == alias)), None)
        evidence.append(selector(vm, v, expected))
    tally.extend(vm.trace)
    return dict(cases=len(evidence), table=[dict(low=hex(lo), high=hex(hi), alias=hex(alias), fallback_byte=2)
                                            for lo, hi, alias in rows], observations=evidence)


def read_reply_field(vm, name, expected_low, value):
    """Replay a completed four-byte read for the three fixed fields on private RAM."""
    assert expected_low == {"status": 0x589c8, "first": 0x589c4, "second": 0x589dc}[name]
    assert (vm.r["a10"], vm.r["a11"]) == (0, expected_low)

    def four_bytes(child):
        assert (child.r["a10"], child.r["a11"], child.r["a12"]) == (0, expected_low, 4)
        base = word(child.body, 0x12380)
        lane = 0x304 if expected_low & 7 else 0x300
        before = len(child.reads)
        child.streams[base + 0x208] = deque([0x40000000])
        child.streams[base + lane] = deque([value])
        call(child, 0x2e4b8, {0x3bb64: quiet, 0x3bc38: quiet})
        assert child.r["a10"] == value
        assert child.reads[before:] == [(base + 0x208, 0x40000000), (base + lane, value)]

    call(vm, 0x2e7a8, {0x2e4b8: four_bytes})


def run_cycle(images, selector_id, path, active_targets, reselect=False):
    vm = new(images)
    key = (0x73df, 0x73f0, 0x73bf, 0x7460, 0x749f)[selector_id]
    selector(vm, key, selector_id)
    # The route's two base halves are already available in this captured scenario.
    # Only three fixed read fields and one normal outgoing command are accepted here.
    vm.put(CONTROL + 0x28, 3, 1)
    callbacks = {x: quiet for x in (0x3bb64, 0x3bc38, 0x1c9a8, 0x1c96c, 0x3803c)}
    answers = []
    callbacks[0x14ec] = lambda w: answers.append(w.r["a11"])
    callbacks[0x37f2c] = lambda w: call(w, 0x37f2c, {0x1dd8c: lambda v: call(v, 0x1dd8c)})
    vm.run(0x381a4, hooks=callbacks)
    slot = 0x132a4 + 4*SLOT
    assert vm.get(slot) == CALLBACK and answers == [1]
    assert vm.get(STATE, 1) == 2 and vm.get(STATE+2, 1) == 5
    assert [vm.getf(at) for at in MIRRORS] == [2.0]*3
    assert vm.fallback_reads == [0xd24c + selector_id]
    source = {name: vm.get(CONTROL + off) for name, off in (("first", 16), ("second", 24), ("status", 32))}
    assert source == {"first": 0x589c4, "second": 0x589dc, "status": 0x589c8}
    vm.put(0x8164 + 0x2c, active_targets, 2)
    for i, factor in enumerate((0.75, 0.5, 0.875)):
        vm.putf(STATE + 0x10 + 4*i, factor)
    vm.putf(0xd0d8 + 8, 20.75)
    vm.putf(0xd0d8 + 0x18, 12.25)
    vm.putf(0xa1c0 + 0x1d8, 15.75)
    vm.putf(PM294, 27)
    first, second = (0x002a1234, 0) if path.endswith("zero") else (0x212a1234, 1 << 20)
    external = deque([("status", 1)])
    if path.startswith("busy"):
        external.append(("status", 0))
    external.append(("status", 2 if path == "rejected" else 1))
    if path != "rejected":
        external.extend((("first", first), ("second", second)))
    reads, states, writes = [], [], []

    def read(w):
        name, value = external.popleft()
        read_reply_field(w, name, source[name], value)
        reads.append([name, hex(value)])

    def post(w):
        # Leave all external request effects at the fixed callback boundary.
        writes.append(w.r["a12"])

    def send(w):
        assert (w.r["a10"], w.r["a12"]) == (2, 0x10000)
        call(w, 0x37f98, {0x2e7a8: read, 0x2e7b8: post})

    def fetch(w):
        outputs = tuple(w.r[x] for x in ("a10", "a11", "a12"))
        before = len(reads)
        call(w, 0x37ff4, {0x2e7a8: read})
        if w.r["a10"] == 1:
            assert [name for name, _ in reads[before:]] == ["status", "first", "second"]
            assert tuple(w.get(at) for at in outputs) == (first, second, 1)
        else:
            assert len(reads) == before+1 and reads[-1][0] == "status"

    def tick():
        # Replay one real scheduler iteration at the registered slot. Other callbacks
        # and the scheduler's unrelated countdown/timing side effects are outside it.
        vm.r.update(a2=SLOT, a3=slot, a6=0x8b34)
        vm.put(0x8b34, 0x51000)
        vm.run(0x1dd12, 0x1dd1c, hooks={CALLBACK: lambda w: call(w, CALLBACK,
               {0x3bb64: quiet, 0x3bc38: quiet, 0x37f98: send, 0x37ff4: fetch})})
        assert vm.get(0x51000, 1) == SLOT
        states.append([vm.get(STATE, 1), vm.get(STATE+2, 1), vm.get(CONTROL+0x2a, 1)])

    for _ in range(5):
        tick()
    assert states == [[2, n, 0] for n in (4, 3, 2, 1, 0)] and not reads
    tick()
    packed = int.from_bytes(bytes([50, 20 if active_targets == 1 else 50, 12, 16]), "little")
    assert writes == [0, packed, 0x10000, 2] and states[-1] == [3, 5, 1]
    last_selector = selector_id
    if reselect:
        # legacy_quirk x870e_smu_pending_reply_uses_current_selector
        last_selector = (selector_id + 2) % 5
        selector(vm, (0x73df, 0x73f0, 0x73bf, 0x7460, 0x749f)[last_selector], last_selector)
        # A second enable is acknowledged without changing a pending request.
        vm.run(0x381a4, hooks=callbacks)
        selector(vm, 0x7400, None)
        vm.run(0x381a4, hooks=callbacks)
        assert answers == [1,1,255]
        assert vm.get(slot) == CALLBACK and vm.get(STATE,1) == 3 and vm.get(CONTROL+0x2a,1) == 1
    if path.startswith("busy"):
        tick()
        assert states[-1] == [3, 5, 1] and vm.getf(PM294) == 27
    tick()
    assert not external and states[-1] == [2, 5, 0]
    expected_errors = int(path.startswith("busy") or path == "rejected")
    assert vm.get(STATE+0xe, 2) == expected_errors
    if path == "rejected":
        assert vm.getf(PM294) == 27 and vm.getf(STATE+4) == vm.getf(STATE+8) == 0
        assert [vm.getf(at) for at in MIRRORS] == [2.0]*3
    else:
        assert vm.getf(STATE+4) == 0x1234/(128 if second else 256)
        fraction = R6["SEMANTICS"]["f32"](0.01)
        assert vm.getf(STATE+8) == R6["SEMANTICS"]["f32"](((first >> 16) & 255)*fraction)
        scaled = R6["SEMANTICS"]["f32"]((first >> 24)*R6["SEMANTICS"]["f32"](0.1))
        assert vm.getf(PM294) == scaled
        assert [vm.getf(at) for at in MIRRORS] == [scaled if first >> 24 else 2.0]*3
    expected_reads = [0xd24c + selector_id]
    if path.endswith("zero"):
        expected_reads.append(0xd24c + last_selector)
    assert vm.fallback_reads == expected_reads
    return vm.trace, dict(selector_at_enable=selector_id, selector_at_reply=last_selector, query=hex(key),
        reselected_while_pending=reselect, fallback_read_addresses=[hex(a) for a in vm.fallback_reads],
        activation_replies=answers, path=path, active_count_input=active_targets,
        outgoing_word=hex(packed), ordered_captured_reads=reads, state_countdown_pending=states,
        incomplete_reply_counter=expected_errors, pm294_bits=hex(vm.get(PM294)),
        mirror_bits=[hex(vm.get(a)) for a in MIRRORS], local_divided_value_bits=hex(vm.get(STATE+4)),
        local_middle_byte_scaled_bits=hex(vm.get(STATE+8)))


def gate_cases(images, tally):
    rows = []
    for enabled, pending in ((0,0), (0,1), (1,0)):
        vm = new(images)
        out = (0x52000,0x52004,0x52008)
        vm.r.update(a2=out[0], a3=out[1], a4=out[2])
        for i, at in enumerate(out):
            vm.put(at, 100+i)
        vm.put(CONTROL+0x29, enabled, 1)
        vm.put(CONTROL+0x2a, pending, 1)
        vm.run(0x37ff4)
        assert vm.r["a2"] == 2 and vm.get(CONTROL+0x2a, 1) == pending
        assert all(vm.get(at) == 100+i for i, at in enumerate(out))
        tally.extend(vm.trace)
        rows.append(dict(enabled=enabled, pending_before=pending, pending_after=pending,
                         return_code=2, external_reads=0, outputs_untouched=True))
    return rows


def boot_packet(images, mode, tally):
    """Use the existing complete original 112-byte per-target packet builder."""
    observed = []

    class CapturedMode(Machine):
        def run(self, pc, stop=None, *, hooks=None):
            # The R6 builder supplies the surrounding platform state. The mode byte
            # is a separate explicit SMU-side capture, consumed by 0x1d95e.
            self.put(0x82fd, mode, 1)
            observed.append(self)
            return super().run(pc, stop, hooks=hooks)

    body, code = images
    assert body[0x82fd] == 0
    packet, = R6["TOPOLOGY"]["startup_packets"](body, code, 1, 1, (1,0), CapturedMode)
    assert len(observed) == 1 and len(packet) == 0x70 and packet[0x65] == mode
    assert observed[0].trace.count(0x1d9db) == 28
    tally.extend(observed[0].trace)
    return packet


def seed_boot_packet(vm, packet):
    for i, byte in enumerate(packet):
        vm.put(0x19d20 + i, byte, 1)
    vm.r.update(a2=word(vm.body, 0xbb8), a3=word(vm.body, 0xb94), a10=0)


def cold_unpack(images, packet, variant, tally):
    vm = new(images)
    seed_boot_packet(vm, packet)
    initial = word(vm.body, KEY)
    assert initial == 0x4e39e83a and vm.get(0x19d20+0x65, 1) == 0
    offsets = []
    samples = []

    def read(w):
        index, offset = w.r["a10"], w.r["a11"]
        assert index == 0 and offset == 0x10c + 4*len(offsets)
        val = (0x01020304 * (len(offsets)+1)) & 0xffffffff if variant else 0
        offsets.append(offset)
        samples.append(val)
        address = word(w.body, 0x18e44) + w.get(0x7820+0x30) + offset
        w.streams[address] = deque([val])
        call(w, 0x25540, {0x26820: lambda v: call(v, 0x26820)})
        assert w.reads[-1] == (address, val) and w.r["a10"] == val

    def unpack(w):
        call(w, 0x26b44, {0x26820: lambda v: call(v, 0x26820), 0x25540: read})

    def initializers(w):
        call(w, 0x26d0c, {0x26820: lambda v: call(v, 0x26820), 0x26bd8: quiet,
                           0x26c7c: quiet, 0x26b44: unpack}, stop=0x26d37)

    def cold(w):
        call(w, 0x267a8, {0x26d0c: initializers}, stop=0x267b0)

    vm.run(0x1059, 0x106a, hooks={0x267a8: cold})
    assert offsets == list(range(0x10c, 0x308, 4))
    out = samples[:7]
    for i in range(7, len(samples), 3):
        packed = struct.pack("<3I", *samples[i:i+3])
        out.extend(int.from_bytes(packed[j:j+3], "little") for j in (0, 3, 6, 9))
    assert len(out) == 167
    assert all(vm.get(0x7820+0x38+4*i) == value for i, value in enumerate(out))
    expected_last = max([6] + [i for i, v in enumerate(out) if i >= 7 and v])
    assert vm.get(0x7820+0x2d4) == expected_last
    assert vm.get(KEY) == initial and not any(KEY <= a < KEY+4 for a in vm.ram)
    # Feed the actual image seed into both original downstream coefficient copies.
    vm.run(0x2d838, 0x2d8c1, hooks={0x2d818: lambda w: call(w, 0x2d818)})
    a, b = vm.get(0x1302c), vm.get(0x13160)
    expected = R6["bits"](struct.unpack("<f", struct.pack("<I", initial))[0] *
                          struct.unpack_from("<f", vm.body, 0x19644)[0])
    assert a == b == expected and vm.trace.count(0x2d82c) == 2
    tally.extend(vm.trace)
    return dict(smu_packet_mode=packet[0x65], packet_sha256=digest(packet),
                captured_source_pattern="position-coded" if variant else "all-zero",
                captured_word_reads=len(offsets), source_first=hex(offsets[0]), source_last=hex(offsets[-1]),
                unpacked_words=len(out), unpacked_first="0x7858", unpacked_last=hex(0x7858+4*(len(out)-1)),
                count_cell="0x7af4", count_or_last=expected_last, key_touched=False,
                image_parameter_bits=hex(initial), two_derived_copy_bits=[hex(a),hex(b)])


def alternate_boot(images, packet, tally):
    vm = new(images)
    seed_boot_packet(vm, packet)
    assert packet[0x65] == 1
    address = word(vm.body, 0x18de8) + 0x23c
    vm.streams[address] = deque([0])
    vm.run(0x1059, 0x106d, hooks={0x3050c: lambda w: call(w, 0x3050c)})
    assert vm.reads == [(address, 0)] and 0x26b44 not in vm.trace and 0x30554 in vm.trace
    tally.extend(vm.trace)
    return dict(smu_packet_mode=1, packet_sha256=digest(packet), mp5_branch="0x1061 -> 0x3050c",
                captured_presence_low16=0, observed_return="0x30554", cold_unpacker_entered=False)


def span(body, start, end):
    raw = body[start:end]
    return dict(rva=hex(start), end_exclusive=hex(end), bytes=raw.hex(), sha256=digest(raw))


def application(args):
    with ZipFile(args.linux_zip) as archive:
        elf = ORIGINAL["Source"]("elf", archive.read("octool-linux/octool"))
    pe = ORIGINAL["Source"]("windows", args.windows.read_bytes())
    result = {}
    for source, at, label in ((elf, 0x259a08, 0x15d08e0), (pe, 0x719e8, 0xf99718)):
        raw = source.read(at, 7)
        assert raw[:3] in (b"\x48\x8d\x35", b"\x48\x8d\x15")
        assert at+7+struct.unpack_from("<i",raw,3)[0] == label
        assert source.read(label, 13) == b"C0 Residency\0"
        result[source.name] = dict(sha256=digest(source.data), rva=hex(at), bytes=raw.hex(),
                                   display_string_rva=hex(label), label="C0 Residency")
    return result


def report(args, vectors=None):
    capsule = (args.input_dir / EXTRACT["CAPSULE_NAME"]).read_bytes()
    images, sources, traces = {}, {}, {"smu": [], "mp5": []}
    for name in ("smu", "mp5"):
        body, source = EXTRACT["extract"](capsule, name)
        assert body == (args.input_dir / f"{name}-62-54-body.bin").read_bytes()
        listing = args.study_dir / name / "smu-study.json"
        code = R6["TOPOLOGY"]["instructions"](listing, body, source["body_sha256"])
        images[name] = body, code
        sources[name] = dict(sha256=digest(body), ghidra_listing_sha256=digest(listing.read_bytes()),
                             capsule_offsets=[hex(n) for n in source["capsule_offsets"]])
    smu, mp5 = images["smu"][0], images["mp5"][0]
    routes = []
    for name, base, number, entry in (("smu",0x6c0c,0x62,0x38148), ("smu",0x6c0c,0x66,0x381a4),
                                      ("mp5",0x13298,0x53,0x2d18c), ("mp5",0x13298,0x55,0x2d838)):
        offset = base+number*8
        assert word(images[name][0],offset) == entry
        routes.append(dict(source=name, table=hex(base), selector=hex(number), entry=hex(entry),
                           table_data=span(images[name][0],offset,offset+8)))
    selection = selector_cases(images["smu"], traces["smu"])
    cycles = []
    for i in range(5):
        for path in ("zero","positive","busy_zero","busy_positive","rejected"):
            for count in (1,2):
                trace, row = run_cycle(images["smu"], i, path, count)
                traces["smu"].extend(trace)
                cycles.append(row)
    reselections = []
    for i in range(5):
        trace, row = run_cycle(images["smu"], i, "busy_zero", 1, reselect=True)
        traces["smu"].extend(trace)
        reselections.append(row)
    gates = gate_cases(images["smu"], traces["smu"])
    cold = []
    for variant in (False, True):
        packet = boot_packet(images["smu"], 0, traces["smu"])
        cold.append(cold_unpack(images["mp5"], packet, variant, traces["mp5"]))
    packet = boot_packet(images["smu"], 1, traces["smu"])
    alternate = alternate_boot(images["mp5"], packet, traces["mp5"])
    if vectors is not None:
        vectors.update(schema="octool.r7.x870e.a.original-vectors.v1", selector=selection["observations"],
                       scheduled_cycles=cycles, pending_reselections=reselections, closed_gates=gates,
                       cold_unpack=cold, alternate_boot=alternate)
    windows = {"smu": ((0x38148,0x381a2),(0x37f2c,0x37f57),(0x1dd8c,0x1dd99),
                       (0x1dd12,0x1dd1c),(0x37e40,0x37ea4),(0x37ff4,0x3803a),
                       (0x2e7a8,0x2e7b8),(0x2e4b8,0x2e520),(0x37ef1,0x37f26),
                       (0x270bc,0x270c3),(0x28d5f,0x28d7f),(0x1d94f,0x1d967),(0x1d9c5,0x1d9e1),
                       (0xd210,0xd251)),
               "mp5": ((0x1059,0x106d),(0x267a8,0x267b0),(0x26d0c,0x26d37),
                       (0x26b44,0x26bd5),(0x25540,0x25558),(0x2d818,0x2d837),
                       (0x2d8b1,0x2d8c1),(0x3050c,0x3051f),(KEY,KEY+4))}
    for name in sources:
        sources[name]["windows"] = [span(images[name][0],a,b) for a,b in windows[name]]
        sources[name]["executed_distinct_instructions"] = len(set(traces[name]))
        sources[name]["executed_instruction_visits"] = len(traces[name])
        sources[name]["ordered_pc_sha256"] = digest(b"".join(struct.pack("<I",p) for p in traces[name]))
    counts = dict(selector_queries=selection["cases"], registered_scheduler_sequences=len(cycles),
                  reselect_while_pending_sequences=len(reselections), closed_reply_gates=len(gates),
                  cold_parameter_sequences=len(cold), alternate_boot_route_sequences=1)
    return dict(schema="octool.r7.x870e.a.original.v1", platform="x870e", track="R7 A",
        compared_baseline=BASELINE, board="ASUS ProArt X870E-CREATOR WIFI", bios="2503",
        firmware_version="98.84.0", hardware_accessed=False, same_boot_verified=False,
        mp5_commit_verified=False, cold_hardware_override_verified=False, physical_units_verified=False,
        capsule_sha256=digest(capsule), sources=sources, application=application(args),
        application_scope="Original Linux and Windows PM label references anchor the application context. "
            "The firmware word 294 assignment and its reply procedure are established in the pinned SMU body. "
            "An application label or a same-boot link for that word is unresolved.",
        routes=routes, selection=selection,
        selector_semantics="0x38148 compares the low 16 bits to five rows in order. Each matches an inclusive range "
            "or a nonzero alias. The first matching row becomes the selector. A miss clears valid and retains "
            "the previous selector. The five pinned fallback bytes at 0xd24c are all 2.",
        reply_semantics="Enable registers 0x37db8 in scheduler slot 0x2a. State 2 waits its countdown, builds "
            "a four-byte outgoing word and posts the request. State 3 separately reads a status word; 0 returns 3 "
            "and preserves pending. 1 reads the two captured response words and clears pending. A different nonzero "
            "status clears pending with result 2. Closed gates return 2 before reading. On success, the first "
            "response word's upper byte selects public word 294 or its zero literal; local mirrors can use fallback 2. "
            "The producer that packs the external response words is unresolved.",
        reply_fields=dict(enabled="byte[0xd209]", pending="byte[0xd20a]", selector="byte[0xd20b]",
            low16_request_id="u16[0xd20c]", selector_valid="byte[0xd20e]",
            status_read="base+0x589c8", first_response="base+0x589c4", second_response="base+0x589dc",
            first_low16="divide by 128 if second bit 20 is set, else 256, into local state +4",
            first_bits_23_16="multiply by the image binary32 0.01 into local state +8",
            first_high8="nonzero multiplies by the image binary32 0.1 for both public word and mirrors",
            zero_high8="public +0.0, three mirrors use byte[0xd24c+selector at response time]"),
        cold_semantics="SMU 0x1d95e/0x1d964 copies byte[0x82fd] to the 112-byte startup packet +0x65. "
            "The initial SMU image byte is zero. With that byte zero the MP5 branch 0x1067 reaches 0x267a8, 0x26d0c "
            "and the 0x26b44 unpacker. Its 127 supplied source words become 167 words at configuration +0x38..+0x2d0 "
            "and a last-index word at +0x2d4. These stores end before +0x48c. The original K word occurs in both "
            "packed capsule copies. The two 0x2d818 coefficient calls consume its current bits in the image-seeded "
            "replay. Other initialization and external writers are unresolved; R6 separately demonstrated save restore.",
        alternate_boot_observation=alternate, closed_gate_observations=gates,
        cycle_observations=dict(cases=len(cycles), results_sha256=records_digest(cycles),
            witnesses=[cycles[i] for i in (0,3,4,8,10,22,34,46)]), cold_observations=cold,
        reselection_observations=dict(cases=len(reselections), results_sha256=records_digest(reselections),
            observations=[{key: row[key] for key in ("selector_at_enable","selector_at_reply","fallback_read_addresses",
                          "activation_replies","pm294_bits","mirror_bits")} for row in reselections]),
        coefficient_consumers=dict(image_word="0x4e39e83a", snapshot_restore="SMU 0x3d940, R6",
            smu_sender_0x53="SMU 0x28d5f / 0x28d7c passes 0x53 and two words to 0x1d41c; "
                "the MP5 queue-1 entry is 0x2d18c, which loads 0x7cac at 0x2d1d6.",
            smu_sender_0x55="SMU 0x270bc / 0x270be passes 0x55 to 0x1d6fc; its MP5 queue-1 "
                "entry is 0x2d838. Two original calls pass record index zero to 0x2d818.",
            delivery="Sender callsites and handler table bindings are static. No scheduled exchange "
                "between the two physical firmware targets is claimed."),
        count_scope="One query, registered sequence, closed-gate call, MP5 cold-prefix-plus-consumer or alternate "
            "boot sequence is one original scenario. Nested calls and scheduler ticks are not separate scenarios. "
            "Source windows, instruction visits, image extraction and application references are separate.",
        replay_case_counts=dict(**counts, total=sum(counts.values())), original_instruction_replays=sum(counts.values()),
        evidence_limits=["Only the originally registered scheduler slot is dispatched. The other 52 callbacks and "
            "elapsed time are not simulated. Outgoing transport submission is observed at the fixed boundary.",
            "The original fixed read wrapper and bridge execute against private RAM. Transfer completion and the remote words "
            "are supplied independently; no external packing implementation or peripheral transaction is claimed.",
            "The complete normal MP5 unpacker is replayed. The earlier peripheral/setup helpers and other cold-start "
            "paths remain outside this replay. The inactive image table or its static bit pattern cannot certify runtime calibration."],
        legacy_quirk=["x870e_smu_selector_first_match_shadows_alias",
                      "x870e_smu_pending_reply_uses_current_selector"],
        original_quirk_witness="IDs 0x73df and 0x73f0 satisfy a range before later aliases for rows 3 and 4. "
            "The native five-row loop stores 0 and 1. The standalone row-2 alias 0x73bf selects 2. "
            "If selection changes while a request is pending, the new row supplies the actual fallback read "
            "when the reply arrives. A subsequent unsupported ID clears the selector-valid flag and the "
            "next enable returns 0xff. The previous callback and pending response still complete.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, default=ROOT / "build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--vectors", type=Path, help="also write the full original observations for differential checks")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    vectors = {} if args.vectors else None
    result = report(args, vectors)
    raw = (json.dumps(result, indent=2) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(raw)
    else:
        assert args.check.read_bytes() == raw, "X870E R7 A original replay differs"
    if args.vectors:
        args.vectors.write_bytes((json.dumps(vectors, indent=2) + "\n").encode("utf-8"))
    print(json.dumps(result["replay_case_counts"], sort_keys=True))


if __name__ == "__main__":
    main()
