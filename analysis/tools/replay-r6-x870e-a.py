#!/usr/bin/env python3
"""Replay Granite context restoration and the two distinct Curve Shaper rebuilds."""
import argparse
import bisect
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct

HERE = Path(__file__).resolve().parent
SHAPER = runpy.run_path(str(HERE / "firmware-granite-curve-shaper.py"))
TOPOLOGY = SHAPER["T"]
Slice, f32 = SHAPER["Slice"], SHAPER["f32"]
CONFIG, KEY, STRIDE = 0x7820, 0x7cac, 0x4c10
MATRIX, MODEL, CORE = 0x19bd4, 0x19ac0, 0xebf8
DESCRIPTORS, SAVE_BASE, DIRECTORY = 0x162a0, 0x300000, 0x280000
SLOTS = (0x1a, 0x26)
MASK = 0xffffffff
QUIRKS = ["x870e_smu_restore_zero_offset_spins", "x870e_mp5_short_fuse_prefix_uses_preceding_anchor"]
CAP_SHA = "f34be92fa4577c976b299495d29f66e437839165cfecf2856d030487880b20a9"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def u32(data, address):
    return struct.unpack_from("<I", data, address)[0]


def bits(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def compressed_digest(value):
    return sha(json.dumps(value, separators=(",", ":"), sort_keys=True).encode())


def slot_window(target):
    return 0xf8000000 + (target + 2) * 0x100000


class ModelSlice(Slice):
    """Support the four signed branches in the merge loop and its caller."""

    def run(self, pc, stop=None, **kwargs):
        # The inherited interpreter validates every byte. Its unsupported signed
        # branches here fall outside all LOOPGTZ bodies; their software branch
        # resumes a fresh block without carrying an active Xtensa loop.
        for _ in range(10000):
            try:
                return super().run(pc, stop, **kwargs)
            except ValueError as exc:
                pc = self.trace[-1]
                if not str(exc).startswith("Unmodeled instruction at") or pc not in (
                    0x29f2f, 0x29f67, 0x29fea, 0x2a027
                ):
                    raise
                row = self.code[pc]
                op, args = row["text"].split()
                a, b, target = args.split(",")
                signed = lambda v: (v ^ 0x80000000) - 0x80000000
                assert op == ("blt" if pc == 0x2a027 else "blti")
                right = signed(self.r[b]) if b.startswith("a") else int(b, 0)
                raw = bytes.fromhex(row["bytes"])
                assert len(raw) == 3 and self.body[pc:pc+3] == raw
                pc = int(target, 16) if signed(self.r[a]) < right else pc + 3
        raise AssertionError("Unexpected signed-branch iteration count")


def child(vm, entry, stop=None, hooks=None, stack_size=0x20):
    """Rotate windowed CALL8 arguments and use the callee's own local frame."""
    callee = type(vm)(vm.body, vm.code)
    callee.ram = vm.ram
    callee.r["a1"] = vm.r["a1"] - stack_size
    for i in range(6):
        callee.r[f"a{2+i}"] = vm.r[f"a{10+i}"]
    callee.f.update(vm.f)
    callee.run(entry, stop, hooks={} if hooks is None else hooks)
    return callee


def cache_list(body, code, command):
    entry = {0x77: 0x30488, 0x78: 0x304b4, 0x92: 0x304d8}[command]
    assert struct.unpack_from("<II", body, 0x13298 + 8*command) == (entry, 6)
    vm = Slice(body, code)
    vm.r.update(a1=0x54000, a2=0x101)
    for i, byte in enumerate(body[DESCRIPTORS:DESCRIPTORS+0x60]):
        vm.put(DESCRIPTORS+i, byte, 1)
    spans, replies, pointers = [], [], []
    helper = 0x14b4 if command == 0x78 else 0x147c

    def cache(w):
        span = (w.r["a10"], w.r["a11"])
        spans.append(span)
        inner = 0x28ac if command == 0x78 else 0x2890
        start = child(w, helper, hooks={inner: lambda c: addresses(c, span)})
        assert start.trace[0] == helper

    def addresses(w, span):
        assert (w.r["a10"], w.r["a11"]) == span
        callee = child(w, 0x28ac if command == 0x78 else 0x2890,
                       0x28b9 if command == 0x78 else 0x289d)
        assert callee.r["a3"] == ((span[0] & 15) + span[1] + 15) // 16

    vm.run(entry, None, hooks={0x30448: lambda w: None, 0x30460: lambda w: None,
                               helper: cache, 0x119c: lambda w: pointers.append(w.r["a11"]),
                               0x1178: lambda w: replies.append(w.r["a11"])})
    assert spans == list(struct.iter_unpack("<II", body[DESCRIPTORS:DESCRIPTORS+0x60]))
    assert len(spans) == 12 and spans[7] == (CONFIG, STRIDE)
    assert pointers == ([DESCRIPTORS] if command == 0x77 else []) and replies == [1]
    return spans


def sparse_copy(vm, source, dest, count):
    """Simulate completion only at the DMA transport boundary; keep overlapping ranges well-defined."""
    copied = {dest+k-source: v for k, v in vm.ram.items() if source <= k < source+count}
    for k in [k for k in vm.ram if dest <= k < dest+count]:
        del vm.ram[k]
    vm.ram.update(copied)


class MissingOffset(Exception):
    pass


def context_case(body, code, template, spans, active, restore, missing, seed, allocate=False):
    vm = Slice(body, code)
    assert list(struct.iter_unpack("<II",template)) == spans
    vm.r.update(a1=0x51000)
    vm.put(0xca70, SAVE_BASE)
    vm.put(0xca78, 0)
    vm.put(0xca7c, DIRECTORY)
    vm.put(0xca80, 0x160000)
    vm.put(0xca88, 0)
    vm.put(0x6814, active ^ 3, 2)  # Deliberately different from the active mask.
    vm.put(0x6816, active, 2)
    old = [0x4e39e83a if target == 0 and seed == 0 else bits((17 + seed) * (target+1))
           for target in range(2)]
    live = [bits(-35.5-seed-target) for target in range(2)]
    seeds = [bits(3.5+seed+target) for target in range(2)]
    events, copied_slots = [], []
    current_tag = None

    for i in range(0x12, 0x2b):
        vm.put(DIRECTORY+4*i, 0x2000+0x6000*i)
    if allocate:
        for target in range(2):
            vm.put(DIRECTORY+4*SLOTS[target], 0)

    def saved(tag):
        return SAVE_BASE + vm.get(DIRECTORY+4*tag)

    for target in range(2):
        window = slot_window(target)
        for i, byte in enumerate(template):
            vm.put(window+DESCRIPTORS+i, byte, 1)
        vm.put(window+KEY, old[target])
        vm.put(window+KEY-4, 0xace05500+target)
        vm.put(window+KEY+4, 0x5600babe+target)
        if vm.get(DIRECTORY+4*SLOTS[target]):
            vm.put(saved(SLOTS[target]) + KEY-CONFIG, seeds[target])
    # The directory snapshot returned to the SMU is itself stored as type 0x12.
    for i, byte in enumerate(template):
        vm.put(saved(0x12)+i, byte, 1)

    def transfer(w):
        descriptor = w.r["a10"]
        source, dest = w.get(descriptor+4), w.get(descriptor+8)
        size = w.get(descriptor+2, 2)
        mode = w.get(descriptor+1, 1)
        assert w.get(descriptor, 1) == 2 and mode in (4, 8)
        # Run the DMA descriptor stores. Posted copies, status and cache effects
        # are explicitly simulated. The source/destination here are firmware operands.
        send = type(vm)(vm.body, vm.code)
        send.ram = vm.ram
        send.r.update(a2=descriptor, a3=2)
        send.run(0x3b26a, 0x3b2b2)
        hardware_desc = 0x3400000 | (0xd2a0 + 32*2)
        assert (w.get(hardware_desc+4), w.get(hardware_desc+8),
                w.get(hardware_desc+16)) == (size, source, dest)
        sparse_copy(w, source, dest, size)
        if current_tag in SLOTS and size == STRIDE:
            tr = SLOTS.index(current_tag)
            events.append([current_tag, hex(source), hex(dest), size])
            if dest == slot_window(tr)+CONFIG:
                copied_slots.append(tr)

    def section(w, entry):
        nonlocal current_tag
        current_tag = w.r["a12"]
        if entry == 0x35384 and w.get(DIRECTORY+4*current_tag) == 0:
            # legacy_quirk x870e_smu_restore_zero_offset_spins. Execute the lookup
            # and the selected self-branch, using a budget so the verifier terminates.
            callee = Slice(body, code)
            callee.ram = w.ram
            callee.r.update(a1=w.r["a1"]-0x30, a2=w.r["a10"], a3=w.r["a11"], a4=current_tag)
            try:
                callee.run(entry, None, budget=50, hooks={0x34f30:transfer})
            except ValueError as exc:
                assert str(exc) == "Bounded instruction budget exceeded"
                assert callee.trace[-8:] == [0x353c6]*8
                raise MissingOffset from None
            raise AssertionError("Zero index unexpectedly returned")
        child(w, entry, hooks={0x34f30: transfer}, stack_size=0x30)

    def message(w):
        assert w.r["a11"] in (0x77, 0x51)
        if w.r["a11"] == 0x77:
            w.r["a10"] = DESCRIPTORS
        else:
            w.r["a10"] = 0xcafe
    if active:
        vm.run(0x3d878, None, hooks={0x1d488: message, 0x2e72c:lambda w:None,
                                     0x352f0:lambda w:section(w, 0x352f0)})
        for t in range(2):
            if active & (1 << t):
                assert vm.get(saved(SLOTS[t])+KEY-CONFIG) == old[t]
    vm.put(0x6816, restore, 2)
    vm.put(0x6814, restore ^ 3, 2)
    for t in range(2):
        vm.put(slot_window(t)+KEY, live[t])
    if missing is not None:
        vm.put(DIRECTORY + 4*missing, 0)
    signals = []
    stopped = None
    try:
        vm.run(0x3d940, None, hooks={0x1d6fc:lambda w: signals.append(w.r["a10"]),
                                     0x2e72c:lambda w:None, 0x1d488:message,
                                     0x35384:lambda w:section(w, 0x35384)})
    except MissingOffset:
        stopped = current_tag
    tags = [0x12] + [0x13 + target*12 + index for target in range(2) if restore & (1 << target)
                   for index in range(12)]
    intended = tags[:tags.index(missing)] if missing in tags else tags
    assert stopped == (missing if missing in tags else None)
    assert signals == ([0x92] if stopped is not None else [0x92, 0x78])
    assert copied_slots == [t for t in range(2) if SLOTS[t] in intended]
    final = [vm.get(slot_window(t)+KEY) for t in range(2)]
    expected = [((old[t] if active & (1<<t) else seeds[t]) if t in copied_slots else live[t])
                for t in range(2)]
    assert final == expected
    for t in copied_slots:
        if active & (1<<t):
            assert [vm.get(slot_window(t)+KEY+x) for x in (-4,4)] == [0xace05500+t,0x5600babe+t]
    return dict(save_active_mask=active, restore_active_mask=restore, allocate_new_save_slots=allocate,
                words_before_save=[hex(x) for x in old],
                words_in_previous_save=[None if allocate else hex(x) for x in seeds],
                words_before_restore=[hex(x) for x in live],
                zero_slot=missing, stopped_slot=stopped, target_words=[hex(x) for x in final],
                restored_targets=copied_slots, broadcasts=signals, config_transfers=events)

def fuse_count(body, code, count, failure):
    vm = ModelSlice(body, code)
    vm.r["a1"] = 0x52000
    seen = []
    def fuse(w):
        key, width = w.r["a10"], w.r["a11"]
        if width == 13:
            spacing = (0x21cd, 0x221b)
            row = int(key >= spacing[1])
            idx = (key-spacing[row])//13
            seen.append([row,idx])
            assert key == spacing[row]+13*idx and 0 <= idx < 6
            w.r["a10"] = 0 if idx == count and row in failure else 2+idx+row
        else:
            assert width == 9
            w.r["a10"] = (3*key) & 0x1ff
    def first_fuse(w):
        assert (w.r["a10"],w.r["a11"]) == (0x2c43,8)
        w.r["a10"] = 20
    vm.run(0x2a6fc, 0x2a7d9, hooks={0x2e554:fuse, 0x2e498:first_fuse})
    assert vm.get(0x19ade,1) == count
    assert seen == [[row, i] for i in range(min(count+1, 6)) for row in (0,1)]
    return dict(count=count, first_zero_sources=list(failure) if count<6 else [],
                fuse_pairs=len(seen)//2, state_address="0x19ade")


def table_words(vm, base, length):
    return [vm.get(base+4*i) for i in range(length)]


def rebuild_case(body, code, count, pattern, alternate, previous=None):
    vm = ModelSlice(body, code)
    vm.r["a1"] = 0x52000
    # Preserve four distinct areas: the receiver matrix, common model, core
    # output columns and the six core-specific input arrays.
    for address in range(MODEL, MATRIX+60, 4):
        vm.put(address, bits(-4096.0))
    vm.put(0x18b6c, u32(body, 0x18b6c))
    expected = list(range(-7,8))
    old = [v + (9 if j%2 else -5) for j,v in enumerate(expected)]
    masks = ((0,0,0,0,0), (7,7,1,0,0), (0,3,4,5,6), (7,7,7,7,7))[pattern]
    margins = [expected[3*t+j] if masks[t] & (1<<j) else old[3*t+j]
               for j in range(3) for t in range(5)]
    temps = [-48,-16,16] if alternate else [-32,0,32]
    codes = [10*i for i in range(5)]
    frequencies = [float(i) for i in range(5)]
    signed10 = [(-128 if alternate else 16) + 4*i for i in range(15)]
    table = [float(x+y) for x,y in zip(signed10,margins)]
    for i, v in enumerate(margins):
        vm.putf(MATRIX+4*i, v)
    vm.put(0x19ade, count, 1)
    sentinels = []
    def low_high(slot):
        return [float(2+slot+73*(count<2)), float(18+3*slot+73*(count<2))]

    for slot in range(8):
        base = CORE+0x520*slot
        blocks = (0,0x44,0x88,0xcc,0x110)
        sentinels.append([])
        for col, offset in enumerate(blocks):
            prior = (previous[slot][col] if previous is not None
                     else [bits(900+100*slot+20*col+k) for k in range(17)])
            sentinels[-1].append(list(prior))
            for k in range(17):
                vm.put(base+offset+4*k, prior[k])
        axes = [[-1.0,0.0,1.0,2.0,3.0,4.0], [0.5,1.0,1.5,2.0,4.0,4.5]]
        # The base-curve portion is constant along frequency for each input
        # row. Each slot and temperature produce a different known result.
        vals = low_high(slot)
        for line in range(2):
            for k in range(count):
                vm.putf(base+(0x19c,0x1b4)[line]+4*k, axes[line][k])
            for k in range(0, max(count-1,1)):
                vm.putf(base+(0x1cc,0x1e4)[line]+4*k, vals[line])
                vm.putf(base+(0x1fc,0x210)[line]+4*k, 0)
            if count < 2:
                # legacy_quirk x870e_mp5_short_fuse_prefix_uses_preceding_anchor.
                # n-2 is negative. Poison the ordinary in-array elements while
                # putting distinctive old words at the preceding addresses.
                k = count-2
                for off, value in zip(((0x19c,0x1b4)[line], (0x1cc,0x1e4)[line],
                                       (0x1fc,0x210)[line]), (0.0, vals[line], 0.0)):
                    vm.putf(base+off+4*k, value)
                vm.putf(base+(0x1cc,0x1e4)[line], -1700-slot)

    fuse_values = {(0x267d+8*j,8):v&255 for j,v in enumerate(temps)}
    fuse_values.update({(0x2695,2):0, (0x2697,2):2, (0x1fb7,5):25, (0x1fae,9):0})
    for t in range(5):
        fuse_values[(0x25c9+6*t,6)] = codes[t]
        for j, start in enumerate((0x25e7,0x2619,0x264b)):
            fuse_values[(start+10*t,10)] = signed10[5*j+t] & 0x3ff
    read_keys = []
    def fuse(w):
        key = (w.r["a10"],w.r["a11"])
        read_keys.append(key)
        w.r["a10"] = fuse_values[key]
    def sign(w):
        w.r["a10"] = child(w, 0x24a34).r["a2"]
    def coefficient(w):
        w.f["f0"] = child(w, 0x24ae4).f["f0"]
    def reciprocal(w):
        # The hardware-specific reciprocal refinement is a boundary. Every
        # test denominator is nonzero with an exactly representable dyadic inverse.
        den = w.f["f0"]
        assert den and f32(1/den) == 1/den
        w.f["f0"] = 1/den

    before = dict(vm.ram)
    commit_word = 0xffffff80 if alternate else 0x80
    vm.r["a2"] = 0x778
    def mailbox(w):
        assert w.r["a10"] == 0x778
        w.r["a10"] = commit_word
    def first_stage(w):
        child(w, 0x29b14, stack_size=0x30,
              hooks={0x2e554:fuse, 0x24a34:sign, 0x24ae4:coefficient, 0x327b0:reciprocal})
    vm.run(0x2a048, 0x2a058, hooks={0x11b4:mailbox, 0x29b14:first_stage})
    assert len(read_keys) == len(set(read_keys)) == len(fuse_values)
    assert table_words(vm, 0x19b5c,15) == [bits(v) for v in table]
    assert table_words(vm, 0x19b48,5) == [bits(v) for v in frequencies]
    assert table_words(vm, 0x19b34,3) == [bits(v) for v in temps]
    assert table_words(vm, 0x19b40,2) == [bits(1/32)]*2
    for j in range(3):
        slopes = [table[5*j+t+1]-table[5*j+t] for t in range(4)]
        assert table_words(vm,0x19b98+20*j,5) == [bits(v) for v in slopes+[slopes[-1]]]
    assert not any(before.get(k) != v for k,v in vm.ram.items() if CORE <= k < CORE+8*0x520)
    global_snapshot = {k:v for k,v in vm.ram.items() if MODEL <= k < MATRIX+60}
    assert table_words(vm,MATRIX,15) == [bits(m) for m in margins]

    def merge(w):
        child(w, 0x29f2c)
    calls = []
    def evaluate(w):
        record = w.r["a10"]
        assert record >= CORE and (record-CORE) % 0x520 == 0
        temperature, frequency = w.f["f0"], w.f["f1"]
        v = child(w,0x297a0)
        w.f["f0"] = v.f["f0"]
        calls.append(((record-CORE)//0x520,temperature,frequency))
    def second_stage(w):
        child(w, 0x29f9c, stack_size=0x50, hooks={0x29f2c:merge, 0x297a0:evaluate})
    acknowledgements = []
    vm.run(0x2a058, None, hooks={0x29f9c:second_stage, 0x2e834:lambda w:acknowledgements.append(True)})
    assert vm.trace[-4:] == [0x2a058,0x2a05b,0x2a07e,0x2a081] and acknowledgements == [True]
    n = 2*count+5
    assert vm.get(0x19adf, 1) == n
    assert {k:v for k,v in vm.ram.items() if MODEL <= k < MATRIX+60 and k != 0x19adf} == {
        k:v for k,v in global_snapshot.items() if k != 0x19adf}
    assert {k:v for k,v in vm.ram.items() if MATRIX <= k < MATRIX+60} == {
        k:v for k,v in before.items() if MATRIX <= k < MATRIX+60}
    expected_axis = sorted(axes[0][:count]+axes[1][:count]+frequencies)
    def curve(row, x):
        if x <= frequencies[0]:
            return table[5*row]
        i = max(0,min(3,bisect.bisect_left(frequencies,x)-1))
        return table[5*row+i] + (x-i)*(table[5*row+i+1]-table[5*row+i])
    stored = []
    for slot in range(8):
        u,v = low_high(slot)
        rows = [[curve(j,x) + (u, (u+v)/2,v)[j] for x in expected_axis] for j in range(3)]
        columns = [expected_axis, rows[0], rows[1], [b-a for a,b in zip(*rows[:2])],
                   [b-a for a,b in zip(*rows[1:])]]
        stored.append([])
        for col, offset in enumerate((0,0x44,0x88,0xcc,0x110)):
            got = table_words(vm,CORE+slot*0x520+offset,17)
            assert got[:n] == [bits(x) for x in columns[col]], (slot,col,count,got,columns[col])
            assert got[n:] == sentinels[slot][col][n:]
            stored[-1].append(got)
    assert len(calls) == 8 * 4 * n
    details = dict(fuse_pairs=count, receiver_masks=list(masks), alternate_fuses=alternate, synthetic_commit_word=hex(commit_word),
                   temperature_anchors=temps, frequency_codes=codes, signed10_fuses=signed10,
                   receiver_signed=margins, common_model=table,
                   core_point_count=n, core0_sorted_axis=expected_axis,
                   core0_first_low=[struct.unpack("<f",struct.pack("<I",stored[0][1][0]))[0],
                                    struct.unpack("<f",struct.pack("<I",stored[0][2][0]))[0]],
                   core0_columns=[vec[:n] for vec in stored[0]],
                   last_base_curve_index=count-2, helper_evaluations=len(calls),
                   retained_tail_words_per_column=17-n, core_outputs_sha256=compressed_digest(stored))
    return details,stored

def neighbouring_controls(body, code):
    cases = []
    for enabled, value, command in itertools.product((0,1), (0,0x12345678,0xffffffff), (0x48,0x8a)):
        entry, address = ((0x2df80,0x7c8c) if command == 0x48 else (0x2df54,0x7c7c))
        assert u32(body,0x13298+8*command) == entry
        vm = Slice(body,code)
        vm.r.update(a1=0x52000,a2=0x778)
        vm.put(CONFIG,enabled,1)
        vm.put(address,0xf00dcafe)
        vm.put(KEY,0xf1f2f3f4)
        def argument(w):
            assert w.r["a10"] == 0x778
            w.r["a10"] = value
        hooks = {0x11b4:argument, 0x31e7c:lambda w:None, 0x31f8c:lambda w:None,
                 0x2d9e8:lambda w:None, 0x2e834:lambda w:None}
        stop = 0x2dfa0 if command == 0x48 and enabled else None
        vm.run(entry,stop,hooks=hooks)
        assert vm.get(KEY) == 0xf1f2f3f4
        assert vm.get(address) == (value if enabled else 0xf00dcafe)
        cases.append(dict(command=hex(command), enabled=enabled, payload=hex(value),
                          neighbouring_address=hex(address), changes_key=False))
    return cases


def consume(body, code, input_bits):
    vm = Slice(body,code)
    vm.put(KEY,input_bits)
    vm.put(KEY+STRIDE,bits(-9999.0))
    def install(w):
        result = child(w,0x2d818)
        assert result.ram is w.ram
    vm.run(0x2d8b1,0x2d8c1,hooks={0x2d818:install})
    v = struct.unpack("<f",struct.pack("<I",input_bits))[0]
    got = vm.get(0x1302c)
    assert vm.get(0x13160) == got == bits(f32(v*f32(0.05)))
    return hex(got)


def windows(body, code, ranges, image):
    result = []
    for start, end in ranges:
        data = body[start:end]
        rows = [dict(rva=hex(pc),bytes=code[pc]["bytes"],text=code[pc]["text"])
                for pc in sorted(code) if start <= pc < end]
        result.append(dict(image=image,rva=hex(start),end_exclusive=hex(end),
                           bytes=data.hex(),sha256=sha(data),instructions=rows))
    return result


def investigate(smu, sc, mp5, mc, study_hashes):
    template = mp5[DESCRIPTORS:DESCRIPTORS+0x60]
    assert u32(mp5,KEY) == 0x4e39e83a and KEY-CONFIG == 0x48c
    caches = [cache_list(mp5,mc,n) for n in (0x77,0x78,0x92)]
    assert caches[0] == caches[1] == caches[2]
    neighbours = neighbouring_controls(mp5,mc)
    configs = []
    for active, restore, zero in itertools.product((1,2,3),range(4),
                                                   (None,0x12,0x13,0x19,0x1a,0x1b,0x25,0x26,0x27)):
        r = context_case(smu,sc,template,caches[0],active,restore,zero,0)
        configs.append(r)
    for active in (1,2,3):
        configs.append(context_case(smu,sc,template,caches[0],active,active,None,1,allocate=True))
    # Different generations of local state and retained storage are deliberate.
    # A local state may be restored without an observed change to its raw bits.
    for row in configs:
        row["factor_words_after_initialization"] = [consume(mp5,mc,int(w,16)) for w in row["target_words"]]
    count_rows = [fuse_count(mp5,mc,count,failure) for count in range(6)
                  for failure in ((0,),(1,),(0,1))]
    count_rows.append(fuse_count(mp5,mc,6,()))
    model_cases = [rebuild_case(mp5,mc,count,pattern,alternate)[0]
                   for count,pattern,alternate in itertools.product(range(7),range(4),(False,True))]
    previous_case, previous = rebuild_case(mp5,mc,6,0,False)
    next_case, _ = rebuild_case(mp5,mc,0,1,False,previous)
    assert next_case["retained_tail_words_per_column"] == 12
    sranges = ((0x3c96d,0x3c973),(0x3ccc9,0x3cccf),(0x3d880,0x3d89d),(0x3d8a5,0x3d8d3),
               (0x3d90c,0x3d91f),(0x3d946,0x3d964),(0x3d997,0x3d9b3),(0x3d9c3,0x3d9d4),
               (0x35349,0x3535b),(0x35387,0x353aa),(0x353aa,0x353c9),(0x3b26a,0x3b2b2))
    mranges = ((DESCRIPTORS+7*8,DESCRIPTORS+8*8),(KEY,KEY+4),(0x3048e,0x304ad),
               (0x304b7,0x304c9),(0x304db,0x304ed),(0x2890,0x28ac),(0x28ac,0x28c8),
               (0x2df63,0x2df76),(0x2df8f,0x2dfa0),(0x2d81b,0x2d835),(0x2d8b1,0x2d8c1),
               (0x2a052,0x2a05b),(0x29b23,0x29b3d),(0x29bea,0x29c57),(0x29c6e,0x29ca5),
               (0x2a742,0x2a75d),(0x2a7c7,0x2a7d9),(0x29fa1,0x29fbf),(0x29fcb,0x29fdb),
               (0x29ffe,0x2a02a),(0x2a038,0x2a048),(0x297f8,0x29810),(0x2981e,0x29832),
               (0x29846,0x29858))
    all_windows = windows(smu,sc,sranges,"smu")+windows(mp5,mc,mranges,"mp5")
    assert all(w["instructions"] or int(w["rva"],16) in (DESCRIPTORS+7*8,KEY) for w in all_windows)
    counts = dict(mp5_command_lists=len(caches), neighbouring_mailboxes=len(neighbours),
                  save_restore_scenarios=len(configs), fuse_prefix_scenarios=len(count_rows),
                  two_rebuild_scenarios=len(model_cases), ordered_two_generation_scenarios=1)
    return dict(schema=1,platform="ASUS ProArt X870E-CREATOR WIFI",track="R6 A",bios="2503",firmware="98.84.0",
                capsule_sha256=CAP_SHA,hardware_accessed=False,same_boot_verified=False,mp5_commit_verified=False,
                sources={key:dict(file=key+"-62-54-body.bin",sha256=sha(body),bytes=len(body),
                                  ghidra_listing_sha256=study_hashes[key]) for key,body in (("smu",smu),("mp5",mp5))},
                rva_convention="Offsets in the pinned flat firmware images; RAM and DMA windows are separate spaces.",
                verified_instruction_windows=all_windows, counts=counts,
                original_instruction_replays=sum(counts.values()),
                counting="One case per listed command, routing input, terminal fuse prefix or two-phase model input. Calls to cache, DMA, coefficient and interpolation helpers inside a case are not added.",
                legacy_quirk=QUIRKS, configuration=dict(
                    record_start=hex(CONFIG),record_size=hex(STRIDE),parameter=hex(KEY),parameter_offset="0x48c",
                    firmware_image_word="0x4e39e83a",descriptor_index=7,descriptor_address="0x162d8",
                    save_handler="SMU 0x3d878",restore_handler="SMU 0x3d940",save_slots=[hex(v) for v in SLOTS],
                    destination_words=[hex(slot_window(t)+KEY) for t in range(2)],active_mask="SMU u16[0x6816]",
                    dma_submission="SMU 0x35384 constructs the restore descriptor. 0x3b292/0x3b298/0x3b2ae write its length, source and destination to the DMA engine descriptor.",
                    zero_offset="At SMU 0x353aa a zero directory value branches to 0x353c6, which jumps to itself. Earlier submitted copies remain, later sections and the final 0x78 have not been reached.",
                    provenance="The snapshot bulk write transports the earlier saved raw parameter. Its cold image bits are known. An earlier runtime calculation or a calibrated physical value is not established.",
                    destinations_are_modelled_dma=True, mp5_cache_maintenance=["0x77 writeback/invalidate and return list","0x92 writeback/invalidate","0x78 invalidate"],
                    cache_line_bytes=16, neighbouring_mailboxes=neighbours,scenarios=configs),
                model=dict(receiver_matrix="MP5 0x19bd4 + 20*column + 4*tier",
                           first_stage="0x29b14 reads the three temperature fuses and five frequency fuses. 0x19b5c holds signed10_fuse + receiver margin for each of 15 cells. 0x19b98 holds adjacent-frequency slopes; the fifth slope duplicates the fourth.",
                           second_stage="0x29f9c writes count=2*n+5 at 0x19adf. For each of eight 0x520-byte records starting at 0xebf8 it merges/sorts two n-value arrays with the five common knots, evaluates 0x297a0 at each of three temperature anchors, and stores two low values and their forward differences. Duplicate frequencies survive the merge.",
                           point_count="0x2a6fc counts the contiguous prefix of six nonzero u13 fuse pairs (0x21cd, 0x221b) with bit-address stride 13; the first pair with either component zero stops it.",
                           slot_fields={"0x0":"sorted coordinates","0x44":"value at T0","0x88":"value at T1",
                                        "0xcc":"value(T1)-value(T0)","0x110":"value(T2)-value(T1)"},
                           short_prefix="The 0x297a0 base-curve interpolation starts from signed index n-2. For n=0 or 1 it loads prior words at offsets -8/-4 from six member arrays. Those input words are distinct from ordinary slot coordinate samples.",
                           simulation_boundaries="Identical, synthetic fuse replies are used across the two stages. All reciprocal helper inputs are exactly invertible dyadics. Core base-curve values are synthetic; no device fuse read, operating voltage, commit or same-boot pair is inferred.",
                           count_cases=count_rows,cases=model_cases,
                           ordered_shrink=dict(before=previous_case,after=next_case,retained_tail_per_slot=5*12)),
                r7="Trace the cold-boot origin or override of descriptor 7 +0x48c beyond image initialization and context restore. Trace provenance of the six words preceding short per-core base-curve arrays and characterize non-dyadic reciprocal rounding with a suitable Xtensa FPU oracle.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for k in ("smu","smu-study","mp5","mp5-study"):
        parser.add_argument("--"+k,required=True,type=Path)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--output",type=Path)
    group.add_argument("--check",type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("Original instruction verification requires assertions")
    smu,mp5 = args.smu.read_bytes(),args.mp5.read_bytes()
    sc = TOPOLOGY["instructions"](args.smu_study,smu,TOPOLOGY["SMU_SHA"])
    mc = TOPOLOGY["instructions"](args.mp5_study,mp5,TOPOLOGY["MP5_SHA"])
    result = investigate(smu,sc,mp5,mc,{"mp5":sha(args.mp5_study.read_bytes()),"smu":sha(args.smu_study.read_bytes())})
    output = (json.dumps(result,indent=2,allow_nan=False)+"\n").encode("utf-8")
    if args.check:
        assert output == args.check.read_bytes(), "Archived original-instruction evidence differs"
    else:
        args.output.write_bytes(output)
    print(f"{result['original_instruction_replays']} original scenarios across config restore, fuse prefixes and model rebuilds")


if __name__ == "__main__":
    main()
