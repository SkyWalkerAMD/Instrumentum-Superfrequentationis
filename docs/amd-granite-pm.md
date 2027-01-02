# Granite Ridge / 9950X3D PM capture

This profile is a separate implementation of the Granite Ridge PM transport and
stored table layout. It does not enable Shimada tuning commands on Granite Ridge.
GUI and CLI use the same core decoder and capture implementation.

The separate [Granite control and mapping interfaces](amd-granite-controls.md)
now provide exact-version Scalar, limits, mode and all-core CO paths. The PM
panel also offers an offline mapping diagnostic with explicit masks. This does
not establish physical CCD/OS binding or enable the generic Shimada mailbox.

The [four-state DPM policy study](amd-granite-dpm-policy.md) identifies 20
sampling-share and clock/voltage policy fields among the 41 common fields available before R7.
R7 adds 15 firmware policy values, sample means and sample maxima, bringing the common view to 56 fields.
The GUI also has dedicated DPM policy and configuration-mirror views. [R7 X870E capture and observations](original-board-panels.md#第七轮操作样例)

Nominal MHz policies
are not measured clocks, voltage policies are not physical-rail readback, and
sampling shares are not elapsed-time residency.

The [shared voltage request follow-up](amd-granite-shared-request.md) adds common
index 19 in software volts and connects its complete encoding path to firmware
channel 0. It remains separate from command mirrors and SVI telemetry;
independent second-rail write/readback is not established.

The follow-up [field-unit and CCD identification study](amd-granite-semantics.md)
now covers thirteen core-row and six CCD-row units, adds optional L3 geometry to CPUID topology and
maps the exact two-slot native table to firmware target IDs 0/1.
The remaining unknown units and PM-to-physical-core association stay explicit.
The [request-policy and CPU catalog follow-up](amd-granite-performance-policy.md)
traces core rows 9/10 to GHz policy values, not measured clocks, and reads all
available OS CPU identities with two CPUID sweeps in both GUI and CLI.
The [frequency-model follow-up](amd-granite-clock-models.md) traces core row 3,
CCD rows 5/10 to GHz model/policy values and CCD row 9 to a quantized percentage.
Model values are not measured clocks or verified setting readback.
The [SVI telemetry study](amd-granite-svi-telemetry.md) additionally traces twelve
common voltage/current/power/temperature fields, with explicit stale-value and
physical-channel limitations shared by GUI and CLI.
The [counter-unit follow-up](amd-granite-counter-units.md) adds five core rows and
corrects CCD row 11 to percent by checking the final output scaling.
The [command-mirror and code study](amd-granite-channel-mirrors.md) adds three
software voltage mirrors, two core code rows and one CCD code row. Storage
coordinates now explicitly decompose into a CCD slot and local core slot.

The user's target is a Ryzen 9 9950X3D with an ASUS X870E Creator board, interpreted
as ProArt X870E-CREATOR WIFI. The installed BIOS version is unknown. ASUS's public
2503 capsule is an offline reference, not a claim about the installed firmware.
No motherboard firmware has been flashed or executed by this study.

## Use

```sh
octool-cli diagnose
sudo octool-cli amd-pm-native-read --cpu 0 --platform granite-ridge > granite-pm.json
octool-cli amd-pm-decode --file granite-pm.json
octool-cli amd-pm-decode --file table.bin --version 0x620205
```

Choose a CPU allowed by `diagnose`; 0 is only an example. In the GUI's AMD PM
panel, select **Granite Ridge 98.84.0**, choose the logical CPU, and click **Read
native PM table**. The existing installed-driver and offline import paths also
accept the two exact Granite versions. `Copy JSON snapshot` works across both
frontends. Import derives values from raw bytes and does not certify live metadata.

Native capture requires bare-metal AMD family 1Ah/model 44h, root PCI 1022:14d8 at
00:00.0, CPUID physical address width 32..52, and SMU **98.84.0**. It accepts only
`0x620105` / **1828 bytes** or `0x620205` / **2452 bytes**, with matching firmware
length. Other firmware versions are refused, including 0x621101/0x621201 variants.

The RSMU message/response/argument registers are 0x3b10524 / 0x3b10570 /
0x3b10a40..54. Commands are 2 (SMU version), 5 (table version and size), 4 (64-bit
address), 3 (transfer), then 5, 4, 2 again. Six argument words are zero for every
request. The address must be non-null, word aligned, and entirely inside the
physical address width. Identity, metadata and complete reads must all succeed;
changed metadata, access faults, cancellation and timeouts discard the buffer.
There is no automatic retry of a rejected firmware transfer.

Mailbox/index registers are written to request telemetry transfer; no tuning
setting is requested and no physical-memory write is issued. Transfer acceptance
and stable metadata do not prove freshness, atomicity or absence of another
mailbox client. `--bclk-mhz` is unavailable for this profile. Optional `--map-ccd`
accepts only the exact two-slot table and derives firmware IDs 0/1 from the
pinned initializer after the same metadata rechecks; it sends no extra query.
One-slot mapping is refused because the target cannot be inferred. The GUI's
**Map firmware CCD slots** option behaves identically.

## Stored layout and limits of interpretation

| Region | Layout |
| --- | --- |
| Common prefix | 0x4b4 / 1204 bytes |
| Core storage | 18 rows × 8 × N words, starts at 0x4b4 |
| CCD storage | 12 rows × N words, directly after core storage |
| Width N | 1 for 0x620105; 2 for 0x620205 |
| Complete inspector | 457 or 613 raw 32-bit words with binary32 interpretation |

N is a storage width. The pinned two-slot native path can identify firmware CCD
targets, but does not associate them with CPUID CCD IDs, cache versus frequency
CCDs, active cores or Linux CPU/APIC IDs. Numeric row labels deliberately
retain that distinction. Raw bits and byte offsets are included. Non-finite
binary32 interpretations retain their bits and return a partial result, not zero.
The complete word inspector makes no promise that every word is a live float sensor.

Five [common configuration mirrors](amd-granite-common-config.md) at words
259/260/261/262/269 retain unverified units. Fixed firmware targets 0/1 are
not compact PM slots; the former CLDO names were unverified candidates. Words 71/75/79 are now state-0
clock policies in nominal MHz; their FCLK/UCLK/MCLK identities remain candidates.
Word 83 is state-0 software voltage policy in V, with no physical-rail label.
The other states and sample shares are included in the DPM view. No BCLK
correction is applied. These policies do not establish rail setting commands.
Word 58 is now identified as a channel-2 software command mirror in
volts, replacing the former VDD_MISC candidate label. Words 48/53 hold the
corresponding mirrors for channels 0/1. None is a hardware setting readback.
Words 589/590 and 591/592 are not labeled as CCD power. The upstream
9950X3D study specifically rejected that interpretation. The temperature and
three residency rows now have static unit evidence; other physical units, physical
core mapping, second-rail write/readback and remaining tuning remain separate work.

## Reproducible evidence

Public inputs and fixed checksums:

| Input | SHA-256 |
| --- | --- |
| ASUS 2503 ZIP | fc7211637882a09ccf01059d4ee1681c0a9876e2aff58d57949d903664012d9d |
| ASUS CAP | f34be92fa4577c976b299495d29f66e437839165cfecf2856d030487880b20a9 |
| SMU 98.84.0, 262144 bytes | 5d7951d30fefea6c5f435ac219fe4879adb0d8f66727211e32af1ff89d6b7596 |
| MP5 98.84.0, 262144 bytes | fb5d96c17b909cc4f681523ccc931796e27c7457ba5ad637a3d4fce1c78ce556 |

`analysis/tools/firmware-granite-input.py` checks archive, capsule, duplicate PSP
payloads and decompressed bodies. `rea-granite-study.yml` uses pinned REA 6.7.0,
Ghidra 12.1.4 and UEFIExtract A76; it never launches vendor executables. REA resolves
both UEFI entry points and the transport helpers at file offsets 0xbb4/0xbf4 in
the separately hash-pinned PE modules. Static SMU and MP5 discovery is independent
of Shimada offsets.

`firmware-granite-proof.py` checks instruction bytes against both pinned bodies,
replays the MP5 integer scatter slice 0x2f5af..0x2f657 for all three N/ordinal
combinations, and verifies exact, nonoverlapping table coverage. It also replays
15 metadata combinations, four 64-bit addresses, and the firmware version query.
The metadata mailbox helpers are explicitly stubbed; this is a synthetic proof
of handlers and storage, not a live mailbox or timing test. Floating-point
normalization is excluded from this integer-only proof. The separate semantics
experiment verifies the corrected postincrement profile and selected unit paths;
reciprocal accuracy is not emulated. Decompiler pseudocode alone loses Xtensa
hardware loops. The topology experiment also replays the formerly missed
large-frame initializer and follows its packet through the PM copy loops.

Source references:

- [ASUS ProArt X870E-CREATOR WIFI BIOS](https://www.asus.com/de/supportonly/proart%20x870e-creator%20wifi/helpdesk_bios/)
- [Pinned ryzen_smu transport and version definitions](https://github.com/amkillam/ryzen_smu/blob/d2983668300dd2a598e5a7dc40e71ce0678cc270/smu.c)
- [Pinned Granite Ridge 9950X3D research](https://github.com/Kyworn/gnr-smu/blob/def79d66d5431dfc4b6fc773f0b99fb99c8e378d/docs/architectures/granite_ridge/9950X3D.md)

### Remaining rails protocol research

The separately replayed 61h handler at 0x2a644 extracts selector bits 16:9 and
code bits 8:0. It requires byte[0xae68] != 0 and selector < byte[0xae67], clamps
the code to byte[0x13549] when that cap is nonzero, and stores one halfword at
0xaf28 + 2 × selector. `firmware-granite-rails.py` checks 21,432 synthetic cases,
including all 512 input codes, the second slot, disabled/range failures, clamp
boundaries and ignored upper bits. Another 18,432 cases connect that storage
to a shared-floor consumer slice at 0x2100c. Its first/last selection and
`0.245 + code * 0.005` conversion do not establish independent physical rails,
the encoded hardware-request path or a paired second-rail getter.

Granite's A5 handler reads and then discards the caller's argument. Its packed
output comes from two fixed indexed float sources under 0x9d20; it cannot be
used as the Shimada per-CCD presence query. The 6Eh handler reads a fixed float at
0xaee4, distinct from 61h's selected halfword array. Neither query establishes a
second-rail setter/readback pair. The GUI and CLI therefore do not enable a
Granite 61h writer or label either query as verified rail voltage readback.

Synthetic core, CLI and GUI tests cover layout boundaries, imports, non-finite
words, profile gates, metadata changes, partial reads and cancellation. The
sanitizer suite includes Granite decoding. Distribution packaging and portable
core builds are cloud checks; neither those nor VM tests replace a test on the
user's 9950X3D and installed BIOS. See the accompanying validation report for run
IDs and actual outcomes.

## Live 9950X3D2 `0x00620205` PM calibration addendum (2027-01-02 JST)

On **2027-01-02 (JST)**, live read-only 3-state cross-calibration of PM table
`0x00620205` (`2452` bytes / `613` dwords) was performed on a physical AMD Ryzen
9 9950X3D2 (Granite Ridge dual 3D V-Cache `1Ah/44h`, `96 MiB × 2 = 192 MiB L3`)
+ ASUS ProArt X870E-CREATOR WIFI (BIOS `2604`, SMU `0x00625700` / `98.87.0`,
Rocky Linux 8.10 `4.18.0-553.el8_10`, `octool_hwio` loaded, `dmesg` delta = `0`).
Full capture methodology and cross-checks are recorded in
[R14 live 9950X3D2 acceptance, PM calibration & polish](r14-live-9950x3d2-gui-writes-polish.md).

Operating state during the three synchronized ~`0.63 s` captures (`Idle`, `1C`
pinned to OS CPU `0`, and `4C` pinned to OS CPUs `0,1,8,9`): fixed manual OC
`5500 MHz` all-core, SMT off (`16` online CPUs, `C0 ~100% / CC6 = 0%`), and
DDR5-6400 (`FCLK 2100 / UCLK 1600 / MCLK 3200 MHz`). Independent live
references were `ASP2206` (`vrmread-am5`), `nct-sio` (`TSI0_TEMP`),
`MSR 0xC0010293` (`amdvf --op live-msr` / `clkstretch`), and `amd-pbo-fmax-read`.

### Empirical common-region correlations (`0x0000..0x04b0`)

| Word(s) | Byte offset | Live `Idle -> 1C -> 4C` | Empirical cross-calibration |
| --- | --- | --- | --- |
| `W20` | `0x0050` | `50.42 -> 60.65 -> 70.08 W` | Bit-for-bit identical (`u32`) to mapped `W51` (`SVI ch0 power` = CPU / `VDDCR_VDD` Power); `-0x10` counterpart to Shimada `0x60..0x78` |
| `W21` | `0x0054` | `16.70 -> 16.73 -> 16.73 W` | Bit-for-bit identical (`u32`) to mapped `W56` (`SVI ch1 power` = SoC / `VDDCR_SOC` Power; matches `ASP2206` VSOC `17 W`) |
| `W22` | `0x0058` | `7.17 -> 7.21 -> 7.26 W` | Bit-for-bit identical (`u32`) to mapped `W61` (`SVI ch2 power` = Misc / `VDD_MISC` Power) |
| `W23..W25` | `0x005c..0x0064` | `4.25 W` / `1.0 W` / `1.0 W` | Mem/VDDIO (`W23`), 1.8V (`W24`), ROC (`W25`) power terms |
| `W26` | `0x0068` | `80.45 -> 90.84 -> 100.31 W` | Socket PPT / Package Power: matches `sum(W20..W25)` (`80.54 / 90.84 / 100.32 W`, `< 0.08 W`) and mapped `W3 (0x000c)` PPT consumer mean (`80.41 -> 90.82 -> 100.28 W`, `< 0.05 W`) |
| `W277` | `0x0454` | `80.38 -> 90.25 -> 99.51 W` | Smoothed/filtered Socket PPT (~`0.6–0.8 W` ramp lag behind `W26`) |
| `W27..W38` | `0x006c..0x0098` | `5.650 GHz` | Fmax ceiling (matches `amd-pbo-fmax-read 5650 MHz`) |
| `W265` | `0x0424` | `5.500 GHz` | Manual OC target frequency (`5500 MHz`) |
| `W113`/`W125`, `W114`/`W126`, `W115`/`W127` | `0x01c4`/`0x01f4` .. `0x01cc`/`0x01fc` | `2100.0` / `1600.0` / `3200.0 MHz` | FCLK (`2100`), UCLK (`1600`), MCLK (`3200` = DDR5-6400) |
| `W106` / `W278` | `0x01a8` / `0x0458` | `32.47->32.76->33.09 °C` / `36.00->36.30->36.66 °C` | IOD/SoC thermal sensors (constant `+3.54 °C` offset) |
| `W212` | `0x0350` | `1213 -> 15964 -> 13450` | Package activity counter |

Because the PM table averages across the SMU interval since the prior transfer
(`cmd 3`), instantaneous burst currents can exceed interval means; during the
`4C` burst, mapped `W64` (`SVI ch0 peak current`) captured `83.5 A`, matching
simultaneous `ASP2206` VCore telemetry (`81.5 A / 100 W`).

### Core (`18 × 16 @ 0x04b4`) and CCD (`12 × 2 @ 0x0934`) live observations

- **1:1 OS CPU -> PM core-slot association (16C SMT-off)**: `1C` pinned to OS
  CPU `0` illuminated **only slot `0`**; `4C` pinned to OS CPUs `0,1,8,9`
  illuminated **only slots `0,1,8,9`** (`CCD0 = slots 0..7`, `CCD1 = slots 8..15`).
- **Core Row 0 (`0x04b4`, Core Power W)**: 16-slot sum (`51.99 -> 61.79 -> 70.17 W`)
  tracks `SVI0` VCore power (`50.42 -> 60.65 -> 70.08 W`, within `0.09 W` /
  `0.13%` at `4C`); `1C` slot `0` rises `3.05 -> 12.53 W`; `4C` slots `0,1,8,9`
  read `[8.62, 7.08, 7.31, 7.30] W`.
- **Core Row 1 (`0x04f4`, non-Volts confirmation)**: Reads `1.60..2.04` live
  (not physical VCore `~1.25 V`) and inversely correlates with Row 10 (`Core
  request policy B`) and `lscpu MAXMHZ`, confirming that the static `V`
  voltage-model label in [field-unit semantics](amd-granite-semantics.md) is not
  measured rail voltage.
- **Core Row 2 (`0x0534`, Core Temp °C)**: `1C` slot `0` rises `27.99 -> 51.61 °C`
  (`+23.6 °C`); `4C` slots `0,1,8,9` read `[41.84, 37.70, 40.50, 38.82] °C`,
  tracking `W11` (`36.07 -> 53.30 -> 46.19 °C`) and `nct-sio` `TSI0_TEMP`
  (`36 -> 57 -> 57 °C`).
- **Core Row 4 (`0x05b4`, Core Effective Freq GHz)**: `5.5004 -> 5.5075 GHz`
  across all 16 cores, matching `MSR 0xC0010293` (`5500 MHz`) and `clkstretch`
  (`5499.835 MHz`) under fixed manual OC (`C0 ~100% / CC6 = 0%`).
- **Core Row 12 (`0x07b4`, Core Counter Rate B / activity)**: Idle `~1089`
  across all cores -> `1C` slot `0` spikes ~20× to `21987` -> `4C` slots
  `0,1,8,9` spike ~10× to `[13022, 10657, 10683, 10350]` while idle cores remain
  `~1089`.
- **CCD Rows 0, 1, 2, 3/4, 6, 8 (`0x0934..0x0978`)**:
  - Row 0 (`[3.05, 3.35] -> [3.10, 3.34] -> [3.04, 3.31] W`): CCD Logic/L3 Power.
  - Row 1 (`[0.265, 0.288] -> [0.276, 0.291] -> [0.274, 0.298] W`): CCD VDDM Power.
  - Row 2 (`[0.945, 0.945] -> [0.950, 0.950] V`): CCD VDDM Voltage.
  - Rows 3 & 4 (CCD Sensor Max °C): `1C` (CCD0) warms only CCD0
    (`24.87 -> 26.93 °C`, `+2.06 °C`; CCD1 `+0.25 °C`); `4C` warms both
    (`CCD0 26.52 °C`, `CCD1 29.45 °C`).
  - Row 6 (`0x0964`, `[5.5004, 5.5004] -> [5.5075, 5.5073] -> [5.5075, 5.5075] GHz`):
    CCD Effective Frequency, matching Core Row 4 to 4 decimal places.
  - Row 8 (`0x0974`, CCD Scaled Counter Rate B): isolates per-CCD compute load —
    idle `[2654.5, 2799.6]` -> `1C` `[4044.1 (+52.3%), 2718.9 (-2.9%)]` -> `4C`
    `[4098.5 (+54.4%), 3917.7 (+39.9%)]`.

These observations apply to the tested `9950X3D2` + BIOS `2604` (`98.87.0` /
`0x00620205`) platform; static decoder metadata (`granite-smu-98.84.0-static` /
`granite-mp5-98.84.0-static`) and write-path safety flags
(`same_boot_verified=false`, `mp5_commit_verified=false`,
`runtime_write_enabled=false`) remain unchanged until verified by firmware proof
and live write acceptance.

## R15 16-core 242 W confirmation, live-calibrated sibling view & Core Row 1 disambiguation (2027-01-02 JST)

Follow-up strictly read-only verification on the same physical AMD Ryzen 9
9950X3D2 + ASUS ProArt X870E-CREATOR WIFI platform (BIOS `2604`, SMU
`0x00625700` / `98.87.0`, Rocky Linux 8.10 `4.18.0-553.el8_10`, `dmesg` delta =
`0`) under active 16-core `stress` load (~`99.5%` CPU, manual OC `5500 MHz`,
SMT off, ~`242 W` PPT) confirmed the high-power correlations and established
strict boundaries for what R15 promotes into structured output (see
[R15 live 9950X3D2 verification, VRM fixes, Intel guards & parity](r15-live-9950x3d2-vrm-guards-parity.md)).

### 16-core 242 W steady-state cross-check (`0.01 W` agreement)

- **Power block `W20..W26` (`0x0050..0x0068`) & `W277` (`0x0454`)**: During the
  steady-state second PM transfer under 16-core load, `W20..W25` read
  `[212.21, 15.71, 7.83, 4.25, 1.0, 1.0] W` -> sum **`242.00 W`**, matching
  **`W26` Socket PPT = `241.99 W`** and mapped **`W3` (`0x000c`) PPT sample
  mean = `241.98 W`** to **`0.01 W`**. `W20..W22` remain bit-for-bit (`u32`)
  identical to mapped `W51`/`W56`/`W61` (`SVI ch0/1/2 power`), and `W277`
  tracks filtered Socket PPT. Simultaneous telemetry also confirmed `W9` TDC =
  `177.56 A` (`= SVI0 177.56 A`), `W11` Tctl = `63.99 °C` (matching Core Row 2
  max `63.63 °C` and `nct-sio` `TSI0_TEMP` `64 °C`), `CCD Row 8 = [12423,
  12474]`, and `ASP2206` `vrmread-am5` (`VCore 1199.2 mV / 174.5 A / 210 W /
  39 °C`, `VSOC 1253.9 mV / 12.5 A / 15.5 W / 42 °C`).
- **Averaged clocks `W113..W115` (`0x01c4..0x01cc`)**: Read `2100.0 / 1600.0 /
  3200.0 MHz` at Idle/1C/4C and tracked transient 16-core load dips at
  `2057.7 / 1549.6 / 3099.2 MHz` (preserving exact `MCLK == 2 × UCLK`),
  distinguishing them from fixed DPM policy words `W71`/`W75`/`W79` (`2100 /
  1600 / 3200 MHz`).

### `granite_live_calibrated` 11-word sibling schema & GUI `pmView` index 17

To expose these 11 empirically confirmed words without breaking any pinned R7/R8
layout invariants (`AmdPmSnapshot::fields` remains exactly `56` items with
`fields[41..55]` unchanged, `original*` remains empty on Granite, and
`r8_amd_gaps` preserves its `41/19/241` raw audit partition), R15 adds a
Granite-only sibling vector `AmdPmSnapshot::graniteLiveCalibrated` in
[gui/core/amd_pm.h](../gui/core/amd_pm.h) and
[gui/core/amd_pm.cpp](../gui/core/amd_pm.cpp), populated strictly by copying
already-decoded entries from `out.graniteRaw` when `version == 0x00620205` (empty
on `0x00620105`, omitted on Shimada):

| Word | Byte offset | Group | Unit | Label |
| --- | --- | --- | --- | --- |
| `W20` | `0x0050` | `granite_live_power` | `W` | `CPU Power (live-calibrated)` |
| `W21` | `0x0054` | `granite_live_power` | `W` | `SoC Power (live-calibrated)` |
| `W22` | `0x0058` | `granite_live_power` | `W` | `Misc Power (live-calibrated)` |
| `W23` | `0x005c` | `granite_live_power` | `W` | `Mem (VDDIO) Power (live-calibrated)` |
| `W24` | `0x0060` | `granite_live_power` | `W` | `1.8V Power (live-calibrated)` |
| `W25` | `0x0064` | `granite_live_power` | `W` | `ROC Power (live-calibrated)` |
| `W26` | `0x0068` | `granite_live_power` | `W` | `Socket Power (PPT) (live-calibrated)` |
| `W277` | `0x0454` | `granite_live_power` | `W` | `Socket Power (PPT, filtered) (live-calibrated)` |
| `W113` | `0x01c4` | `granite_live_clock` | `MHz` | `FCLK (averaged, live-calibrated)` |
| `W114` | `0x01c8` | `granite_live_clock` | `MHz` | `UCLK (averaged, live-calibrated)` |
| `W115` | `0x01cc` | `granite_live_clock` | `MHz` | `MCLK (averaged, live-calibrated)` |

- **JSON & provenance honesty**: Serialized as top-level
  `granite_live_calibrated` alongside
  `granite_live_calibrated_reference: "live-9950x3d2-0x00620205-smu-0x00625700"`,
  recomputed strictly from `raw_hex` in `parseAmdPmCapture()`. All provenance
  and verification flags (`same_boot_verified`, `mp5_commit_verified`,
  `capture_firmware_verified`, `physical_rail_verified`, `freshness_verified`,
  `setting_readback_verified`, `runtime_write_enabled`) remain `false`.
- **GUI `AmdPmPanel` ([gui/amdpmpanel.cpp](../gui/amdpmpanel.cpp))**: Appends
  **"Granite Ridge live-calibrated telemetry"** at **`pmView` index `17`**
  (leaving existing indices `0..16` untouched) and removes hardcoded `"98.84.0"`
  labels so live `0x00625700` renders dynamically as
  `Granite Ridge SMU 98.87.0 (0x00625700)`.

### Core Row 1 (`0x04f4`) `voltage_model` / `measured_voltage` warning

Under 16-core load, Core Row 1 read **`1.85..2.33`** (versus `1.60..2.04` at
Idle/1C/4C, while physical VCore measured `~1.20–1.25 V`). While retaining the
static contract (`name: "Core voltage model (averaged)"`, `unit: "V"`,
`unit_evidence: "granite-mp5-98.84.0-static"`, and no `producer_*` keys), R15
adds explicit disambiguation flags mirroring Core Row 3's `frequency_model`
pattern:

- JSON (`core_storage`, `row == 1`): emits **`"voltage_model": true`**,
  **`"measured_voltage": false`**, `"freshness_verified": false`,
  `"setting_readback_verified": false`.
- GUI (`AmdPmPanel`): displays status
  `"Voltage model; not measured VCore (98.84.0 static axis; live 98.87.0 may read >1.6)"`
  with an explanatory tooltip warning that live 9950X3D2 readings (`1.60..2.33`)
  are not physical VCore.

### Why `W27..W38` (`0x006c..0x0098`) and `W265` (`0x0424`) remain intentionally unmapped

Although the earlier Idle/1C/4C captures showed `W27..W38 = 5.650` and `W265 =
5.500` (coinciding numerically with `5650 MHz` Fmax and `5500 MHz` manual OC),
the live 16-core stress sweep observed **`W27..W38 = [5.807, ..., 5.481, ...,
5.004, ...]`** and **`W265 = 5.7582`** — exceeding both the `5.650 GHz` Fmax
ceiling and the `5.500 GHz` manual OC clock. This refutes the tentative static
Fmax / manual-OC target interpretation and shows that `W27..W38` and `W265` act
as dynamic model/limit scalars under load. Both ranges are therefore
**intentionally excluded** from `graniteLiveCalibrated` and remain unmapped
until confirmed by firmware-level proof.
