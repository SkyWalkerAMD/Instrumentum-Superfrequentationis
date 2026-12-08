#!/usr/bin/env python3
"""Replay Granite 98.84.0 producers and publication of common PM words 288, 289 and 294."""
import argparse
from collections import deque
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
TOPOLOGY = runpy.run_path(str(HERE / "firmware-granite-topology.py"))
SEMANTICS = runpy.run_path(str(HERE / "firmware-granite-semantics.py"))
RAW = runpy.run_path(str(HERE / "firmware-granite-common-config.py"))["RawCopySlice"]
CAP_SHA = "f34be92fa4577c976b299495d29f66e437839165cfecf2856d030487880b20a9"
QUIRK = "granite_smu_common_294_zero_reply_hides_fallback"
OUT, PTR, LATCH, ENABLE_GATE = 0x15b40, 0xb340, 0x82ff, 0xc175
COUNT288, COUNT289, CALLER_FLAG = 0xd774, 0xd770, 0x82fd
EVENT_STATUS, READY, BUSY = 0x03010af4, 0xf8a1071c, 0xf8b05334
STATE, TARGET294, MIRRORS = 0xd1c0, OUT + 4 * 294, (0xd11c, 0x9e84, 0x9ec4)
MASK = 0xffffffff


def word(data, address):
    return struct.unpack_from("<I", data, address)[0]


def bits(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def digest(data):
    return hashlib.sha256(data).hexdigest()


class EndOfCapture(Exception):
    """The simulated register stream ends immediately before this read."""


class ImageReads:
    def get(self, address, size=4):
        if size == 4 and address in self.streams:
            if not self.streams[address]:
                raise EndOfCapture(address, self.trace[-1])
            value = self.streams[address].popleft()
            self.reads.append((address, value))
            return value
        data = []
        for i in range(address, address + size):
            if i in self.ram:
                data.append(self.ram[i])
            elif 0 <= i < len(self.body):
                data.append(self.body[i])
            else:
                raise ValueError(f"Unmapped synthetic read {i:#x}")
        return int.from_bytes(data, "little")

    def __init__(self, body, code):
        super().__init__(body, code)
        self.streams = {}
        self.reads = []


class Machine(ImageReads, SEMANTICS["Slice"]):
    pass


class BitCopy(ImageReads, RAW):
    pass


def publish(machine):
    """Run the complete 301-entry pointer loop, preserving integer and NaN bit patterns."""
    vm = BitCopy(machine.body, machine.code)
    vm.ram = machine.ram
    vm.r.update(a12=OUT, a13=301)
    sentinel = 0xff812345
    vm.put(OUT + 301 * 4, sentinel)
    previous = vm.get(TARGET294)
    vm.run(0x2d13a, 0x2d14e)
    result = tuple(vm.get(OUT + 4 * i) for i in (288, 289, 294))
    assert result == (vm.get(COUNT288), vm.get(COUNT289), previous)
    assert vm.get(OUT + 301 * 4) == sentinel
    assert vm.trace.count(0x2d144) == 301
    return result


def no_effect(_):
    """External callback effects are supplied separately by the test case."""


def service_288(vm, gate, status, after_helper=None):
    vm.put(ENABLE_GATE, gate, 1)
    vm.put(0x8b34, 0x54000)
    vm.streams[EVENT_STATUS] = deque([status])
    observers = {x: no_effect for x in (0x2e72c, 0x3bb64, 0x2326c, 0x3bc38, 0x300a0, 0x30118)}

    def before_second_read(m):
        if after_helper is not None:
            m.put(LATCH, after_helper, 1)

    observers[0x30ab8] = before_second_read
    unknown_status = not gate and (status & 255) > 5
    vm.run(0x3117c, 0x31289 if unknown_status else None, hooks=observers)
    return unknown_status


def compact(rows, examples):
    count = len(rows)
    assert 0 <= min(examples) and max(examples) < count
    payload = json.dumps(rows, separators=(",", ":"), sort_keys=True).encode("ascii")
    return dict(cases=count, results_sha256=digest(payload), witnesses=[rows[i] for i in examples])


def counter288(images):
    rows = []
    for gate, status, old, latch in itertools.product(
            (0, 0x80), (0, 0x12345600, 1, 2, 3, 4, 5, 0xff),
            (0, 0x7f800001, MASK), (0, 1, 0xff)):
        overrides = (None, 0, 0x80) if not gate and status & 255 == 0 else (None,)
        for override in overrides:
            vm = Machine(*images)
            vm.put(COUNT288, old)
            vm.put(COUNT289, ~old & MASK)
            vm.put(LATCH, latch, 1)
            end = service_288(vm, gate, status, override)
            read_second = not gate and status & 255 == 0
            last = latch if override is None else override
            expected = (old + bool(read_second and last)) & MASK
            assert vm.get(COUNT288) == expected
            assert vm.get(LATCH, 1) == (0 if read_second else latch)
            assert (0x31240 in vm.trace) == bool(read_second and last)
            assert (0x3120d in vm.trace) == (0x3122f in vm.trace) == read_second
            assert vm.reads == ([] if gate else [(EVENT_STATUS, status)])
            w288, w289, _ = publish(vm)
            assert w289 == ~old & MASK
            rows.append(dict(gate=gate, status=status, before=old, latch=latch, injected_second_latch=override,
                             assert_branch_prefix=end, published=w288, remaining_latch=vm.get(LATCH, 1)))
    return compact(rows, [0, 1, 4, 18, 26, 34, len(rows) - 1])


def latch_sequences(images):
    rows = []
    for old, actions in itertools.product(
            (0, MASK - 1, MASK),
            ("ss00", "s10", "s0s0", "ds0", "0s5", "sds0")):
        vm = Machine(*images)
        vm.put(COUNT288, old)
        vm.put(LATCH, 0, 1)
        latch, counter, states = 0, old, []
        for op in actions:
            if op == "s":
                vm.run(0x3d0f2, 0x3d0fa)
                latch = 1
            else:
                service_288(vm, int(op == "d"), 0 if op == "d" else int(op))
                if op == "0" and latch:
                    counter = (counter + 1) & MASK
                    latch = 0
            assert vm.get(LATCH, 1) == latch and vm.get(COUNT288) == counter
            states.append([latch, counter])
        assert publish(vm)[0] == counter
        rows.append(dict(old=old, sequence=actions, latch_counter_after_each=states))
    return compact(rows, [0, 2, 6, 12, 16])


def timed_ready(vm, callbacks):
    # These are XTENSA BRI12 branches on the sign bit. The shared data-path
    # interpreter has unsigned branches. Decode/check the two actual BRI12
    # instructions locally and execute the intervening original load/delay.
    def branch(pc):
        raw = vm.body[pc:pc+3]
        assert raw.hex() == vm.code[pc]["bytes"]
        assert (raw[0], raw[1] & 15) == ((0x96, 13) if pc == 0x3cdbd else (0xd6, 14))
        imm = (raw[1] >> 4) | (raw[2] << 4)
        if imm & 0x800:
            imm -= 4096
        dest = pc + 4 + imm
        assert dest == (0x3cdcf if pc == 0x3cdbd else 0x3cdc0)
        vm.trace.append(pc)
        negative = bool(vm.r["a" + str(raw[1] & 15)] & 0x80000000)
        return negative if raw[0] == 0x96 else not negative

    vm.run(0x3cd78, 0x3cdbd, hooks=callbacks)
    if not branch(0x3cdbd):
        while True:
            vm.run(0x3cdc0, 0x3cdcc, hooks=callbacks)
            if not branch(0x3cdcc):
                break
    vm.run(0x3cdcf, None, hooks=callbacks)


def counter289(images):
    gates = [
        ([], []), ([0], []), ([0, 0x7fffffff], []),
        ([0x80000000], []), ([MASK], [0x1000]), ([MASK], [0x3000, 0x2000]),
        ([0x80000000], [0]), ([0, 0, MASK], [0x1000, 0x2000, 0x3000, 0]),
        ([0x80000001], [0xffffcfff]), ([0x12345678, MASK], [0x3000, 0xffffcfff]),
    ]
    rows = []
    for old, flag, (ready, busy) in itertools.product((0, 0x7f800001, MASK), (0, 1, 0x80), gates):
        vm = Machine(*images)
        vm.r.update(a3=0x82e4, a2=0x41000)
        vm.put(CALLER_FLAG, flag, 1)
        vm.put(COUNT288, ~old & MASK)
        vm.put(COUNT289, old)
        vm.streams = {READY: deque(ready), BUSY: deque(busy)}
        calls = []

        def ack(m):
            assert (m.r["a10"], m.r["a11"]) == (0x41000, 1)
            calls.append("ack")

        def worker(m):
            calls.append("worker")
            callbacks = {x: no_effect for x in (0x2e72c, 0x2b70, 0x2be4, 0x1dcf4, 0x2f1c, 0x3ce98,
                         0x3cbf0, 0x3cc20, 0x3d3f8, 0x3e308, 0x3eee0, 0x3ec18, 0x3ead4, 0x1d62c,
                         0x22fd0, 0x23504, 0x3cbd4, 0x1c000)}
            callbacks[0x2bbec] = lambda callee: callee.r.update(a10=1)
            timed_ready(m, callbacks)

        missing = None
        try:
            vm.run(0x1f35b, None, hooks={0x14ec: ack, 0x3cd78: worker})
        except EndOfCapture as end:
            missing = end.args
        got_ready = any(x & 0x80000000 for x in ready)
        idle = any(x & 0x3000 == 0 for x in busy)
        complete = bool(flag and got_ready and idle)
        assert calls == (["ack", "worker"] if flag else ["ack"])
        expected_wait = None if complete or not flag else BUSY if got_ready else READY
        assert (missing[0] if missing else None) == expected_wait
        assert (0x3ce7b in vm.trace) == complete
        assert vm.get(CALLER_FLAG, 1) == (0 if complete else flag)
        w288, w289, _ = publish(vm)
        assert w288 == ~old & MASK and w289 == (old + complete) & MASK
        rows.append(dict(before=old, caller_flag=flag, ready=ready, busy=busy, ack_seen=True,
                         pending_read_rva=hex(missing[1]) if missing else None, published=w289,
                         remaining_caller_flag=vm.get(CALLER_FLAG, 1), consumed_register_replies=len(vm.reads)))
    return compact(rows, [1, 10, 11, 14, 16, 17, 80, 89])


def record294(images):
    # legacy_quirk granite_smu_common_294_zero_reply_hides_fallback
    # A zero upper byte stores the image's zero literal only in the published
    # PM word. Three other consumers receive the selected fallback byte.
    cases = [(3, 1, tag, (tag * 37 + 13) & 255, (tag ^ 0xa5) & 255) for tag in range(256)]
    cases += [(3, 1, 0, index, (index * 61) & 255) for index in range(256)]
    cases += [(state, status, tag, 193, 241) for state, status, tag in
              itertools.product((0, 1, 2, 3, 4, 255), (0, 2, 3, 255), (0, 117))]
    rows = []
    for k, (state, status, tag, index, fallback) in enumerate(cases):
        vm = Machine(*images)
        vm.r["a1"] = 0x51000
        before = (0x7f800001, 0x80000000, 0x00000001, 0xbf800000)[k % 4]
        vm.put(TARGET294, before)
        old_mirrors = (0x40400000, 0x40800000, 0x40a00000)
        for a, v in zip(MIRRORS, old_mirrors):
            vm.put(a, v)
        vm.put(STATE, state, 1)
        vm.put(STATE + 2, 1, 1)
        vm.put(0xd20b, index, 1)
        vm.put(0xd24c + index, fallback, 1)
        assert vm.get(0x112cc) == 0

        def get_reply(m):
            m.put(m.r["a10"], tag << 24 | 0x778899)
            m.put(m.r["a11"], (k & 1) << 20)
            m.r["a10"] = status

        vm.run(0x37db8, None, hooks={0x3bb64: no_effect, 0x3bc38: no_effect, 0x37ff4: get_reply})
        accepted = state == 3 and status == 1
        scaled = bits(tag * SEMANTICS["f32"](0.1))
        mirror = scaled if tag else bits(fallback)
        expected = scaled if accepted else before
        actual = tuple(vm.get(a) for a in MIRRORS)
        assert actual == ((mirror,) * 3 if accepted else old_mirrors)
        assert publish(vm)[2] == expected
        assert (0x37f05 in vm.trace) == (accepted and tag == 0)
        assert (0x37f17 in vm.trace) == (accepted and tag != 0)
        rows.append(dict(state=state, status=status, payload_msb=tag, fallback_index=index,
                         fallback_byte=fallback, old_pm_bits=hex(before), published_bits=hex(expected),
                         mirror_bits=list(map(hex, actual))))
    return compact(rows, [0, 1, 117, 255, 256, 511, len(rows) - 1])


def reader(images):
    """Check the shared-prefix transfer arguments and version/size advertised to the reader."""
    rows, truncations = [], []
    for mask, alt, transfer in itertools.product(range(4), (0, 1), (0, 1)):
        body, code = images
        width = mask.bit_count()
        packets = TOPOLOGY["startup_packets"](body, code, mask, 0, (0, 0), Machine)
        assert [(p[0], p[0x18], p[0x11]) for p in packets] == [
            (target, slot, width) for slot, target in enumerate(i for i in range(2) if mask & 1 << i)]
        vm = Machine(*images)
        vm.put(0x8164 + 0x2a, width, 2)
        vm.put(0x8164 + 0x0c, alt, 1)
        metadata = []
        vm.run(0x2d1a0, None, hooks={0x15ac: lambda m: metadata.append((m.r["a11"], m.r["a12"])),
                                    0x14ec: no_effect})
        size = (0, 0x724, 0x994)[width]
        expected_ver = ((0, 0x620105, 0x620205), (0, 0x621101, 0x621201))[alt][width]
        assert metadata == [(0, expected_ver), (1, size)]
        vm.put(COUNT288, 0x7f800001)
        vm.put(COUNT289, 0x01000001)
        vm.put(TARGET294, 0x80000000)
        publish(vm)
        vm.r["a1"] = 0x51000
        copies = []

        def copy(m):
            copies.append((m.r["a10"], m.r["a11"], m.r["a12"]))

        def next_page(m):
            assert (m.r["a10"], m.r["a11"], m.r["a12"]) == (0x7fe0, 0x51010, 0x4b4)

        vm.run(0x2d15a, 0x2d18a, hooks={0x3b6ac: lambda m: m.r.update(a10=transfer),
                                       0x3b3d8: copy, 0x3b6c0: next_page})
        assert copies == ([(0x7fe0, OUT, 0x4b4), (0x51010, 0x15660, 0x4e0)] if transfer else [])
        # These views model external file truncation after the checked transfer
        # call. No firmware instruction takes a host filesystem prefix length.
        if mask in (1, 2, 3) and not alt and transfer:
            prefix = bytes(vm.get(OUT + i, 1) for i in range(0x4b4))
            for length in sorted({0, 0x4b4, *(4 * index + j for index in (288, 289, 294) for j in range(5))}):
                image = prefix[:length]
                complete = [word(image, index*4) if len(image) >= index*4+4 else None
                            for index in (288, 289, 294)]
                assert complete == [value if length >= offset+4 else None for offset, value in
                                    ((0x480, 0x7f800001), (0x484, 0x01000001), (0x498, 0x80000000))]
                truncations.append(dict(presence=mask, file_length=length, visible_u32=complete))
        rows.append(dict(presence=mask, firmware_targets=[p[0] for p in packets], alternate_format=alt,
                         transfer_hook=transfer, table_version=hex(expected_ver), table_bytes=size,
                         observed_copy_arguments=copies))
    return compact(rows, [0, 5, 9, 13, 15]), compact(truncations, [1, 4, 6, 11, len(truncations) - 1])


def checked_windows(body, code):
    ranges = (
        (0x3117c, 0x31188), (0x311bb, 0x311d6), (0x31207, 0x31242),
        (0x3d0f2, 0x3d0fa), (0x1f35b, 0x1f36c), (0x3cdb4, 0x3cdcf),
        (0x3ce0b, 0x3ce2e), (0x3ce4d, 0x3ce7d), (0x37dc7, 0x37df7), (0x37df9, 0x37e38),
        (0x37ece, 0x37f26), (0x2d113, 0x2d14e), (0x2d15a, 0x2d18a),
        (0x2d1a0, 0x2d1ee),
    )
    verified = []
    for begin, end in ranges:
        pc = begin
        while pc < end:
            raw = bytes.fromhex(code[pc]["bytes"])
            assert body[pc:pc + len(raw)] == raw
            pc += len(raw)
        assert pc == end
        raw = body[begin:end]
        verified.append(dict(rva=hex(begin), end_exclusive=hex(end), bytes=raw.hex(), sha256=digest(raw)))
    return verified


def report(input_dir, study_dir):
    smu_name = "smu-62-54-body.bin"
    body = (input_dir / smu_name).read_bytes()
    listing = study_dir / "smu/smu-study.json"
    code = TOPOLOGY["instructions"](listing, body, TOPOLOGY["SMU_SHA"])
    cap = input_dir / "ProArt-X870E-CREATOR-WIFI-ASUS-2503.CAP"
    assert digest(cap.read_bytes()) == CAP_SHA
    data_points = ((0x122b0, OUT), (0x122cc, PTR), (0x12630, 0xd76c), (0x129e8, 0x15e40),
                   (0x129e4, 0x112cc), (0x112cc, 0), (0x114b4, bits(0.1)),
                   (PTR + 4 * 288, COUNT288), (PTR + 4 * 289, COUNT289), (PTR + 4 * 294, 0))
    assert all(word(body, loc) == expect for loc, expect in data_points)
    images = body, code
    published, prefixes = reader(images)
    batches = dict(common_288_service=counter288(images), common_288_sequences=latch_sequences(images),
                   common_289_service=counter289(images), common_294_state=record294(images),
                   presence_metadata_and_transfer=published)
    counts = {key: value["cases"] for key, value in batches.items()}
    return dict(
        schema=1, platform="ASUS ProArt X870E-CREATOR WIFI", track="R6 B", bios="2503", smu="98.84.0",
        hardware_accessed=False, same_boot_verified=False, mp5_commit_verified=False,
        capsule_sha256=CAP_SHA, sources={"smu": dict(file=smu_name, sha256=digest(body),
                    ghidra_listing_sha256=digest(listing.read_bytes()), windows=checked_windows(body, code),
                    literal_words=[dict(rva=hex(i), bytes=body[i:i+4].hex(), value=hex(v)) for i, v in data_points])},
        rva_convention="Flat, pinned SMU firmware offsets. MMIO coordinates are inputs to a synthetic read stream.",
        instructions_emulated=True, physical_units_verified=False, atomic_snapshot_verified=False,
        fields={
            "288":dict(byte_offset="0x480", storage="u32", source="0xd774", callback="0x3117c",
                       arm="0x3d0f2..0x3d0fa sets byte[0x82ff] to one",
                       service="byte[0xc175] == 0 and the low byte of word[0x03010af4] == 0 enter the zero-status branch. After 0x30118 and 0x30ab8 only the second read of byte[0x82ff] determines whether it clears and the u32 wraps upward.",
                       interpretation="Count of this software store. The initiating physical event is unverified."),
            "289":dict(byte_offset="0x484", storage="u32", source="0xd770", caller="0x1f2f8", worker="0x3cd78",
                       service="Caller 0x1f35f submits response 1 before checking byte[0x82fd]. Worker waits for bit 31 of word[0xf8a1071c] and for bits 13:12 of word[0xf8b05334] to clear. At 0x3ce5d/0x3ce7b it clears the caller flag and increments modulo 2^32.",
                       interpretation="Count of the worker reaching this point. A prior response alone does not establish the increment."),
            "294":dict(byte_offset="0x498", storage="binary32_bits", destination=hex(TARGET294), producer="0x37db8",
                       gate="State byte[0xd1c0] == 3 and 0x37ff4 returns exactly 1.",
                       nonzero_msb="The upper byte of the first reply word times binary32 literal 0x3dcccccd goes to the common PM word and all three mirrors.",
                       zero_msb="The PM word gets the image's +0.0 literal at 0x112cc. Mirrors use unsigned byte[0xd24c+byte[0xd20b]] converted to binary32.",
                       mirrors=[hex(x) for x in MIRRORS], pointer_copy_source=None,
                       unknowns="The physical meaning and the hardware validity of a nonzero table index remain unverified.")},
        publication="0x2d13a walks all 301 pointers at 0xb340 and preserves raw 32-bit words. A null entry skips the destination store. Common words keep their offsets with either supported nonempty presence mask size.",
        legacy_quirk=[dict(id=QUIRK, rva="0x37f05", effect="The zero reply high byte publishes the zero literal in PM word 294 even when the selected fallback byte gives a positive value in the three firmware-local mirrors.")],
        replay_case_counts=dict(**counts, total=sum(counts.values())), original_cases=batches,
        offline_prefix_checks=prefixes,
        scope=["External calls other than the two observed producer bodies are isolated. Byte changes injected between latch reads and all MMIO responses are independent fixtures.",
               "Unknown event statuses stop at the diagnostic branch 0x31289. An exhausted poll stream stops before the missing load; it is not a firmware timeout.",
               "The final transfer helper is intercepted at its actual call arguments. Host file prefixes are a separate check. A production decoder can require a complete PM table.",
               "No elapsed time, measured hardware quantity, physical target identity, same-boot linkage or MP5 commit is inferred from these words."],
        r7="Trace the status-zero event source before 0x3117c and the 0x37ff4 reply producer to identify the packed source and the initialization/valid indices of 0xd24c.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, default=ROOT / "build/firmware-input")
    parser.add_argument("--study-dir", type=Path, default=ROOT / "build/firmware-evidence")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = report(args.input_dir, args.study_dir)
    data = (json.dumps(result, indent=2) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(data)
    else:
        assert args.check.read_bytes() == data, "X870E R6 B original replay differs"
    print(f'{result["replay_case_counts"]["total"]} SMU original scenarios, '
          f'{result["offline_prefix_checks"]["cases"]} separate offline prefixes')


if __name__ == "__main__":
    main()
