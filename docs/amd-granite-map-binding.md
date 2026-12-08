# Granite early core-status HOB and independent enablement masks

The [APOB descriptor follow-up](amd-granite-restoration-2026-12-02.md#apob-描述符和核心映射)
executes the separate selector fallback and publication path in the same
producer. It establishes the descriptor's directory source under synthetic
directory inputs. Binding core-status bits to APOB core identities remains
open.

The reference firmware reads the disabled-fuse byte and the enabled-core
register independently, then records a three-state result for each local core.
This supplies a concrete producer and consumer for a **core-status GUID HOB**.
An explicit PM version allows a projection into the reference storage layout.
PM-to-APOB, physical CCD, APIC and OS-CPU binding remain unverified.

The source remains ASUS ProArt X870E-CREATOR WIFI BIOS 2503. The user's
9950X3D is unavailable and its installed BIOS is unknown. Register values,
CPUID replies, the PEI services pointer and PHIT memory are synthetic inputs.
The producer, allocation wrapper and reference PEI allocator execute their
original instructions; this does not replay a complete firmware boot.

## Immutable IA32 inputs and address conventions

| Role | Capsule file GUID | Bytes | SHA-256 |
|---|---|---:|---|
| Early mask/HOB producer | `F3FDA9D8-4EE5-44D8-8E49-AFAA77B5FC51` | 33584 | `7464250e2d6f8e3268af5da403997d57c86485ef86b25a23bc2b4af6abc65f1f` |
| Core-status consumer | `C8F6D366-DDF1-4960-9D57-82F2655A1294` | 20736 | `c76d2ac61c511c113406297113d999f9cf7f1827c3b4413029907d5f7966ecb6` |
| PEI core / HOB allocator | `52C05B14-0B98-496C-BC3B-04B50211D680` | 27840 | `7530328588b4a385c8c75d500b59245badc9237c9020a574cc61dcbc8f850a58` |

These are **IA32 TE images**, machine `0x14c`, rather than the AMD64 PE
modules used by the earlier topology protocol. The producer image base is
`0x09ac6280`; its original section RVA minus stripped-file offset is `0x190`.
The consumer base is `0x09b07988` and its delta is `0x180`. The PEI core base
is `0x09a00164`, with delta `0x180`; its two extracted capsule copies have
the same original SHA-256. Addresses below are RVAs; add the relevant image
base for virtual addresses. Reading these
bytes as x86-64 incorrectly interprets IA32 INC instructions as prefixes.

The proof maps each original section at its TE virtual address and verifies
every executed instruction against those bytes. An analysis PE wrapper, if
used for REA/Ghidra discovery, is a derived analysis input and does not replace
any original TE identity. Claim IDs below are local research identifiers;
they are not invented REA Evidence IDs.

## GMB-01: a model/package-gated producer reads both masks

Entry `0x409` supplies CPUID leaf `0x80000001` through wrapper `0x4a21`.
Before initialization it requires `(EAX & 0x0fff0f00) == 0x00b40f00` and
`EBX[31:28] == 0`. Signature `0x00b40f40` with package nibble zero passes
the checked branch. This agrees with provider A's prior eligibility gate;
it does not prove installation or execution on the user's machine.

After other initialization and service calls, the accepted entry calls
`0x66d` at `0x520`. Those intervening initialization paths are not executed
by this experiment. The separate gate replay stops at `0x470` or `0x657`.

The complete `0x66d` body reads the following coordinates:

| Data | Coordinate | Used bits |
|---|---|---|
| Target presence | `0x5d3bc` | 23:22 |
| Disabled fuse word, target `t` | `0x304a03dc OR (t << 25)` | low byte and bit 8 |
| Control word, target `t` | `0x203c0030 OR (t << 23)` | inverse of bit 8 |
| Enabled-core word, target `t` | `0x203c003c OR (t << 23)` | low byte |

Only present targets receive the three target-specific reads. The target
loop is fixed to two entries. `0x997` calls `0x4789`, with PCI index coordinate
`(socket_byte << 20) OR 0xb8`. The actual `0x4917/0x492a` instructions use
the reference PCI window, read the previous index, select the requested
coordinate, read data at index `+4`, then restore the old index. This proof
uses in-memory PCI registers and permits index writes only, never data writes.

The disabled coordinate is the same one used by the earlier
[provider-A query](amd-granite-map-acquisition.md). The enabled coordinates
are `0x203c003c` and `0x20bc003c`, matching the checked
[SMU command-remap initializer](amd-granite-slot-binding.md). This is a
checked coordinate connection; the values are still independent inputs.

## GMB-02: complete GUID HOB layout and three-state construction

The producer requests a type-4 HOB of size `0x20c` (524 bytes), writes GUID
`0cdfa7da-0d0b-41f0-b98b-0f6359c0857f` at HOB `+8`, and copies exactly
`0x1f4` (500) bytes of zero-initialized local payload to HOB `+0x18`.
The **complete allocated HOB is `0x210` (528) bytes**, including four final
padding bytes. The request size is not the declared `HobLength`.

The original producer wrapper `0x8bf..0x8f8` obtains the PEI services pointer
through IDTR, forwards its type and length to service-table slot `+0x34`,
and returns the HOB header pointer written by that service. It does not
construct the header itself. The pinned PEI core's `PEI SERV` table at
`0x6700` contains `0x09a03423` at that slot, selecting allocator `0x32bf`.
The composed replay substitutes only the IDTR/PHIT environment and executes
the original wrapper and allocator through this original function pointer.
It does not prove which service pointer was installed on the user's system.

In the allocator, `0x32eb` computes `length + 7`, `0x32ee` masks with
`0xfff8`, and `0x332e` writes that aligned value to header `+2`.
`0x3334` clears the reserved DWORD. The allocator also creates the next
end-of-list HOB and updates PHIT's free-memory/end pointers. These stores
are checked in the original-byte replay. This agrees with the official
[PI CreateHob contract](https://uefi.org/specs/PI/1.8A/V1_Services_PEI.html#createhob),
which rounds allocation length to eight bytes and returns the new HOB header.
The [generic header definition](https://uefi.org/specs/PI/1.8A/V3_HOB_Code_Definitions.html#efi-hob-generic-header)
defines `HobLength` as the whole HOB length and requires its reserved DWORD
to be zero.

Neither the allocator nor this producer initializes HOB `+0x20c..+0x20f`.
The replay preloads nonzero patterns and forbids writes to these four bytes;
the patterns survive both allocation and payload construction. They are
padding with no decoded meaning and must not be required to contain zero.
The earlier 524-byte test envelope came from an allocator stub, not from
the original allocator. It is no longer accepted as a complete HOB.

| Payload offset | Encoding and recovered meaning |
|---|---|
| `+0x00` | DWORD target count, fixed 2 |
| `+0x04` | DWORD local core count per target, fixed 8 |
| `+0x08` | DWORD OR of bit 8 from present targets' fuse words, 0 or 1 |
| `+0x0c` | DWORD two-bit presence mask |
| `+0x10 + 4*t` | DWORD containing disabled-fuse low byte |
| `+0x40 + 4*t` | DWORD containing enabled-register low byte |
| `+0x70` | DWORD OR of inverse control-word bit 8 across present targets |
| `+0x74 + 4*(8*t+c)` | DWORD state, for target `t=0..1`, core bit `c=0..7` |

There is storage for twelve target masks and twelve groups of eight states,
but this producer writes only the first two. The other ten targets' mask and
state spaces remain zero from initialization. They are unused storage, not
ten additional detected targets.

For each present target the original branches assign:

| Fuse bit | Enabled bit | State |
|---:|---:|---:|
| 1 | either | 0: excluded by fuse mask |
| 0 | 1 | 1: enabled by register |
| 0 | 0 | 2: not enabled by register |

For an absent target the producer instead writes disabled mask `0xff`,
enabled mask zero and eight zero states. These are absence fill values,
not observations that eight physical cores are fuse-disabled. Consumers of
the imported record must preserve the separate presence flag.

Independent masks matter. With disabled byte zero and enabled byte zero,
the producer records eight state-2 positions; replacing the enabled byte
with the complement of the disabled byte would falsely yield eight state-1
positions. A set bit in both masks yields state zero, retaining fuse priority.
Synthetic overlap cases establish branch behavior, not a claim that a target
machine actually has contradictory register contents.

## Reference PM storage projection

Choose the corresponding PM version next to **Open firmware core status** in
the GUI, or run the CLI with an explicit version.

```sh
octool-cli amd-core-status-decode --file capture.hob --pm-version 0x620105
```

`0x620105` requires one present target and `0x620205` requires two. In a
single-target HOB where only firmware target 1 is present, that target
occupies reference PM CCD slot 0 and its eight local core bits occupy PM core
slots 0–7. With both targets present, target 0 occupies slots 0–7 and target 1
occupies slots 8–15. Disabled or inactive core bits retain their storage
positions. An incompatible version or presence count returns an error.

The composed replay feeds common synthetic register inputs into the actual PEI
HOB producer, SMU fuse extraction and initializer, and startup packet slice.
Across 400 cases and 400 packets, storage rank followed the presence bits.
The MP5 scatter also placed all eight local core positions at each of the
four tested target/slot pairs across the single- and dual-target layouts.
Two counterexamples hold the entire HOB and PM storage layout constant while
changing command ranks via a mask bit above bit 7 or changing SMT via bit 10.
The projection uses the imported HOB. Capture origin, same-boot applicability,
current enablement and physical identities remain unverified.

### Compare a HOB with a raw PM file

In the firmware core-status panel, select a PM version and a core row, then open
the HOB and its comparison PM file. The equivalent CLI command accepts a raw
PM table. Rows are numbered 0 through 17 and row 0 is the default.

```sh
octool-cli amd-core-status-decode --file analysis/fixtures/granite-hob-pm-target1.hob \
  --pm-version 0x620105 --pm-file analysis/fixtures/granite-hob-pm-target1.pm --pm-row 2
```

The HOB supplies the firmware target, local-core state and presence mask.
The PEI consumer at RVA `0x2100` skips an absent target. For a present target
it prints `CCD%d :` with the original target index. Its cell tokens for states
0, 1 and 2 are respectively `" x "`, `" 1 "` and `" 0 "`. The increment at
`0x2151` includes both states 1 and 2. RVA `0x21b4` stores their sum across
the displayed targets. Each target's contribution can be reconstructed from
its visible states. A present target containing eight state-2 cells therefore
contributes eight with a runtime-enabled mask of zero.

The independent PM input supplies a raw little-endian 32-bit word. For the
selected row its byte offset is `0x4b4 + 4 * (row * 8 * width + storage_slot)`.
Version `0x620105` uses 1,828 bytes and one target. Version `0x620205` uses
2,452 bytes and two targets. Every present target occupies eight slots in
ascending local-core order, including cells with state 0 or 2. A missing HOB
target has no projected slot. Zero, negative zero, NaN bit patterns and
duplicate words are retained at their respective offsets. The two files
cannot establish capture identity, same-boot provenance or a physical core.

| Synthetic original-instruction fixture, PM row 2 | PEI state | Consumer sum | PM core slot | Byte offset | Raw word |
|---|---:|---:|---:|---:|---:|
| Single-target table, target 1 / local 7 | 1 | 7 | 7 | `0x510` | `0x425b8000` |
| Dual-target table, target 0 / local 7 | 2 | 12 | 7 | `0x550` | `0x41b70000` |
| Dual-target table, target 1 / local 7 | 0 | 12 | 15 | `0x570` | `0x425b8000` |

An explicit HOB list can supply the same comparison. The reference consumer
looks up the first matching GUID through RVA `0x434a`. The example below
selects the single-target record at byte `0x250` ahead of a second matching
GUID containing both targets. The importer bounds its scan to 1 MiB, checks
each traversed record length and validates the complete first matching
record. A malformed first match fails. A valid end marker before any match
reports a missing record. Data following a selected record plays no part in
the lookup. The UI and CLI keep the 528-byte single-record format available.

```sh
octool-cli amd-core-status-decode --hob-list analysis/fixtures/granite-hob-pm-target1.hoblist \
  --pm-version 0x620105 --pm-file analysis/fixtures/granite-hob-pm-target1.pm --pm-row 2
```

The fixtures use synthetic register and telemetry values. The original PEI,
SMU and MP5 instructions act on modeled memory. Their sample hashes and
per-cell reference results come from the [consumer and PM replay](../analysis/tools/firmware-granite-hob-pm-r3-consumer.py).

```sh
PYTHONPATH=build/firmware-tools/python python3 analysis/tools/firmware-granite-hob-pm-slots.py \
  --producer build/firmware-input/uefi-granite-core-status-producer.bin \
  --consumer build/firmware-input/uefi-granite-core-status-consumer.bin \
  --allocator build/firmware-input/uefi-granite-core-status-allocator.bin \
  --smu build/firmware-input/smu-62-54-body.bin \
  --smu-study build/firmware-evidence/smu/smu-study.json \
  --mp5 build/firmware-input/mp5-62-54-body.bin \
  --mp5-study build/firmware-evidence/mp5/smu-study.json \
  --output build/firmware-evidence/granite-hob-pm-slots.json
```

## GMB-03: a separate consumer uses this exact HOB

Consumer `0x1f7b` locates the same GUID through `0x434a`. The experiment
replays the original consumer through `0x20ee`, supplying a synthetic HOB
lookup and IDTR/services pointer. It copies the two target/core limits,
presence and each present target's three-state cells into its own record.
It caps this branch at two targets and eight cores. Absent targets' output
core-state bytes are left untouched by this slice.

Subsequent original code at `0x2144..0x218b` chooses printable tokens for the
three states: state 0 uses `" x "`, state 1 uses `" 1 "` and state 2 uses
`" 0 "`, alongside `"CCD%d :"`. These literal strings and branch sites are
static byte evidence; the formatting/service paths are outside this replay.
The module contains AOD setup labels. Neither that label nor `CCD%d` supplies
a physical numbering contract. This is not the earlier group-3/type-3 APOB
record, which has a different producer and layout.

The prior 64-bit topology consumer's `0x1655..0x16ed` also interprets
provider A's selected low byte as disabled positions, calculating
`popcount(active_targets) * (8-popcount(selected_byte))`. It reuses one
selected byte for all targets. That prior slice is corroborating consumer
evidence, not a source of per-target enabled masks or physical identities.

## Why this HOB is insufficient for a live binding

The SMU mapper stores the enabled word's **low sixteen bits** and lets bits
8..15 affect whether a target occupies a compact command rank. This HOB
retains only the low eight bits. A synthetic register word `0x100` becomes
zero in the HOB even though the SMU mapper treats its low sixteen bits as
nonzero. The HOB therefore cannot reconstruct all mapper inputs.

The HOB's control flag uses **bit 8** and is aggregated across present
targets. The mapper reads **bit 10** from the first active target for its
SMT decision. Neither aggregation is a substitute for that input. No flag
in this HOB is promoted to a verified SMT value.

An imported HOB can consequently explain recorded fuse exclusion, enabled
register bits and three-state consistency. It cannot authenticate its own
origin, select a runtime provider, identify physical cores, or join PM slots
to APOB, APIC or OS CPU IDs. No native HOB extraction or register collection
is added by this study.

## Strict offline import contract

The single-record decoder accepts only a complete 528-byte GUID HOB. It checks
type 4, declared length 528, the exact GUID, target/core counts 2/8,
presence bits 0/1 only, low-byte masks, flags 0/1, exact three-state
consistency and zero unused target storage inside the 500-byte payload.
The common-header reserved DWORD must be zero, as the original allocator
writes it. The final four alignment bytes are ignored, including nonzero
values; they are outside that payload. A 524-byte file, a declared length
of 524, or trailing bytes beyond the complete 528-byte HOB are rejected.
With no present target, both aggregate flags must also be zero; neither
target loop ran. With a present target the two flags remain independent.

Mask overlaps are diagnostic information and remain visible. They do not
justify deleting raw bits or guessing a physical target. All provenance,
live capture, runtime provider and PM/physical/APIC/OS-binding trust flags
remain false. Invalid records publish no target table. Loading a record
must not prepare any tuning command or overwrite a verified live identity.

## Reproduction

```sh
python3 analysis/tools/firmware-granite-map-binding.py \
  --producer build/firmware-input/uefi-granite-core-status-producer.bin \
  --consumer build/firmware-input/uefi-granite-core-status-consumer.bin \
  --allocator build/firmware-input/uefi-granite-core-status-allocator.bin \
  --output build/firmware-evidence/granite-map-binding.json \
  --example-hob build/firmware-evidence/granite-core-status-example.hob \
  --vectors build/firmware-evidence/granite-core-status-vectors.h
```

The input filenames above designate the **original TE files**. Dependencies
are pinned Unicorn 2.1.4; only standard-library parsing is used for TE mapping.
The default run includes 5,384 producer cases, each calling the original
allocator, 5,380 composed consumer slices, and 8,256 CPU-gate cases. Thirteen
additional allocator-only cases check length rounding, exact available
space, allocation failure and the upper length boundary. It varies every
disabled-byte encoding, independent
enabled-bit bases, present/absent targets, high bits, both control bits and
allocation failures. Original instruction counts, data/index read counts,
gate acceptance, trace hashes and four independently generated C++ oracle
vectors are retained in the JSON report. The report distinguishes
`request_bytes=524`, `allocated_bytes=528`, `payload_bytes=500`, and
`padding_bytes=4`. The four vectors include distinct zero/nonzero padding
patterns, all written by original producer/allocator instructions except
the deliberately unchanged padding. All cases remain bounded synthetic
execution; HOB lookup and the surrounding PEI memory environment are fixtures.
