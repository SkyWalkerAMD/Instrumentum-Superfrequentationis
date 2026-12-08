#!/usr/bin/env python3
"""Compare mixed WRX90E MBEC sessions and Windows clock/EC cutoffs with the public capture decoder."""

import argparse
import copy
from functools import lru_cache
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess

from unicorn import UC_HOOK_CODE


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
A = runpy.run_path(str(HERE / "replay-r6-wrx90-a.py"))
B = runpy.run_path(str(HERE / "replay-r6-wrx90-b.py"))
PE, PANEL, UI, WIDGETS = (B[k] for k in ("PE", "PANEL", "UI", "WIDGETS"))
CAPTURES = ROOT / "analysis/fixtures"
PROFILE = "tmc_peripherals_1405."


def require(condition, description):
    if not condition:
        raise ValueError(description)


def fixture(name):
    return json.loads((CAPTURES / name).read_bytes())


def firmware_capture(kind, values, mirror):
    src = fixture("r6-wrx90-indexed-writes-1405.json")
    src["inputs"]["ec_tmc"] = list(divmod(mirror, 256))
    src["inputs"]["tmc_peripherals_1405"] = {kind: values}
    return src


def timer_fields(cpu):
    return {key: f"0x{value:0{4 if key == 'counter' else 2}X}" for key, value in A["timer_state"](cpu).items()}


def channel(cpu):
    return dict(lower_word=cpu.word(A["LOWER"]), upper_word=cpu.word(A["UPPER"]),
                active_word=cpu.word(A["ACTIVE"]), queued_word=cpu.word(A["QUEUE"]),
                pending_mask=cpu.xram[A["MASK"]], service_flags=cpu.xram[A["FLAGS"]])


def channel_fields(cpu):
    return {k: f"0x{v:0{2 if k in ('pending_mask', 'service_flags') else 4}X}"
            for k, v in channel(cpu).items() if k not in ("lower_word", "upper_word")}


class Suite:
    def __init__(self):
        self.records = []

    def add(self, name, category, capture, expected, native=None, *, error=False, prefix=""):
        self.records.append((name, category, copy.deepcopy(capture), {prefix + k: v for k, v in expected.items()},
                             copy.deepcopy(native or {}), error))


def mixed_writes(image, suite, first):
    cpu = A["MbecReplay"](image)
    cpu.skipped.add(0xd867)
    cpu.xram[0xf801], cpu.xram[0xfb67] = first, 0xb7
    cpu.xram[0xf4d1] = 0x40
    cpu.xram[A["MASK"]], cpu.xram[A["FLAGS"]] = 0x20, 0x95
    seeds = {0x22: 0x017a, 0x24: 0x012c}
    for pos, val in [(A["ACTIVE"], 0x0150), (A["REQUEST"], 0x0195), (A["QUEUE"], 0x0171),
                     (A["LOWER"], 288), (A["UPPER"], 511)]:
        cpu.put(pos, val)
    for idx, val in seeds.items():
        cpu.put(0xf802 + 2 * idx, val)
    inputs = dict(index=first, fb67=0xb7, cache_word=seeds[first & 127], writes=[],
                  cache_words=[dict(index=k, word=v) for k, v in seeds.items() if k != first & 127], **channel(cpu))
    mirror = cpu.word(A["REQUEST"])
    # 0xa4 initially aliases the slot-5 *storage* without aliasing its handler.
    sequence = [(0x50, 0xfe), (0x53, 0x01), (0x54, 0x67), (0x50, 0x24), (0x54, 0x69),
                (0x53, 0xff), (0x54, 0xfe), (0x53, 0x01), (0x54, 0x50),
                (0x50, 0x22), (0x53, 0x02), (0x54, 0x09), (0x50, 0xa4),
                (0x54, 0x19), (0x50, 0x24), (0x54, 0x48)]
    cpu.transaction(0xff, 2)
    for i, (offset, value) in enumerate(sequence):
        previous = cpu.xram[0xf801]
        action = dict(offset=offset, byte=value)
        cpu.table_return = None
        if offset == 0x54 and previous < 0x24:
            # The independently rejected and non-boolean device callback use different original branches.
            if i % 2:
                action["table_return"] = 2
                cpu.table_return = 2
            else:
                action["peer_device_flags"] = 0x40
        inputs["writes"].append(action)
        cpu.transaction(offset, value)
        idx = cpu.transaction(0x50)
        word = (cpu.transaction(0x53) << 8) | cpu.transaction(0x54)
        cpu.transaction(0xff, 3)
        readback = (cpu.transaction(0x6e) << 8) | cpu.transaction(0x6f)
        cpu.transaction(0xff, 2)
        expected = dict(index=f"0x{idx:02X}", index_status=f"0x{cpu.xram[0xfb67]:02X}",
                        index_cache=f"0x{word:04X}", request_word=f"0x{readback:04X}", **channel_fields(cpu))
        suite.add(f"host-{first:02x}-{i}", "host_prefix", firmware_capture("host_writes", inputs, mirror),
                  expected, dict(offset=offset, byte=value, index=idx, page2_word=word, page3_request=readback),
                  prefix=PROFILE)
    # Reuse all the original RAM from that host session. The scheduled request may
    # match the old active word, overwrite an earlier target or fail its range check.
    for i, (gate, dirty, raw) in enumerate(((0x80, 0xf0, 0x150), (0, 0x18, 0x122),
                                            (0xa0, 0x18, 0xfffe), (0xc0, 0x11, 0x126))):
        before = channel(cpu)
        mirror = cpu.word(A["REQUEST"])
        inputs = dict(schedule_flags=gate, dirty_slot_byte=dirty, dirty_peer_byte=0x91,
                      peer_device_flags=0x40, raw=raw, cache_word=cpu.word(A["CACHE"]), **before)
        cpu.xram[0xfe38], cpu.xram[0xf4d2], cpu.xram[0xf8a5], cpu.xram[0xf8a2] = 1, gate, dirty, 0x91
        cpu.put(0xf8ee, raw)
        cpu.table_return = None
        cpu.run(0x84be, 0x8614)
        expected = dict(schedule_flags=f"0x{cpu.xram[0xf4d2]:02X}", dirty_slot_byte=f"0x{cpu.xram[0xf8a5]:02X}",
                        request_word=f"0x{cpu.word(A['REQUEST']):04X}", index_cache=f"0x{cpu.word(A['CACHE']):04X}",
                        **channel_fields(cpu))
        suite.add(f"scheduler-{first:02x}-{i}", "scheduled_prefix", firmware_capture("scheduled_index24", inputs, mirror),
                  expected, dict(source=raw, queued=cpu.word(A["QUEUE"]), active=cpu.word(A["ACTIVE"])), prefix=PROFILE)
        # Run the prior service on the original live RAM, with a fresh capture at its boundary.
        before = channel(cpu)
        source = firmware_capture("scheduled_index24", {}, cpu.word(A["REQUEST"]))
        del source["inputs"]["tmc_peripherals_1405"]
        source["inputs"]["tmc_firmware_1405"] = dict(slot5_service_calls=1, **before)
        cpu.run(0x2033)
        serviced = dict(active=f"0x{cpu.word(A['ACTIVE']):04X}", queued=f"0x{cpu.word(A['QUEUE']):04X}",
                        pending=f"0x{cpu.xram[A['MASK']]:02X}", flags=f"0x{cpu.xram[A['FLAGS']]:02X}")
        suite.add(f"service-{first:02x}-{i}", "service_prefix", source, serviced,
                  dict(active=cpu.word(A["ACTIVE"]), request=cpu.word(A["REQUEST"])), prefix="tmc_firmware_1405.")


def gpio_and_timer(image, suite, mode):
    cpu = A["MbecReplay"](image)
    cpu.skipped = set(A["STARTUP_STUBS"])
    initial = [0x5a ^ (17 * i) for i in range(8)]
    for address, value in zip(A["PORTS"], initial):
        cpu.xram[address] = value
    def pins():
        return [cpu.xram[address] for address in A["PORTS"]]
    def pin_fields():
        return {f"gpio_{addr:02X}": f"0x{cpu.xram[addr]:02X}" for addr in A["PORTS"]}
    start = dict(route="fallback", gpio_group=pins())
    cpu.run(0x0340, 0x03ed)
    suite.add(f"gpio-{mode}-fallback", "gpio_before_start", firmware_capture("gpio_init", start, 0x0140),
              pin_fields(), dict(group=pins()), prefix=PROFILE)
    cpu.put(A["ACTIVE"], 0x0150 if mode & 0x80 else 0x0143)
    cpu.put(A["REQUEST"], 0x0140)
    cpu.xram[0x1801] = mode
    A["set_timer"](cpu, 0x73, 0x48, 0x40, 0x81, 0x1234)
    start = dict(mode=mode, gpio_group=pins(), active_word=cpu.word(A["ACTIVE"]), **A["timer_state"](cpu))
    cpu.visited.clear()
    cpu.run(0x99e9, 0x9ac0)
    require(0xd01d not in cpu.visited, "explicit timer borrow unexpectedly reached in this startup projection")
    expected = dict(**timer_fields(cpu), **pin_fields(), startup_request=f"0x{cpu.word(A['REQUEST']):04X}",
                    startup_active=f"0x{cpu.word(A['ACTIVE']):04X}", startup_mode_after=f"0x{cpu.xram[0x1801]:02X}")
    suite.add(f"gpio-{mode}-startup", "startup_after_fallback", firmware_capture("startup", start, 0x0140),
              expected, dict(group=pins(), mode_after=cpu.xram[0x1801]), prefix=PROFILE)
    for i, counts in enumerate((0, 1, 0xffff, 0x09c5)):
        initial = A["timer_state"](cpu)
        values = dict(counts=counts, overflow_counter=None, **initial)
        cpu.direct[6], cpu.direct[7] = divmod(counts, 256)
        cpu.run(0xd01d, 0xd047)
        for _ in range(3):
            cpu.step()
            require(cpu.pc == 0xd047, "timer poll stopped without an injected TF0")
        suite.add(f"timer-{mode}-{i}-pending", "explicit_timer_borrow",
                  firmware_capture("timer_borrow", values, cpu.word(A["REQUEST"])),
                  dict(timer_poll="Awaiting TF0", **timer_fields(cpu)), dict(counts=counts, returned=False), prefix=PROFILE)
        values["overflow_counter"] = (0x2357 * (i + 1)) & 0xffff
        cpu.direct[0x8c], cpu.direct[0x8a] = divmod(values["overflow_counter"], 256)
        cpu.set_bit(0x8d, True)
        cpu.execute()
        suite.add(f"timer-{mode}-{i}-returned", "explicit_timer_borrow",
                  firmware_capture("timer_borrow", values, cpu.word(A["REQUEST"])),
                  dict(timer_poll="Returned", **timer_fields(cpu)),
                  dict(counts=counts, returned=True, counter=A["timer_state"](cpu)["counter"]), prefix=PROFILE)


class DownstreamClock(B["Panel"]):
    """Continue the live Qt slot through the first post-clock EC bank selection."""

    def __init__(self, pe, table, parse, number):
        super().__init__(pe, table, parse, number)
        for rva, size in [(0xce68ad, 0xd0), (0x4d75e0, 0x1b6), (0xce7442, 0x32)]:
            self.m.put(PE + rva, pe.read(PE + rva, size))
        self.m.put(UI + 0xf8, B["u64"](WIDGETS + 0xf8))
        self.m.put(UI + 0x158, B["u64"](WIDGETS + 0x158))
        self.m.hook(PE + 0x689c0, self.poll)
        self.m.hook(PE + 0x68e20, self.output_byte)
        # This independent final observation starts after the preceding refresh stages.
        self.m.hook(PE + 0x4d2d70, self.tail_read)
        target = 0x60500200
        self.m.put(PE + 0xf89690, B["u64"](target))
        self.m.hook(target, self.checkbox)
        self.stop_at = None
        for rva in (0xce68ad, 0xce697d, 0xce7474):
            self.cpu.hook_add(UC_HOOK_CODE, self.cutoff, begin=PE + rva, end=PE + rva)

    def cutoff(self, uc, pc, *_):
        if pc == self.stop_at:
            uc.emu_stop()

    def execute(self, case):
        self.stop_at = PE + 0xce68ad if case["action"] == "refresh" else None
        return super().execute(case)

    def external(self, uc, pc, size, user):
        if self.hooks[pc] == "text" and self.reg("RCX") == WIDGETS + 0xf8:
            out = self.reg("RDX")
            self.qt[out] = self.next_edit
            self.m.put(out, B["u64"](B["QDATA"]))
            self.m.put(B["QDATA"] + 4, struct.pack("<I", len(self.next_edit)))
            self.set("RAX", out)
        else:
            super().external(uc, pc, size, user)

    def poll(self, uc, *_):
        require(self.reg("ECX") == 0x66, "unexpected EC status port")
        busy = len(self.ports) == self.busy_phase
        if busy:
            self.polls += 1
        # Include nonzero status bits unrelated to IBF; leave the hardware in RAM.
        uc.mem_write(self.reg("RDX"), bytes((0xfd | (2 if busy else 0),)))
        self.set("EAX", 0)
        if busy and self.polls == 4:
            uc.emu_stop()

    def output_byte(self, _uc, *_):
        self.ports.append([self.reg("ECX"), self.reg("DL")])
        self.set("EAX", 0)

    def downstream(self, gate, next_edit, phase):
        self.next_edit, self.busy_phase, self.polls, self.ports = next_edit, phase, 0, []
        skip = not gate and not next_edit
        stop = PE + (0xce697d if skip else 0x4d2d70)
        self.stop_at = stop
        self.cpu.emu_start(PE + 0xce68ad, stop, count=5000)
        original = [[0x66, 0x81], [0x62, 0xff], [0x62, 4], [0x66, 0x81], [0x62, 2], [0x62, 0]]
        if skip:
            require(self.reg("RIP") == stop and not self.ports and not self.polls, "empty edit gate mismatch")
        elif phase == 6:
            require(self.reg("RIP") == stop and self.ports == original, "first downstream register not reached")
        else:
            require(self.ports == original[:phase] and self.polls == 4, "incorrect IBF suspension")
        after = self.cpu.mem_read(PANEL + 0x145, 1)[0]
        require(gate == after, "clock gate cleared before the final store")
        return dict(ui_f8_text=next_edit, held_phase=phase, input_buffer_busy_polls=self.polls,
                    ec_port_prefix=self.ports, gate_after_observation=after,
                    skip_first_ec_register=skip)

    def tail_read(self, uc, pc, *_):
        if pc == self.stop_at:
            uc.emu_stop()
            return
        require(self.reg("DL") == 0x5d and self.reg("R8B") == 2, "unexpected final EC read")
        self.set("AL", self.checkbox_byte)

    def checkbox(self, uc, *_):
        require(self.reg("RCX") == WIDGETS + 0x158 and self.reg("DL") == bool(self.checkbox_byte & 8),
                "original checked state")
        self.gate_at_widget = self.cpu.mem_read(PANEL + 0x145, 1)[0]
        if self.hold_widget:
            uc.emu_stop()

    def tail(self, byte, hold):
        self.checkbox_byte, self.hold_widget, self.gate_at_widget = byte, hold, None
        self.stop_at = PE + 0xce7474
        self.set("RDI", PANEL)
        self.set("RSI", PANEL + 0x138)
        self.set("RSP", B["STACK"] + 0xc00)
        self.cpu.emu_start(PE + 0xce7442, PE + 0xce7474, count=100)
        require(self.gate_at_widget is not None, "final widget not reached")
        gate = self.cpu.mem_read(PANEL + 0x145, 1)[0]
        require(gate == (self.gate_at_widget if hold else 0), "clear before the checkbox returned")
        return dict(final_reg_5d=byte, widget_returned=not hold, gate_at_final_widget=self.gate_at_widget,
                    gate_after_observation=gate)


def clock_capture(case, tail):
    apply = case["action"] == "apply"
    src = fixture("r6-wrx90-b-fch-apply.json" if apply else "r6-wrx90-b-fch-refresh.json")
    inputs = src["inputs"]
    inputs.update(edits={"d1_5": case["clk1"], "d1_6": case["clk0"]},
                  fch_readback=case["read_replies"], fch=case["initial_fch"])
    if apply:
        inputs["refused_mmio_writes"] = case["refused_writes"]
    else:
        inputs["refresh_clock_gate"] = case["refresh_clock_gate"]
        inputs["refresh_tail_reached"] = tail
    return src


def original_clocks(pe, elf_path, suite):
    parse = lru_cache(maxsize=None)(B["MANUAL"]["QtDouble"](elf_path))
    number = lru_cache(maxsize=None)(B["MANUAL"]["NUMBER"]["QtGeneralNumber"](elf_path))
    table, _ = B["MANUAL"]["clock_table"](pe, True)
    machine = DownstreamClock(pe, table, parse, number)
    pair = [dict(status=0x80000005, word=(51 << 4) | (14 << 25)),
            dict(status=0, word=(57 << 4) | (3 << 25))]
    reads = [pair, [dict(status=0), dict(status=0x80000000, word=(12 << 25))],
             [dict(status=1, word=(55 << 4)), dict(device=True, status=0)],
             [dict(device=True, status=0), dict(status=1)]]
    for n in range(18):
        gate = (0x81 + n if n < 15 else 0)
        case = dict(action="refresh", clk1=f"old {n}", clk0=f"hidden {n}", refresh_clock_gate=gate,
                    initial_fch={"08": 0x18, "10": 0x1a000351, "40": 0xab}, refused_writes=[],
                    read_replies=reads[n % len(reads)])
        original = machine.execute(case)["expected"]
        phase = n % 7
        # Truncate either a busy EC transfer or the final widget callback. The
        # late group executes from its own original ABI boundary with a captured reply.
        tail = False
        if n < 8 or n >= 15:
            later = machine.downstream(gate, "prior voltage" if n != 15 else "", phase)
        else:
            hold = n % 2 == 0
            later = machine.tail(8 if n & 2 else 0, hold)
            tail = not hold
        expected = {"d1_5": original["clk1_display"], "d1_6": original["clk0_display"],
                    "refresh_clock_gate": str(gate), "refresh_clock_gate_after": "0" if tail else None}
        expected.update(sample_fields(original))
        suite.add(f"pe-clock-{n}", "pe_refresh", clock_capture(case, tail), expected,
                  dict(**later, actual_sample_returns=original["sample_returns"], qt_setters=original["updated_controls"]))
        if n < 8:
            # A separate Apply is routed irrespective of the refresh byte. It may
            # already have completed eight register writes before either sample returns.
            case.update(action="apply", clk1=original["clk1_display"], refused_writes=[n, (n + 3) % 8],
                        read_replies=reads[(n + 1) % len(reads)][:n % 3])
            follow = machine.execute(case)["expected"]
            fields = {"d1_5": follow["clk1_display"], "d1_6": follow["clk0_display"]}
            fields.update(sample_fields(follow))
            for index, (_, value, accepted) in enumerate(follow["mmio_writes"]):
                fields[f"fch_write_{index}"] = (f"0x{value:08x}", "Accepted" if accepted else "Rejected")
            for offset, value in follow["final_fch"].items():
                fields[f"fch_{offset}"] = f"0x{value:08x}"
            if follow["pending_sample"] is not None:
                fields[("fch_read_index", "fch_read_fraction")[follow["pending_sample"]]] = "Awaiting reply"
            suite.add(f"pe-apply-after-{n}", "pe_apply", clock_capture(case, False), fields,
                      dict(writes=follow["mmio_writes"], pending=follow["pending_sample"], qt_setters=follow["updated_controls"]))
        elif tail:
            # Feed back the actual late store and the exact text displayed by the first pass.
            case.update(refresh_clock_gate=later["gate_after_observation"], clk1=original["clk1_display"],
                        read_replies=[dict(status=1, word=0), dict(status=1, word=0)])
            next_pass = machine.execute(case)["expected"]
            require(next_pass["read_count"] == 0 and not next_pass["updated_controls"], "second refresh sampled CLK1")
            suite.add(f"pe-second-refresh-{n}", "pe_next_refresh", clock_capture(case, False),
                      {"d1_5": next_pass["clk1_display"], "d1_6": next_pass["clk0_display"],
                       "refresh_clock_gate": "0", "fch_read_index": None, "fch_read_fraction": None},
                      dict(input_gate=0, sample_reads=next_pass["read_count"]))


def sample_fields(observation):
    result = {}
    for n, reply in enumerate(observation["sample_returns"]):
        status = f"status=0x{reply['status']:08x} "
        output = f"output=0x{reply['word']:08x}" if "word" in reply else "output untouched (zero)"
        word = reply.get("word", 0)
        decoded = (word >> 4) & 0x1ff if n == 0 else (word >> 25) & 0xf
        result[("fch_read_index", "fch_read_fraction")[n]] = (status + output, str(decoded))
    return result


def check_public(suite, probe):
    # All board switches and malformed captures share one decoder process.
    ordered = sorted(suite.records, key=lambda row: hashlib.sha256(row[0].encode()).digest())
    stream = "".join(json.dumps(item[2], separators=(",", ":")) + "\n" for item in ordered)
    child = subprocess.run([str(probe.resolve())], input=stream, text=True, capture_output=True,
                           check=True, timeout=90)
    lines = iter(child.stdout.splitlines())
    rows = []
    require(not child.stderr, child.stderr)
    for name, group, source, expected, original, rejected in ordered:
        error, panel, _, count = next(lines).split("\t")
        fields = {}
        for _ in range(int(count)):
            key, raw, shown, visible = next(lines).split("\t")
            fields[key] = (raw, shown, visible)
        require((int(error) != 0) == rejected, f"{name}: decoder {error} {panel}")
        if rejected:
            require(not fields, f"{name}: stale fields after rejection")
        else:
            require(panel == "tr5_mb2", f"{name}: {panel}")
            for key, value in expected.items():
                got = None
                if key in fields:
                    got = fields[key][:2] if isinstance(value, tuple) else fields[key][1]
                require(got == value, f"{name}, {key}: got {got!r}, expected {value!r}")
            if "d1_6" in expected:
                require(fields["d1_6"][2] == "0", f"{name}: CLK0 unexpectedly visible")
        rows.append(dict(case=name, category=group, expected_rejection=rejected, fields_checked=len(expected),
                         input_sha256=hashlib.sha256(json.dumps(source, sort_keys=True).encode()).hexdigest(),
                         original=original))
    require(next(lines, None) is None, "extra decoder output")
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("elf", "windows", "cap", "probe"):
        parser.add_argument("--" + key, type=Path, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    firmware = A["R4"]["firmware"](args.cap)[0]
    pe = B["Image"](args.windows, B["CORE"]["PE_SHA"])
    elf = B["Image"](args.elf, B["CORE"]["ELF_SHA"])
    suite = Suite()
    for first in (0x24, 0xa4, 0x22):
        mixed_writes(firmware, suite, first)
    for mode_byte in (0, 1, 0x80, 0x81, 0x82):
        gpio_and_timer(firmware, suite, mode_byte)
    original_clocks(pe, args.elf, suite)
    invalid = fixture("r6-wrx90-indexed-writes-1405.json")
    for i, name in enumerate(("Pro WS WRX90E-SAGE SE ", "Pro WS WRX90E-SAGE SE II", "TRX50")):
        invalid["dmi_product"] = name
        suite.add(f"exact-board-{i}", "input_rejection", invalid, {}, error=True)
    clock = fixture("r6-wrx90-b-fch-apply.json")
    clock["inputs"]["fch_readback"][0].update(device=True)
    suite.add("ambiguous-fch-source", "input_rejection", clock, {}, error=True)
    rows = check_public(suite, args.probe)
    counts = {}
    for item in rows:
        counts[item["category"]] = counts.get(item["category"], 0) + 1
    originals = len(rows) - counts["input_rejection"]
    addresses = {"mbec": (0x1e9b3, 0x1e696, 0x1ea08, 0x1ea1a, 0x1dca8, 0x1dcb5, 0xa776,
                          0xa7a5, 0x2033, 0x8603, 0x9a21, 0x039f, 0xd047, 0xd04d),
                 "windows": (0xce67c6, 0xce6813, 0xce68c2, 0xce68d4, 0xce690b, 0x4d7614, 0x4d7632,
                             0x4d76f2, 0xce691c, 0xce744a, 0xce7467, 0xce746d, 0x1e2de1, 0x1e2e12),
                 "elf": (0x14318f0, 0x1431e90)}
    sources = {}
    for kind, points in addresses.items():
        if kind == "mbec":
            sha = hashlib.sha256(firmware).hexdigest()
            get = lambda rva: firmware[rva:rva + 8]
        else:
            image = pe if kind == "windows" else elf
            sha = hashlib.sha256(image.data).hexdigest()
            base = PE if kind == "windows" else 0
            get = lambda rva: image.read(base + rva, 8)
        sources[kind] = dict(sha256=sha, windows=[dict(rva=hex(point), bytes=get(point).hex()) for point in points])
    report = dict(schema="octool.r6.wrx90.adversarial.v1", platform="WRX90E", hardware_accessed=False,
                  capsule_sha256=A["R4"]["CAP_SHA"], sources=sources,
                  reproducer="analysis/tools/check-r6-wrx90-adversarial.py --elf ORIGINAL_ELF --windows Tool.exe "
                             "--cap WRX90E_1405_CAP --probe R4_WORKSTATION_BOUNDARY_PROBE",
                  counts=dict(original_observations=originals, public_captures=len(rows), per_category=counts,
                              compared_fields=sum(row["fields_checked"] for row in rows)),
                  scope="One live MBEC per mixed host sequence, followed by its scheduled writes and direct service. "
                        "Each startup follows the fallback observed GPIO writes. The timer borrower is entered "
                        "explicitly. Each Windows refresh reaches the native FCH getter and Qt setter or bypasses "
                        "them via the original gate. Downstream traces run the original first banked writer with "
                        "simulated IBF status, or enter the independent last checkbox boundary with a supplied "
                        "reply. Original ELF QString::toDouble and QString::number supply Qt conversion in the "
                        "PE slot. Initial 0xa4 is an injected out-of-domain selector, not a successful host "
                        "selection. Intervening refresh fields and physical wiring, elapsed time and generation "
                        "of the supplied external timer overflow are unobserved.",
                  legacy_quirk=["wrx90e_tmc_index24_cached_without_acceptance", "wrx90e_tmc_timer_borrow_leaves_counter",
                                "tr5_mb2_fch_clk1_read_mixes_samples", "tr5_mb2_fch_clk1_ignores_read_status",
                                "wrx90e_tmc_init_equal_active_retains_request"],
                  rows=rows,
                  r7="Follow PE 0xce691c and later refresh stages through the remaining EC reads. Identify a "
                     "normal firmware caller of CODE 0xd01d and a documented slot-5 pin before assigning time or units.")
    data = (json.dumps(report, indent=2) + "\n").encode()
    if args.check:
        require(args.check.read_bytes() == data, "archived WRX90E adversarial report differs")
    if args.output:
        args.output.write_bytes(data)
    print(json.dumps(report["counts"]))


if __name__ == "__main__":
    main()
