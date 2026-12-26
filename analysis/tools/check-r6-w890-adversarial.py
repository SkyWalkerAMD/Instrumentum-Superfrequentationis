#!/usr/bin/env python3
"""Exercise mixed W890 constructor samples, EC retries and interleaved original windows offline."""
import argparse
from collections import Counter
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
A = runpy.run_path(str(HERE / "replay-r6-w890-a.py"))
B = runpy.run_path(str(HERE / "replay-r6-w890-b.py"))
BV = runpy.run_path(str(HERE / "check-r6-w890-rail-apply.py"))
F = ("vmin", "vmax", "loadline", "iout", "temp", "dvid")
KEYS = (("word", 0x2b), ("word", 0x24), ("block", 7), ("block", 1), ("block", 2), ("block", 5))
LABELS = ("label_9", "label_18")
MEMBERS = (0x30, 0x38, 0x40, 0x48)
REFERENCE = ROOT / "analysis/fixtures"
MODE_SAMPLES = ((0xf9, 0xf7, 0xf6, 0xf8), (0xf7, 0xf6, 0xf8, 0xf9),
                (0x04, 0xf8, 0x1c, 0x98), (0xf8, 0xf8, 0xf8, 0xf8))


def check(condition, detail):
    if not condition:
        raise ValueError(str(detail))


def digest(value):
    return hashlib.sha256(json.dumps(value, ensure_ascii=False, sort_keys=True,
                                     separators=(",", ":")).encode()).hexdigest()


def capture(action, inputs):
    return dict(schema=1, board="w890", pci_vendor=0x8086, gnr_sp=True, action=action, inputs=inputs)


def pair(raw, display=None):
    return [str(raw), str(raw if display is None else display)]


def register_values(data):
    return sorted([[addr, page, F[KEYS.index((kind, cmd))], value]
                   for (addr, page, kind, cmd), value in data.items()])


def archive(path):
    return json.loads(path.read_bytes())


def run_lengths(values):
    runs = []
    for value in values:
        if runs and runs[-1][0] == value:
            runs[-1][1] += 1
        else:
            runs.append([value, 1])
    return runs


class MixedConstructor(B["Constructor"]):
    """Run all four real ELF constructors; successive reads from the same register can differ."""
    def external(self, name):
        if int(name, 16) != 0x3a4180:
            return super().external(name)
        addr, cmd = self.reg("rdi"), self.reg("rsi")
        page = self.pages_selected[addr]
        expected_addr, expected_page, value = self.samples[len(self.observed)]
        check((addr, cmd, page) == (expected_addr, 0x20, expected_page), "constructor probe order")
        self.observed.append([addr, page, value])
        self.ret(value)


def constructors(bind, read, modes, derived):
    machine = MixedConstructor(bind, read, {})
    machine.samples, machine.observed = [], []
    for i, value in enumerate(modes):
        machine.samples.append((0x80, 0, value))
        if i:
            machine.samples.extend((0x6c, page, derived[(i - 1) * 2 + page]) for page in range(2))
    check(machine.run("dialog_bind")["outcome"] == "entered-refresh", "four original parents")
    check(len(machine.observed) == 10, "all ten independent VOUT_MODE reads")
    images = {}
    for i, member in enumerate(MEMBERS):
        obj = machine.u64(machine.u64(machine.output + member) + 8)
        image = bytes(machine.uc.mem_read(obj, 0x210 if i == 0 else 0x258))
        check(struct.unpack_from("<i", image, 0x1d4)[0] == (modes[i] & 31)-32, "stored base exponent")
        if i:
            expected = [(x & 31)-32 for x in derived[2*i-2:2*i]]
            check([struct.unpack_from("<i", image, off)[0] for off in (0x238, 0x244)] == expected,
                  "separate derived exponents")
        images[member] = image
    return images, machine.observed


class TwinReads(A["Refresh"]):
    """Supply distinct EC devices to the original two sequential getters."""
    def prepare(self, symbol):
        super().prepare(symbol)
        self.devices[0xac] = self.devices_input[1]["selected_page"]
        self.transfers = {}

    def hook(self, uc, pc, size, data):
        if pc == A["READER"]:
            self.transfer = None
            self.case["statuses"] = self.devices_input[self.rail + 1].get("statuses", [])
        super().hook(uc, pc, size, data)
        if pc in (A["BLOCK"], A["WORD"]) and self.transfer is not None:
            self.transfers[self.rail] = self.transfer

    def external(self, name):
        if int(name, 16) != 0x3a4770:
            return super().external(name)
        a, cmd, wanted = (self.reg(k) for k in ("rdi", "rsi", "rdx"))
        check((a, cmd, wanted, self.gate) == (self.address, 0, 1, 0), "pending page request")
        accepted = self.devices_input[self.rail]["select_accepted"]
        if accepted:
            self.devices[a] = wanted
        self.events.append(["select", a, wanted, accepted, self.devices[a]])
        self.ret()


def add_board(cases, code, read, objects, status, modes, tag, pattern, twist):
    first, ac = (0xa4 if status & 31 else 0xb0), 0xac
    silent = [0x1d] * 52
    retry = [0x2d] * 50 + [0x9e]
    plans = [
        (retry + [0xff], silent, False, False),
        (silent, retry + [0xe7], False, False),
        (retry + retry + [0x80], retry, False, False),
        ([0x81], silent, False, True),
        ([0x83], [0xef], True, False),
        ([], [0xff], False, False),
        (silent, [0], False, False),
        (retry + [0x9f], retry + [0xfb], False, True),
    ]
    fs, acs, word, late = plans[pattern]
    first_pages = [[0x31, 0xf1, 0x23, 0xf1], [0x32, 0x90, 0x61, 0xe8]]
    ac_pages = [[0x48, 0xd4, 0x15, 0x92], [0x49, 0x21, 0xbf, 0xea]]
    if pattern == 6:
        ac_pages = [row[:twist + 1] for row in ac_pages]
    if pattern == 3 and twist:
        ac_pages = [row[:3] for row in ac_pages]
    devices = []
    for i, (address, statuses, pages) in enumerate(((first, fs, first_pages), (ac, acs, ac_pages))):
        transport = "vector" if i == 1 and pattern == 3 else "registers"
        device = dict(address=address, selected_page=(twist+i) & 1, select_accepted=(pattern+i+twist) % 3 == 0,
                      transport=transport, pages=pages)
        if transport == "registers":
            device["statuses"] = statuses
        devices.append(device)
    prior = [f"{tag} first prior", f"{tag} AC prior"]
    inputs = dict(b4_probe_status=status, devices=devices, vout_modes=list(modes), prior_labels=prior,
                  counterfactual_word21=word, late_ocp_cut=late)
    row = A["input_row"](tag, probe_status=status, modes=modes, force_word21=word, late_ocp_cut=late,
                         first_boundary=devices[0]["transport"], ac_boundary=devices[1]["transport"],
                         first_pages=first_pages, ac_pages=ac_pages, initial_page=devices[0]["selected_page"])
    machine = TwinReads(code, read, objects, row)
    machine.devices_input = devices
    outcome = machine.run("w890_mb::refresh", instruction_limit=50000)["outcome"]
    check(len(machine.qt) == (19 if outcome == "returned" else 0), "board publication boundary")
    expected = {"outcome": pair(outcome), "qt_setters": pair(len(machine.qt)), "ec_gate": pair(machine.gate),
                "first_address": pair(first), "ac_address": pair(ac)}
    for i, mode in enumerate(modes):
        expected[f"vout_mode_{i}_format"] = pair(mode >> 5)
        expected[f"vout_mode_{i}_exponent"] = pair((mode & 31)-32)
    published = {A["UI"][off]: val for off, val in machine.qt if off in A["UI"]}
    for i, label in enumerate(LABELS):
        expected[label] = pair(published[label]) if label in published else pair("", prior[i])
    for i, chip in enumerate(devices):
        prefix = ("first_", "ac_")[i]
        if i in machine.transfers:
            t = machine.transfers[i]
            expected.update({prefix+k: pair(t[k]) for k in ("launches", "polls", "delays", "length_writes")})
            expected[prefix+"data_banks"] = pair(" ".join(map(str,t["data_banks"])))
        if i < len(machine.out_values):
            expected[prefix+"returned"] = pair(machine.out_values[i])
    if machine.range_error:
        expected["range_index"] = pair(machine.range_error["index"])
        expected["range_length"] = pair(machine.range_error["length"])
    cases.append(dict(name=tag, capture=capture("board-vcore2-refresh", inputs), panel="w890_mb",
                      pairs=expected, events=machine.events, tiles=None,
                      absent=[("first_", "ac_")[i]+"returned" for i in range(len(machine.out_values), 2)]))


def assert_board_events(fields, expected):
    result, address, current = [], None, None
    for control, raw, value, _ in fields:
        head, _, tail = control.partition("_")
        if head not in ("first", "ac"):
            continue
        if tail == "reader":
            address = int(value)
            result.append(["reader", address])
        elif tail in ("gate_start", "gate_stop"):
            result.append(["gate", int(value)])
        elif tail == "select":
            current = int(value)
            result.append(["select", address, 1, raw == "accepted", current])
        elif tail in ("cd_request", "cd_clear"):
            result.append(["write-cd", address, current, list(bytes.fromhex(value))])
        elif tail == "read":
            fresh_word = not result or result[-1][0] != "write-cd"
            result.append(["read-word" if fresh_word else "read-block", address, current, value])
    check(result == expected, ("board EC order", result, expected))


def cut_trace(seed, count, short):
    trace = deepcopy(B["baseline_trace"]())
    ordinal = 0
    for event in trace:
        if event["op"] == "read-block":
            group, sub = divmod(ordinal, 4)
            word = (0x81a3 + seed + 19*group, (seed+group) % 7, (seed+2*group) % 5,
                    0x2f + (11*seed + 23*group) % 192)[sub]
            event["bytes"] = [seed, ordinal, word & 255, word >> 8]
            # The read helper may supply extra bytes; the caller only consumes offsets two and three.
            if ordinal % 3 == 1:
                event["bytes"] += [0xa5, 0x5a]
            ordinal += 1
    if short is not None:
        block_no, length = short
        pos = [i for i, e in enumerate(trace) if e["op"] == "read-block"][block_no]
        trace[pos]["bytes"] = trace[pos]["bytes"][:length]
        count = pos+1
    return trace[:count]


def run_rail(cases, name, runner, rail, modes, derived, device, state, pe, original_pe, edits, combos, refused, trace):
    code, read, numbers, qt, images = runner
    button, _, _, _, member, _, read_addr = B["RAILS"][rail]
    addr = 0xa0 if rail == "vcore" else 0x80
    page = device["pages"][addr]
    before = register_values(device["data"])
    old_gate = device["gate"]
    m = B["Rail"](code, read, numbers, qt, images, rail, edits, combos, trace, device, refused)
    outcome = m.run(rail, instruction_limit=100000)["outcome"]
    check(m.notice == ["Write","Applied!"] and m.entered_refresh, name)
    pe_writes = B["pe_replay"](pe, rail, edits, combos, original_pe, numbers)
    check(pe_writes == [e[:4] for e in m.requests], ("PE/ELF writers", name))
    capture_rail = BV["capture"](dict(rail=rail, edits=edits, combos=combos,
                                       mode_reply_at_80=modes[MEMBERS.index(member)],
                                       initial_write_page=page, refused_apply_transfers=sorted(refused)))
    data = capture_rail["inputs"]
    data.pop("mode_reply_at_80")
    data.update(constructor_modes_at_80=list(modes), refresh_modes=[derived[i] for i in (0,1,2,4,5)],
                initial_registers=before, initial_gate=old_gate, refresh_trace=trace, prior_controls=dict(state))
    current = dict(state)
    current.update(data["edits"])
    current.update({k: str(v) for k,v in data["combos"].items()})
    published = []
    for logical, i, value in m.published:
        control = BV["control"](logical, i)
        published.append((control, str(value), i))
        current[control] = str(value)
    reached = {ctrl for ctrl, _, _ in published}
    retained = {key: value for key, value in current.items() if key not in reached}
    post_apply_gate = device["gate"]
    post_apply_page = device["pages"][addr]
    for e in trace[:m.count]:
        if e["op"] == "write-ecram":
            device["gate"] = e["value"]
        elif e["op"] == "write-byte" and e["command"] == 0:
            device["pages"][e["address"]] = e["value"]
    expected = {"rail_write_address": pair(addr), "rail_read_address": pair(read_addr),
                "rail_base_exponent": pair((modes[MEMBERS.index(member)] & 31)-32),
                "rail_published": pair(len(m.published)), "rail_apply_transfers": pair(len(m.requests)),
                "rail_refresh_transfers": pair(m.count), "rail_gate_after_apply": pair(post_apply_gate),
                "rail_final_page": pair(post_apply_page), "rail_gate_after_refresh": pair(device["gate"]),
                "rail_outcome": pair(outcome), button: pair("", "Applied!")}
    for field, value in B["r5"]["requested_words"](m.requests).items():
        expected["rail_write_"+field] = pair(value)
    cases.append(dict(name=name,capture=capture_rail,panel="w890_vrm_module",pairs=expected,
                      events=m.requests,tiles=published,retained=retained,registers=register_values(device["data"])))
    state.update(current)


def run_mc(cases, name, runner, code, row, mode, device, state, seed):
    _, read, numbers, qt, images = runner
    proven = B["r5"]
    mc = proven["mc"]
    fixture = archive(REFERENCE / "board-w890-vrm-mc-ec-refresh.json")["inputs"]
    data = fixture["ec_trace"]
    for i, op in enumerate(e for e in data["transactions"] if e["op"] == "read-block"):
        op["bytes"][2] = (seed+13*i) & 255
    pages = [[device["data"].get((0x80, p, k, cmd), 0) for k,cmd in KEYS] for p in (0,1)]
    before = deepcopy(pages)
    data["controller_exponents"] = [struct.unpack_from("<i",images[0x48],i)[0] for i in (0x238,0x244)]
    prior = device["pages"][0x80]
    edits = [str(600+seed), str(1100+seed), "1.40625"]
    choices = [[1,0,seed & 15,13],[3,1,6,seed & 15]]
    m = proven["Button"](code,read,qt,numbers,images[0x48],row,edits,choices,data,set())
    m.write_device_page = prior
    check(m.run("button"+str(row),instruction_limit=100000)["outcome"]=="mc-refreshed",name)
    initial_gate = device["gate"]
    for (p,kind,cmd), value in m.device_state.items():
        device["data"][(0x80,p,kind,cmd)] = value
        pages[p][KEYS.index((kind,cmd))] = value
    device["pages"][0x80],device["gate"] = m.write_device_page,2
    inputs = dict(row=row, edits={BV["control"]("mc"+str(row), i):v for i,v in enumerate(edits)},
                  combos={BV["control"]("mc"+str(row),3+i):v for i,v in enumerate(choices[row])},
                  base_0x80=dict(selected_page=prior,vout_exponent=(mode&31)-32,initial_gate=initial_gate,
                                 pages=before),refresh_0xac=fixture)
    expected={"mc_write_address":pair(128,"0x80"),"mc_refresh_address":pair(172,"0xac")}
    for p in (0,1):
        expected["mc_base_page_"+str(p)] = [",".join(map(str,pages[p])), None]
    for k,v in proven["requested_words"](m.requests).items():
        expected["mc_write_"+k]=[str(v),None]
    for rail,field,value in m.mc_writes:
        key = BV["control"]("mc"+str(mc.ROWS.index(rail)),mc.dual.LABELS.index(field))
        expected[key] = [str(value),None] if key.startswith("combo") else [None,str(value)]
        state[key] = str(value)
    cases.append(dict(name=name,capture=capture("vrm-mc-apply",inputs),panel="w890_vrm_module",
                      pairs=expected,events=None,tiles=None,registers=register_values(device["data"])))


def compare(cases, probe):
    stream = "".join(json.dumps(c["capture"],separators=(",",":"))+
                     ("\t"+json.dumps(c["overrides"]) if "overrides" in c else "")+"\n" for c in cases)
    p = subprocess.run([str(probe.resolve())],input=stream,text=True,capture_output=True,check=True,timeout=180)
    outputs = [json.loads(row) for row in p.stdout.splitlines()]
    check(len(outputs)==len(cases), "missing public observations")
    rows, kinds = [], Counter()
    for case, result in zip(cases,outputs,strict=True):
        name, panel = case["name"], case["panel"]
        if panel is None:
            check(result["error"] != 0,(name,"capture accepted"))
            kinds["expected_rejections"] += 1
        else:
            check(result["error"]==0 and result["panel"]==panel,(name, result["error"], result["panel"]))
            fields = result["fields"]
            by = {f[0]: f[1:3] for f in fields}
            for key,wanted in case["pairs"].items():
                check(key in by and all(s is None or s==v for s,v in zip(wanted,by[key],strict=True)),
                      (name,key,wanted,by.get(key)))
            for key in case.get("absent",()):
                check(key not in by,(name,"unexpected field",key))
            if panel=="w890_mb":
                assert_board_events(fields,case["events"])
            elif case.get("tiles") is not None:
                events = BV["ordered_writes"](by["rail_apply_trace"][0])
                check(events == case["events"],(name,"write trace"))
                check(sorted(BV["registers"](by["rail_registers"][0])) == case["registers"],(name,"stored registers"))
                qt = [(f,l) for f,l in zip(fields,result["labels"],strict=True) if f[0].startswith(("lineEdit","comboBox"))]
                published = [f for f,l in qt if l!="Retained control"]
                check(len(published)==len(case["tiles"]), (name,"publication count"))
                for field,(key,value,index) in zip(published,case["tiles"],strict=True):
                    check(field[0]==key and (field[2] if index<3 else field[1])==value,(name,key,value,field))
                    if index in (3,4) and int(value) >= (4 if index==3 else 2):
                        check(field[2]=="",(name,"invalid Qt model index must display empty",field))
                retained = {f[0]: f[2] for f,l in qt if l=="Retained control"}
                check(retained==case["retained"],(name,"retained controls",retained,case["retained"]))
            kinds["decoded"] += 1
        rows.append(dict(case=name, input_sha256=digest([case["capture"], case.get("overrides")]), panel=panel,
                         evidence_sha256=digest({k:v for k,v in case.items() if k not in ("capture","name")}),
                         public_fields=len(result["fields"]), assertions=len(case.get("pairs",{}))))
    return rows,kinds

def investigate(elf, windows, probe):
    w890 = B["w890"]
    read = w890.elf_reader(elf)
    pm = B["pm"]
    pe = pm["Image"](windows,pm["PE_SHA"])
    cases, counts = [], Counter()
    board_code = w890.instruction_fixture(read,A["FUNCTIONS"])
    board_bind = w890.instruction_fixture(read,A["probe"]["SPANS"])
    for status in (0x40,0xe1):
        for modes in ((0xf7,0xf9),(0x61,0x14)):
            board_objects, _ = A["construct"](board_bind,read,status,modes)
            counts["board_constructors"] += 1
            for i in range(8):
                for twist in (0,1):
                    tag = f"board-{status:02x}-{modes[0]:02x}-{i}-{twist}"
                    add_board(cases,board_code,read,board_objects,status,modes,tag,i,twist)
                    counts["elf_board_refresh"] += 1
    board_cases = list(cases)
    code, bind = (w890.instruction_fixture(read,x) for x in (B["SPANS"],B["BIND"]))
    numbers, formatter = B["r5"]["Numbers"](elf),w890.qt_module.QtGeneralNumber(elf)
    mc_code = w890.instruction_fixture(read,B["r5"]["SPANS"])
    pe_cache, construction_log = {}, []
    sequences = []
    for seed,modes in enumerate(MODE_SAMPLES):
        derived = [0x99-seed,0x98+seed,0x97+seed,0x96,0x98+seed,0x97-seed]
        images, observed = constructors(bind,read,modes,derived)
        construction_log.append(dict(base_modes=list(modes),read_order=observed))
        counts["mixed_elf_constructors"] += 1
        pe_images = {}
        for member, mode in zip(MEMBERS,modes,strict=True):
            if mode not in pe_cache:
                pe_cache[mode]=B["pe_controller_images"](pe,mode)
                counts["uniform_pe_constructors"] += 1
            pe_images[member]=pe_cache[mode][member]
        runner=(code,read,numbers,formatter,images)
        device=B["new_device"](seed%2)
        state={BV["control"](logical,i):f"previous-{logical}-{i}" for logical in B["READ_ORDER"] for i in range(7)}
        names=[]
        for step,rail in enumerate(("faon","ehv","mc0","fivra","vcore","mc1","faon","ehv")):
            name=f"chain-{seed}-{step}-{rail}"
            names.append(name)
            if rail in ("mc0","mc1"):
                run_mc(cases,name,runner,mc_code,int(rail[-1]),modes[3],device,state,seed+step)
                counts["elf_mc_buttons"]+=1
            else:
                edits=["500",str(1100+step*47),"1.25"] if step<2 else [str(733+17*step),"1599","-1"]
                combos=[(step+seed)%4,(step+seed)%2,(step+seed)&15,(15-step-seed)&15]
                refusals=[set(),{1,2,6},{1,5,10,14,19,24},{0,8,17,22,27}]
                refused=refusals[(seed+step)%4] if step else set()
                cut=(76,38,52,0,13,14,51,75)[(seed+step)%8]
                # Capture a complete baseline first; then alternate post-modal cuts and actual short vectors.
                if step==0:
                    cut=76
                short=(8+(step+seed)%13,(step+seed)%4) if step in (3,6) and seed%2==0 else None
                trace=cut_trace(step+seed+1,cut,short)
                run_rail(cases,name,runner,rail,modes,derived,device,state,pe,pe_images,edits,combos,refused,trace)
                if step in (1,4):
                    data=cases[-1]["capture"]["inputs"]
                    control=BV["control"](rail,0)
                    cases[-1]["overrides"]={control:data["edits"][control]}
                    data["edits"][control]="77"
                counts["elf_rail_buttons"]+=1
                counts["pe_rail_writers"]+=1
        sequences.append(names)

    # Same state can be imported again after a failure or an unrelated panel in the same process.
    # Each capture carries its hardware transcript and visible state explicitly.
    rails=[c for c in cases if c.get("tiles") is not None]
    interleaved=[]
    for i,base in enumerate((board_cases[6],rails[1],board_cases[17],rails[6])):
        variations=[]
        if base["panel"]=="w890_mb":
            for addr in (0x80,0xa8,0xb4):
                c=deepcopy(base["capture"])
                c["inputs"]["devices"][0]["address"]=addr
                variations.append(c)
            c=deepcopy(base["capture"])
            c["action"]="vrm-rail-apply"
            variations.append(c)
        else:
            for name, value in (("constructor_modes_at_80",[0xf9]*3),
                                ("mode_reply_at_80",0xf7),("rail","mc0")):
                c=deepcopy(base["capture"])
                c["inputs"][name]=value
                variations.append(c)
            c=deepcopy(base["capture"])
            c["inputs"]["refresh_trace"]=deepcopy(B["baseline_trace"]())
            next(t for t in c["inputs"]["refresh_trace"] if t.get("address")==0xa4)["address"]=0xb0
            variations.append(c)
        for j,invalid in enumerate(variations):
            interleaved.append(dict(name=f"refuse-{i}-{j}",panel=None,capture=invalid))
        repeat=dict(base)
        repeat["name"]=f"repeat-after-invalid-{i}"
        interleaved.append(repeat)
    # The original rail sequence carries state, even though board captures are interleaved here.
    final=[]
    for i in range(max(len(board_cases),len(cases)-len(board_cases))):
        if i<len(board_cases):
            final.append(board_cases[i])
        if i<len(cases)-len(board_cases):
            final.append(cases[len(board_cases)+i])
    final.extend(interleaved)
    rows, public=compare(final,probe)
    counts.update(public)
    counts["public_captures"]=len(final)
    counts["original_actions"]=sum(counts[k] for k in ("elf_board_refresh","elf_mc_buttons","elf_rail_buttons","pe_rail_writers"))
    counts["original_constructors"]=sum(counts[k] for k in ("board_constructors","mixed_elf_constructors","uniform_pe_constructors"))
    pe_read=lambda rva,n:pe.read(B["PE_BASE"]+rva,n)
    elf_sites=(0xa4a5a3,0xa4a5c1,0xa4a5df,0x3b41a2,0x3b41ae,0xa4b41c,0xa4b87c,0x3cc254,0x3a56a1,
               0x3a56a5,0x3cc3ef,0xa3e192,0xa3e1c2,0xa3e22a,0xa3e2ac,0xa3e3d1)
    pe_sites=(0xd6c252,0xd6c272,0xd6c292,0xd6c2b2,0x3f5193,0x254aa0,0x4450e0,0x44fe5f)
    summaries=[]
    for row in rails:
        summaries.append(dict(case=row["name"],rail=row["capture"]["inputs"]["rail"],
                              words={k.removeprefix("rail_write_"):v[0] for k,v in row["pairs"].items()
                                     if k.startswith("rail_write_") and k!="rail_write_address"},
                              vcore_vmin=next((val for key,val,i in row["tiles"] if key=="lineEdit"),None),
                              qt_setters=len(row["tiles"]),retained_widgets=len(row["retained"])))
    first_witness = rails[0]
    first_texts = {key: value for key, value, _ in first_witness["tiles"]}
    check(first_witness["pairs"]["rail_write_vmin"][0] == "256" and
          (first_texts["lineEdit"], first_texts["lineEdit_2"]) == ("500", "1000"),
          "one FAON button uses two independent original mode bytes")
    polling_witnesses = []
    for row in board_cases:
        if row["name"] not in ("board-40-f7-0-0", "board-40-f7-1-1", "board-40-f7-2-0",
                               "board-40-f7-3-1", "board-e1-61-4-0", "board-e1-61-7-1"):
            continue
        devices = row["capture"]["inputs"]["devices"]
        polling_witnesses.append(dict(
            case=row["name"], issued=row["events"], inputs=[
                dict(address=d["address"], initial_page=d["selected_page"], accepted=d["select_accepted"],
                     transport=d["transport"], status_run_lengths=run_lengths(d.get("statuses", [])))
                for d in devices],
            fields={name: value[1] for name,value in row["pairs"].items() if name in LABELS or
                    name in ("outcome","ec_gate","qt_setters") or name.endswith(
                        ("_returned","_launches","_polls","_delays","_data_banks"))}))
    return dict(schema="octool.r6.w890.adversarial.v1",platform="W890",hardware_accessed=False,
                sources=dict(elf=dict(sha256=w890.base.SOURCE_SHA,instructions=B["evidence"](read,elf_sites)),
                             pe=dict(sha256=pm["PE_SHA"],image_base=hex(B["PE_BASE"]),
                                     instructions=B["evidence"](pe_read,pe_sites))),
                counts=dict(counts),legacy_quirk=sorted(set(A["QUIRKS"])|{B["QUIRK"],B["MODE_QUIRK"],
                    "w890_mc_apply_writes_base_0x80_refreshes_0xac"}),
                four_parent_mode_reads=construction_log,shared_device_action_order=sequences,
                changing_constructor_witness=dict(
                    case=first_witness["name"], four_base_replies=list(MODE_SAMPLES[0]),
                    faon_edit="500", requested_vmin_word=256, vcore_word_replies=[64,128],
                    first_vcore_labels=["500","1000"]),
                two_device_polling_witnesses=polling_witnesses,
                rail_observations=summaries,cases=rows,
                scope="Actual ELF constructors accept a sequence of ten independent VOUT_MODE replies. "
                      "Four distinct Windows PE constructor images are composed from original uniform-mode runs "
                      "before each real PE button; that comparison ends at refresh entry. ELF refresh reaches Qt "
                      "setters, a short vector, or a captured EC boundary. Two low-level board readers receive "
                      "independent status transcripts. Unrelated motherboard getters and local hardware accesses "
                      "use simulated callbacks. The shared core receives the previous explicit page, registers and "
                      "controls for each action. Repeated captures and rejected inputs run in one process.",
                r7="Replay the Windows full refresh after independently changing the four constructor probes, "
                   "including which of the 42 controls receive a setter before a short response.")


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf",type=Path)
    parser.add_argument("--pe",type=Path,required=True)
    parser.add_argument("--probe",type=Path,required=True,help="r6-workstation-boundary-probe linked to octool_core")
    mode=parser.add_mutually_exclusive_group()
    mode.add_argument("--output",type=Path)
    mode.add_argument("--check",type=Path)
    args=parser.parse_args()
    if not __debug__:
        raise RuntimeError("Original instruction evidence requires Python assertions")
    result=investigate(args.elf,args.pe,args.probe)
    payload=(json.dumps(result,indent=2)+"\n").encode()
    if args.check and args.check.read_bytes()!=payload:
        raise ValueError("W890 adversarial archive differs from the rerun")
    if args.output:
        args.output.write_bytes(payload)
    counts=result["counts"]
    print(f"{counts['original_actions']} original actions, {counts['original_constructors']} constructors, "
          f"{counts['public_captures']} captures in one public process")


if __name__ == "__main__":
    main()
