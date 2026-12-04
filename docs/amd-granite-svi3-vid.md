# Granite SVI3 VID and reference identity: bounded evidence

The original SMU register response path can carry the documented SVI3 identity
and VID bytes through RSMU command `90h`. This adds a manufacturer-defined
candidate interpretation to the previously recovered byte transport. It does
not identify the controller installed on the ASUS board, bind a firmware channel
to a physical rail, or recover independent second-rail setting readback. The
product remains unchanged.

## Inputs and evidence boundary

The proof is
[`firmware-granite-svi3-vid.py`](../analysis/tools/firmware-granite-svi3-vid.py).
It verifies the complete SMU image SHA and every replayed instruction against
the retained Ghidra study before execution in the Python slice interpreter.

| Input | Identity |
| --- | --- |
| Granite SMU 98.84.0 body | SHA256 `5d7951d30fefea6c5f435ac219fe4879adb0d8f66727211e32af1ff89d6b7596` |
| Retained `smu/smu-study.json` used locally | SHA256 `b9e0f8988b389633b4591f2bf30192a367df9b90c9121e9dcc45b8f719b5a7f1` |
| Richtek RT3674FE DS-00, 5,307,002 bytes | SHA256 `3c3f9361f0d741e63d65ac674dcdeb7fc322ec924731aeec20e7b8f881ef986b` |

The manufacturer source is the
[RT3674FE datasheet](https://www.richtek.com/assets/product_file/RT3674FE/RT3674FE_DS-00.pdf).
Table 97 on printed page 111 identifies these read-only SVI3 fields:

| Register | Reference field |
| --- | --- |
| `01h[7:0]` | SVI3 revision, default `01h` |
| `02h[7:5]` | Type encoding; `000b` means Type 1 |
| `02h[4:0]` | Manufacturer code; `04h` means Richtek |
| `03h[7:0]` | Model code, default `01h` |
| `06h[0]`, `07h[7:0]` | VID bits 8 and 7:0 |

Table 98 on pages 113–116 assigns code zero to **OFF**. Nonzero codes use
`245 + 5 × code` millivolts. These are reference requested-VID encodings, not a
voltage measurement or a safe operating range. Other bits in `06h` are excluded.
The SVI3 register namespace is distinct from the datasheet's I2C register map.

The [ASUS board specification](https://www.asus.com/motherboards-components/motherboards/proart/proart-x870e-creator-wifi/)
lists Vcore, SOC and Misc power stages. That specification does not assign those
names to firmware channels or SVI addresses and does not identify this controller.

No local REA session or native firmware execution occurred. This proof reuses
retained original-byte evidence; it creates no new REA evidence ID. All MMIO
responses, configured register windows, locks and initial RAM descriptors are
explicit synthetic fixtures. The datasheet hash is checked by the portable
proof; PDF text extraction is not a runtime dependency.

## Original-byte composition

For mailbox slots 1 and 2, the initialized dispatch table selects descriptor
`0x7424` for command `90h`: handler `0x33054`, complete flags `0x206`. The dispatcher
slice ends at `0x13f9`; it does not execute the access gate, queue, scheduling or
indirect invocation. The descriptor fixture does not prove operating-system
access or current runtime permissions.

The proof separately composes the original read wrapper `0x33054`, argument
reader `0x15dc`, register transport `0x32bf8`, argument writer `0x1580`, and status
writer `0x14ec` through its store at `0x1538`. It stops the status helper at
`0x153a`; subsequent notification/bookkeeping is outside the proof. Register
response bits 15:8 reach argument 0, independently of the request's upper bytes.
Every composed read checks the register helper's complete expected MMIO-write
sequence and consumption of all scripted responses.

The original `0x32f10` helper reads register `02h` and returns bits 7:5. Across all
256 possible reply bytes on each of three configured channels, that result
matches the type field transported by command `90h`. Thus the earlier firmware
"mode" source is a **type encoding** under this reference contract; it is not a
rail number, a manufacturer code or an authenticated controller model.

The script records the five direct `0x32bf8` call sites found within the 1,796
functions in this retained study: `0x2747a`, `0x32eeb`, `0x32f17`, `0x32fb6`, and
`0x3306a`. Their contexts contain immediate register numbers `28h`, `09h`, `02h`,
`20h`, and a dynamic request respectively. This bounded inventory does not
recover a dedicated `06h`/`07h` pair helper and is not an exhaustive absence proof.

## What the synthetic sample can establish

A research-only decoder accepts three explicit identity bytes followed by
`06h`, `07h`, `06h`. It only interprets the candidate VID when the identity fields
equal the reference tuple `01 04 01` and the two sampled VID MSBs agree. All raw
bytes are preserved. A matching tuple is a reference-profile match, not unique
or authenticated controller identity. Identity bytes are also separate reads.

Two equal high-byte samples do not make the low-byte read atomic. For example,
synthetic whole-VID states `1 → 258 → 3` yield sample bytes `80 02 80`, assembled
as code 2, even though none of those three device states has code 2. Repeating
the same sample tuple cannot exclude `1 → 258 → 1` transitions either. These are
explicit model counterexamples, not claims about observed hardware timing or
the controller's undocumented latching behavior. Every result keeps
`atomic_snapshot_verified`, `voltage_measurement`, and
`independent_setting_readback_verified` false.

The register helper's polling loops have no recovered firmware timeout. The
fixtures complete them; a host timeout does not prove that firmware polling can
be cancelled. The per-read wrapper lock does not turn multiple register reads
into one atomic controller transaction.

## Reproduction and results

```sh
python analysis/tools/firmware-granite-svi3-vid.py \
  --smu build/firmware-input/smu-62-54-body.bin \
  --study build/dec2-rea-artifacts/rea-granite-study/smu/smu-study.json \
  --datasheet build/rail-register-source/RT3674FE_DS-00.pdf \
  --output build/granite-svi3-vid.json
```

The standard-library-only proof passes **73,324 bounded/reference cases**, with
**42,672 composed synthetic register reads**. These are different counts:

| Group | Cases | Scope |
| --- | ---: | --- |
| Dispatch selection | 2 | Initial descriptors for slots 1 and 2 |
| Type and reference identity | 1,536 | 768 original mode-helper cases and 768 reference-field mutations |
| VID transport | 6,144 | Both slots, three fixture channels, all 512 codes, two unrelated-bit patterns |
| Host decoder domain | 65,576 | 65,536 byte pairs plus 40 invalid inputs; no firmware transactions |
| Sample consistency | 66 | Stable, changed and repeated-ABA synthetic states |

The VID tests include seven independently transcribed source-table anchors.
A separate local PyMuPDF audit parsed and checked all 512 rows of printed pages
113–116, including binary/hex code agreement and OFF. Its report is
`build/rail-register-source/rt3674fe-table98-audit.json`, SHA256
`7931462f1e28f94e3235d42da4e74772b0dfe71a9608f057ad74a00b6a6511dc`.
This source audit is separate from the portable firmware proof.

The local main report is `build/granite-svi3-vid.json`, SHA256
`881e87a38eafa3fa0d8bd1f47be92f26b4cfd2b4e318a1a4ab00d9c4d0a1b638`.
The synthetic request/reply transcript SHA256 is
`b048a9bac343460bd72627b79ee2bf60386faa5453fa47a087bdf65192063d97`.
It is a fixture transcript hash, not a native execution trace or hardware log.

Independent second-rail readback still requires the actual controller contract,
channel/address-to-physical-rail binding, and a validated interpretation of
separate VID reads. Matching requested codes would additionally not establish
measured output voltage or physical acceptance of a setting. No write command,
hardware access, runtime API, GUI control or CLI control is added here.
