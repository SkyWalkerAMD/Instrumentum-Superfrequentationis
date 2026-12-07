# Granite Curve Shaper stored offsets and downstream interpolation

The product reads saved offsets and supports a guarded, whole-table-verified
[saved-offset write](amd-granite-shaper-write.md). This does not establish
downstream application or physical behavior. Scope is ASUS ProArt
X870E-CREATOR WIFI BIOS 2503, SMU/MP5 98.84.0. The user's 9950X3D is unavailable
and its installed BIOS is unknown. No transport, fuse or physical behavior was
observed on that machine.

## Retained evidence and identity

The original instructions come from the retained REA/Ghidra workflow artifact
`rea-granite-study`, run `42432173976`, artifact `13598640780`, archive SHA-256
`9a06b1d89da37c67d8327457a33ecffdf3e5a6543ceba84da8eef5d4237e69d9`.
Function exports are under `build/granite-study-42432173976/{smu,mp5}`.
Those exports do not contain individual REA Evidence IDs for these Xtensa
functions; the stable identifiers below are local claim IDs, not invented
REA Evidence IDs. Xtensa functions are identified here by component, address
and checked raw bytes. The separate UEFI REA records do not supply Xtensa
function evidence IDs.

| Input | SHA-256 |
|---|---|
| SMU body | `5d7951d30fefea6c5f435ac219fe4879adb0d8f66727211e32af1ff89d6b7596` |
| MP5 body | `fb5d96c17b909cc4f681523ccc931796e27c7457ba5ad637a3d4fce1c78ce556` |

[`firmware-granite-curve-shaper.py`](../analysis/tools/firmware-granite-curve-shaper.py) checks every exported instruction against
these body bytes before running bounded synthetic slices. It uses the existing
limited interpreter, not a full Xtensa/FPU emulator. Fuse replies, mailboxes,
transport completions and reciprocal results are explicit fixtures. A synthetic
result is not hardware acceptance.

## CS-01: five-word getter returns saved runtime offsets

RSMU table `0x6fa4`, selector `0x84`, flags `6`, resolves to `0x2ac14`.
The instruction loops copy 15 bytes from `0x13993..0x139a1` into five words:

`word[tier] = tier | byte[3*tier] << 8 | byte[3*tier+1] << 16 | byte[3*tier+2] << 24`

Here `tier=0..4`. `0x15ac` writes mailbox arguments 0..4, while argument 5 is
untouched. The handler acknowledges `1`; it has no capability or OC-mode query.
It neither clamps nor adds a baseline during reads. These are saved runtime
offsets in the SMU, not reads from MP5, a VRM or an applied-voltage sensor.
Before the apply helper has normalized them, the stored bytes can represent
any signed8 value. A reader must preserve all `-128..127` values.

## CS-02: one-tier write normalizes and forwards the entire table

RSMU `0xa6`, flags `6`, resolves to `0x2abcc`. It extracts the low seven bits
of argument 0 as tier, rejects tiers >=5, and requires `0x2c910(2)` permission.
The permission is the same fuse/platform capability exposed by `0x6f` bit 2.
The handler itself has no manual-OC check. Rejection acknowledges `0xff`.
Argument bit 7 is ignored here; it is not a deferred-commit flag.

On acceptance, the handler overwrites exactly three saved bytes for the
selected tier, then calls `0x2ab74`. That helper:

1. Interprets **all 15** saved bytes as signed8 and clamps each to `-50..30`.
2. Stores those clamped bytes back, including tiers not selected by the user.
3. Adds the corresponding signed8 baseline at `0x13984..0x13992`.
4. Packs each sum back into one byte, discarding carry/sign extension.
5. Broadcasts five MP5 `0x47` packets, then a sixth packet `0x00000080`.

For example, an unselected saved value `31` changes to `30`; `-51` changes to
`-50`. A synthetic baseline `127` plus runtime offset `30` is packed as `0x9d`
and interpreted downstream as `-99`. The baseline's actual target values,
provenance and effective bounds remain unresolved. An offset getter alone
does not reveal or validate those baseline values.

The broadcast helper `0x1d760` is already checked by the all-core CO study:
it uses target mask `0x6816`, not neighboring `0x6814`, and treats any nonzero
completion as finished. A failed nonzero downstream status is not propagated
as a failed host acknowledgement. Therefore host ACK and matching saved
offsets cannot establish a successful MP5/device application.

## CS-03: MP5 storage is a 3-by-5 float matrix

MP5 table `0x13298`, message `0x47`, flags `2`, resolves to `0x2a048`.
For packets with bit 7 clear, three packed signed8 values are converted exactly
to binary32 and stored at:

`0x19bd4 + 4*tier + 20*column`, with `tier=0..4`, `column=0..2`.

Only those three cells change on that packet. This handler does not range-check
the tier; the host-facing handler is the demonstrated range gate. It must not
be offered as an unrestricted raw MP5 writer.

Bit 7 set instead calls `0x29b14` followed by `0x29f9c` and acknowledges through
`0x2e834`. The input's remaining bits do not select individual cells on that
branch. The proof models those commit calls as boundaries during the packet
tests and separately executes the relevant `0x29b14` construction slices below.
Full `0x29f9c` per-core cache rebuild and physical effects remain outside this
proof's execution coverage.

## CS-04: five frequency anchors and three temperature anchors

The beginning of `0x29b14` reads signed8 fuse values at `0x267d`, `0x2685`,
`0x268d` and stores three float anchors at `0x19b34 + 4*column`.
The loop at `0x29bd9..0x29c57` reads five 6-bit fuse values at
`0x25c9 + 6*tier` and multiplies each by binary32 `0.1`, storing frequency
coordinates at `0x19b48 + 4*tier`.

The same loop constructs each adjustment value from a signed10 fuse plus the
signed8 combined baseline/runtime count saved by message `0x47`. The three
signed10 fuse rows start at `0x25e7`, `0x2619`, `0x264b`, with a 10-bit step per
tier. Result matrix addresses are `0x19b5c + 20*column + 4*tier`.
No volts/millivolts conversion is present on these input/storage paths.

The names and order are corroborated by pinned primary implementation sources:
[Zen4Settings](https://github.com/irusanov/ZenStates-Core/blob/869b7e82572337e5a673e92230edc92bddf0e44b/Hardware/Smu/Settings/Zen4Settings.cs)
names the five frequency tiers minimum/low/medium/high/maximum;
[SetCurveShaperMargin](https://github.com/irusanov/ZenStates-Core/blob/869b7e82572337e5a673e92230edc92bddf0e44b/Hardware/Smu/Commands/SetCurveShaperMargin.cs)
packs the low/medium/high margins and applies `-50..30` input bounds;
[GetCurveShaperMargin](https://github.com/irusanov/ZenStates-Core/blob/869b7e82572337e5a673e92230edc92bddf0e44b/Hardware/Smu/Commands/GetCurveShaperMargin.cs)
uses the getter. These sources agree with the retained bytes but are not proof
that a different SMU version uses the same protocol. Their bit-7 setter choice
does not alter this exact SMU handler's ignored-bit behavior.

AMD's [Curve Shaper guide](https://docs.amd.com/r/en-US/68886-ryzen-master-user-guide/Curve-Shaper)
describes temperature/frequency bands, and ASUS's
[X870E BIOS manual](https://dlcdnets.asus.com/pub/ASUS/mb/13MANUAL/E25062_ROG_X870E_Series_BIOS_Manual_EM_WEB.pdf?model=ROG+CROSSHAIR+X870E+HERO)
describes overlapping bands and count magnitudes. The latter is a different
ASUS board family; it supports terminology, not this board's target acceptance.
The actual fuse values are unavailable. Fixed claims such as a particular GHz
threshold or `-5/50/90` temperature anchors are therefore not justified here.

## CS-05: adjacent points interpolate and can extrapolate

The decompiled pseudocode for `0x297a0` is empty, despite its 86 original
instructions. Replaying those instructions is essential. They interpolate
across the frequency anchors, then across two adjacent temperature anchors,
and add a separate per-core base-curve term. The test neutralizes that separate
term rather than pretending to have reconstructed every electrical model.

The exact dyadic fixtures show that a frequency below the first anchor uses
its value, while a frequency above the last anchor extrapolates the final
segment. Temperatures outside the first/last anchor likewise extrapolate.
These are overlapping interpolation controls, not 15 isolated switches.
Tests use exact dyadic reciprocal results at `0x327b0`; they do not emulate
the processor's approximation algorithm, rounding flags or exceptional values.

## Original OCTool reference and implementation decision

ASCII and UTF-16LE string scans found existing Curve Optimizer and Boost Curve
names, but no Curve Shaper or tier/margin terminology in the two supplied
original binaries:

| Original input | SHA-256 |
|---|---|
| Linux `build/input-audit/octool` | `44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10` |
| Windows `Tool.exe` | `04a6a6043b9b653737a3e7030ded0cd3f67289575f6959ef8096b0b1a2a1c609` |

Linux's symbol table includes `AMD_PBO::set_curve_opt`, `get_co`, `set_fmax`
and `set_core01_rails`; matching the word `shaper` returned font-shaping code.
This limited negative result does not prove the original lacks the feature,
and a new implementation must not be counted as an exact original UI recovery
without a corresponding original call path.

The shared core provides an exact-version **saved Curve Shaper offset table**,
labelled in counts with its SMU-storage provenance. GUI and CLI use
the same decoder. The reader validates low-byte tier tags `0..4`, retains all
signed8 counts, and ignores the unused sixth word. The sequence
`02/6f/84/6f/02` brackets the read with complete capability and exact-version
comparisons. A capability or OC-state change invalidates the read; a stable
missing bit 2 or active OC mode does not prevent this read-only query because
the getter does not check either. CPU/PCI target checks remain required.
Reading saved offsets does not imply physical application or matching BIOS
baseline. The raw five words remain available alongside the decoded counts.

The [typed writer](amd-granite-shaper-write.md) checks all fifteen old counts,
all five expected words and the full capability word against two fresh reads.
It requires bit 2 and manual OC off, then sends at most one A6h setting with
bit 7 clear and validates the complete saved table. A no-op sends no setting.
Readback reports only saved offsets; hidden baselines, interpolation and
downstream application remain unknown. External writers can race these checks.
The product never exposes raw MP5 `0x47` writes or silently retries a failure.

## Offline configuration preview

The initial MP1 mailbox 0 table maps selector `0x10` to `0x1f9a4`. The
buffer-ready path passes `0x134c4` and length `0x594` to `0x3b418`. This
function places the mapped source pointer and the local configuration address
in a transfer descriptor. Relative to `0x134c4`, the 15 baseline bytes begin
at `0x4c0` and the 15 saved bytes begin at `0x4cf`. The bytes in the pinned
image are all zero. Actual runtime contents depend on the transferred payload.

The configuration replay executes the handler prefix and original descriptor
builder before running the original clamp and packing loop. It checks 150
full payloads, covering all 15 positions with signed boundary values, and
one unavailable-buffer case. Buffer mapping, DMA, completion and downstream
packet delivery are fixtures. The separate callback replay below follows
post-transfer initialization. In ASUS ProArt X870E-CREATOR WIFI BIOS 2503,
the two traced DXE initialization paths copy 15 zero bytes from their
respective templates at configuration offset `0x4c0`. The original built-in
IDS handler preserves those bytes in the tested paths. The paired host and SMU
replay transfers them to local address `0x13984` using the same offset.
Runtime values from other input configurations and restored saves can differ.
[Host and SMU transfer](validation/six-x870e-upload.json)

Open the 1428-byte configuration payload with **Open Shaper file**
in the GUI or run `octool-cli amd-curve-shaper-preview --file config.bin`.
For example, a supplied baseline of 127 and saved count of 31 produce a
normalized count of 30 and a forwarded signed count of -99. The preview
marks the wrap. The input has no signature and the preview uses its values
only for offline inspection. To extract a sample from the pinned reference
image, pass `--example-config build/reference-shaper.bin` to
[`firmware-granite-shaper-config.py`](../analysis/tools/firmware-granite-shaper-config.py)
along with `--smu`, `--study` and `--output`. That sample contains reference
image defaults.

For a paired offline comparison, select **Compare with MP5 table…**
or add `--mp5-file receiver.bin` to the command above. The second file is the
60-byte table at MP5-local `0x19bd4` in the pinned reference. It holds 15
little-endian binary32 counts, with the five tiers contiguous within each of
the three points. Each count must encode an integer in the signed-byte range.
Both interfaces show the count and match status per point. File provenance,
whether the MP5 rebuild ran, and hardware application remain unverified.

The [slot and receiver replay](../analysis/tools/firmware-granite-shaper-receiver.py)
tracks the 1428-byte configuration through SMU slot 5 and executes the MP5
receiver with successive prefixes of the five data messages. All 15 stored
counts already match after the fifth data message, before the commit message.
Transfer completion and downstream rebuild effects are modeled by fixtures.

### Offline SMU save-area import

**Open Shaper file** also accepts a dump whose file byte zero is the SMU
save-area base for the reference firmware. In the CLI, identify this input
using `--save-area` in place of `--file`.

```sh
octool-cli amd-curve-shaper-preview --save-area save-area.bin --mp5-file receiver.bin
```

The reference directory starts at `0x80220`. Its 32-bit little-endian slot 5
entry at `0x80234` gives the configuration's file offset. The allocation
cursor at `0x81560` must be within the file. The selected 1428-byte range must
begin at or after `0x81564` and end at or before the cursor. The 1 MiB file
limit allows the written prefix to be supplied without the unused tail of a
larger dump. Both tools report the selected slot offset. The optional MP5 file
uses the same format and validation as for a standalone configuration.

The [save-area replay](../analysis/tools/firmware-granite-shaper-save-area.py)
checks 8 initializations and 112 indexed dispatches with synthetic memory.
With an empty pointer cache, the save callback returns the first saved block's
address. The Shaper block is located through the directory.
The file has no verified capture origin. Neither interface acquires a save
area from hardware nor triggers firmware save or restore.

```sh
python3 analysis/tools/firmware-granite-shaper-save-area.py \
  --smu build/firmware-input/smu-62-54-body.bin \
  --study build/firmware-evidence/smu/smu-study.json \
  --output build/firmware-evidence/granite-shaper-save-area.json \
  --example-area build/firmware-evidence/granite-shaper-save-area-example.bin
octool-cli amd-curve-shaper-preview --save-area build/firmware-evidence/granite-shaper-save-area-example.bin
```

### Offline SMU local-memory import

For Granite 98.84.0, select **SMU local memory (base 0)** in the GUI's
**Shaper file format** selector, or supply `--smu-local` in the CLI. File byte
zero must correspond to SMU local address zero. The capture must contain at
least `0x13a58` bytes (80,472) and may contain up to 1 MiB. A save-area file
has a different address origin, so select the format from the capture's
provenance. The size ranges overlap.

```sh
octool-cli amd-curve-shaper-preview --smu-local smu-local.bin --mp5-file receiver.bin
```

The decoder takes the 1428-byte configuration at `0x134c4` and the raw
callback gate at `0x82fd` from that file. The fifteen preview points and the
optional MP5 comparison use the same calculation as a standalone
configuration. The CLI returns `callback_gate_byte` and
`rebuild_if_feature_8_callback_runs` for this input.

| Captured gate | Path if the feature 8 callback runs with this byte |
|---|---|
| `0x00` | Enters the branch that rebuilds the Shaper table. The reference helper submits five data messages and one commit to the transport. |
| `0x01` through `0xff` | Skips the Shaper rebuild. The callback still issues the separate configuration message `0x32`. |

The input describes a snapshot. It does not establish whether a callback ran,
whether a paired MP5 capture came from the same boot, or whether the device
applied a change.

### How the reference firmware schedules that callback

The dispatcher at `0x1def8` scans 55 entries. Bit 8 selects the pointer at
`0x6908`, which leads to `0x29b94`. The branch at `0x29ba5` tests the byte
at `0x82fd`. The firmware's mailbox 3 selector `0x09` copies argument bit 16
to that byte. A separate path in `0x3cd78` clears it at `0x3ce5d`.

The call at `0x3d0e4` uses the current 64-bit mask at `0x68c8`. The
deferred handler also considers queued additions and removals. When bit 8
is already set, a repeated enable request can invoke the callback again or
skip it. With mode byte `0x8197` nonzero and the word at `0x03210064`
different from `0x80000000`, the dispatcher filters previously set bits.
The other path passes the queued mask. Both cases leave bit 8 set. A request
to remove the bit uses the separate callback at `0x29e2c`.

The [callback replay](../analysis/tools/firmware-granite-shaper-callback.py)
checks all 256 gate bytes, 24 callback scenarios, 34 mailbox argument words
and eight upload or slot 5 restore tails. Those eight tails preserve the
supplied Shaper bytes through `0x1fa28`. The report lists the service calls
and unresolved jumps at the boundary of that observation. The
[scheduler replay](../analysis/tools/firmware-granite-shaper-scheduler.py)
checks 66 initial masks, 264 queue requests and 384 deferred transitions.
Both tools accept `--smu`, `--study` and `--output`. They check instruction
bytes against the reference image and use synthetic memory and device replies.

One host-side candidate shares the configuration length literal `0x594`. In
ASUS 2503 DXE module `060644B6-6A7F-4A97-900C-49645DA956D7`, routine
`0x1790` locates the PCD protocol. At `0x1353`, its caller supplies
`0x594` as the token to `Get32` and stores the four-byte result at structure
offset `0xef`. The `granite_dxe_pcd_token` REA profile exports the locator
and its caller for inspection. In the traced host path, PEI `C8F6D366` builds
15 saved offsets for the named token `PcdCurveShaperPsmArray` (`0x520`).
DXE `AC991242` copies these bytes to `+0x4cf` after template selection.
[Host initialization replay](validation/six-x870e.json) · [EDK II PCD protocol layout](https://github.com/tianocore/edk2/blob/edk2-stable202411/MdePkg/Include/Protocol/Pcd.h)

## Reproduction and coverage

```sh
python3 analysis/tools/firmware-granite-curve-shaper.py \
  --smu build/firmware-input/smu-62-54-body.bin \
  --smu-study build/firmware-evidence/smu/smu-study.json \
  --mp5 build/firmware-input/mp5-62-54-body.bin \
  --mp5-study build/firmware-evidence/mp5/smu-study.json \
  --output build/firmware-evidence/granite-curve-shaper.json
```

Passed locally with Python 3.14:

| Check | Cases |
|---|---:|
| Four original SEXT-7 instructions, all low bytes and three high-bit patterns | 3,072 |
| Getter, every signed8 encoding in each of 15 cells | 256 |
| MP5 storage, every signed8 encoding at each tier | 1,280 |
| MP5 commit branch patterns | 5 |
| Host setter, permission/range/bit7/table effects and composed MP5 storage | 2,560 |
| Original signed fuse helper, complete 8/10-bit input sets | 1,280 |
| Three temperature fuse anchors, all signed8 encodings | 256 |
| Frequency and 3-by-5 fused adjustment model construction | 1,024 |
| Exact dyadic two-axis interpolation, every cell basis and boundary queries | 28,611 |

The setter matrix includes 1,760 rejects, 400 accepted cases changing an
unselected tier and 340 accepted cases with signed8 baseline-addition wrap.
These are deliberately adversarial synthetic values, not observations of the
user's BIOS configuration. Trace hashes are retained in the JSON report.
