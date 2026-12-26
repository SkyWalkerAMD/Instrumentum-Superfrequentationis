# Granite Ridge controls and offline mapping

The GUI and CLI share the same Granite Ridge control implementation. It accepts
AMD family 1Ah / model 44h, PCI 1022:14d8 at domain 0 / BDF 0, no hypervisor,
and **exact SMU 98.84.0**. The reference is ASUS ProArt X870E-CREATOR WIFI BIOS
2503. The user's 9950X3D is unavailable and its installed BIOS is unknown;
synthetic tests and cross-platform builds do not establish machine acceptance.

| Feature | Interface | What a successful result establishes |
| --- | --- | --- |
| Capability flags | `amd-pbo-capabilities` | Version-checked firmware flags; full word retained |
| PBO Scalar | `amd-pbo-scalar-read`, `amd-pbo-scalar-set` | Exact stored binary32 policy readback; clamping is a verification failure |
| PPT / TDC / EDC / temperature limit | `amd-pbo-limit-set` | Acknowledgement only; effective limit remains unknown |
| Manual OC mode | `amd-oc-mode-set` | Requested mode flag readback; no automatic frequency, voltage or Scalar setting |
| All-core Curve Optimizer | `amd-curve-all-set` | Acknowledgement only; per-target application and current margins remain unknown |
| Curve Shaper table | `amd-curve-shaper-read`, `amd-curve-shaper-set` | Five by three saved signed-byte offsets, in counts; one-tier writes verify all five saved words, not effective downstream values |
| Curve Shaper offline preview | `amd-curve-shaper-preview (--file PATH \| --save-area PATH \| --smu-local PATH) [--mp5-file PATH]` | Baseline, saved and normalized offsets, and predicted forwarded counts. The local-memory input also supplies the callback gate. An optional MP5 table shows per-point matches |
| Fmax ceiling | `amd-pbo-fmax-read`, `amd-pbo-fmax-set` | Stored ceiling readback, as in the preceding release |
| PM / command index diagnostic | `amd-granite-map` | Reference mapping from explicit caller inputs; no live capture or OS binding |
| Firmware core status record | `amd-core-status-decode` | Offline decoding of one reference GUID HOB; separate fuse-disabled and runtime-enabled masks, without PM or OS binding |

Select **Granite Ridge** in the GUI's AMD SMU panel. Capability reads populate
the supported controls. Scalar has a separate read step. Changes to the CPU,
platform or requested values invalidate a pending confirmation. Each mutator
rechecks identity, version and the complete expected capability word before
submitting one setting. Scalar and mode then read back their respective stored
policy or flag. Acknowledged limits and all-core CO are never displayed as
verified measurements. Failed operations do not retry or roll back silently.

In the CLI, specify `--platform granite-ridge` explicitly. Omitting this option
preserves the existing Shimada behavior; the program never probes another
mailbox by trying writes. Start with reads:

```sh
octool-cli amd-pbo-capabilities --cpu 0 --platform granite-ridge
octool-cli amd-pbo-scalar-read --cpu 0 --platform granite-ridge
octool-cli amd-pbo-fmax-read --cpu 0 --platform granite-ridge
octool-cli amd-curve-shaper-read --cpu 0 --platform granite-ridge
```

Use an allowed CPU from `octool-cli diagnose`. The write interfaces are:

```text
amd-pbo-scalar-set --cpu N --platform granite-ridge --scalar N --expect-raw RAW --expect-caps RAW --apply
amd-pbo-limit-set --cpu N --platform granite-ridge --limit ppt|tdc|edc|temperature --value N --expect-caps RAW --apply
amd-oc-mode-set --cpu N --platform granite-ridge --enabled 0|1 --expect-caps RAW --apply
amd-curve-all-set --cpu N --platform granite-ridge --margin N --expect-caps RAW --apply
amd-curve-shaper-set --cpu N --platform granite-ridge --tier 0..4 --counts C0,C1,C2 --expect-words W0,W1,W2,W3,W4 --expect-caps RAW --apply
```

Expected words must come from the current read, not from this document. Scalar
accepts integer multipliers 1–10. Limit input bounds are 1–2000 W/A or 1–100 C;
these are application bounds, not fuse limits or electrical recommendations.
Granite all-core CO accepts **−50 to +30 counts**, whereas Shimada retains its
existing −50 to +50 interface. Counts are not millivolts. PBO/CO require bit 2
and manual OC off; limits use bit 1 and manual OC off. Enabling manual OC needs
bit 0. Disabling or an unchanged mode request does not require that enable bit.

Scalar `6Dh` returns zero while manual OC is enabled; this does not mean the
stored Scalar was erased. Setter `5Bh` can acknowledge a clamped value. CO's
internal broadcast accepts any nonzero target completion, so its host ACK
cannot establish that every target applied the margin. Setting a limit does
not establish its effective value. There is no automatic mode change.

Curve Shaper reads preserve all signed-byte values from −128 to +127, including
values outside the setter's supported interval. This is an observation of stored
offsets, not permission to write those values. PBO-off and manual-OC states do
not block this read. A malformed tier tag, partial read or changing context
invalidates the entire table. The writer requires all fifteen prior offsets to
be inside −50..+30, matches all five expected words and the full capability word
against two fresh snapshots, then submits one A6h setting. It rereads the entire
table and version/capability context. An unchanged request sends no A6h. A stale
snapshot or an out-of-range unselected tier prevents writing. A late failure can
follow a changed saved value; there is no retry or automatic rollback.

The reference A6h path still adds hidden baselines with byte truncation and
forwards all five tiers. Matching saved words does not establish successful
MP5 application, known baselines or electrical effects. The 5×3 table feeds
interpolation; it is not fifteen independent switches. External software may
race the prechecks. See [write protocol and boundaries](amd-granite-shaper-write.md).

For an offline configuration payload, choose **Open Shaper file**
or run `octool-cli amd-curve-shaper-preview --file config.bin`. Supply the
1428-byte block used by the SMU 98.84.0 reference. It contains five tiers of
three baseline counts at offset `0x4c0` and saved counts at `0x4cf`. The preview
clamps each saved count to `-50..30` before adding the baseline. It displays
the signed low byte of that sum and marks signed byte wrap. The format has no
origin marker. The file supplies every value used in the preview. A live
firmware read is required to prepare an edit.

For a save-area dump, use `--save-area save-area.bin` or open it directly
with **Open Shaper file**. The tool locates slot 5 through the directory and
validates its range against the recorded allocation cursor.

For a flat SMU-local memory dump, select **SMU local memory (base 0)** before
choosing **Open Shaper file** or **Compare with MP5 table**. The CLI accepts
the same input with `--smu-local smu.bin`. File byte zero corresponds to SMU
local address zero. The accepted size is `0x13a58` bytes through 1 MiB.
The preview reads the configuration at `0x134c4` and the gate byte at
`0x82fd`. If the feature 8 callback runs with that byte, zero selects the
Shaper rebuild branch and any nonzero value skips it. Callback execution
and device application remain unverified.

Choose **Compare with MP5 table** or add `--mp5-file mp5.bin`
to check a second capture. Supply exactly 60 bytes from the MP5 receiver
matrix at `0x19bd4`, in column order `4 * (5 * point + tier)`. Each word is a
little-endian binary32 encoding of a signed byte count. The comparison shows
which of the 15 stored counts match the predicted transmission. The files
carry no shared capture ID or commit marker. Full agreement establishes only
the equality of these supplied values.

## Mapping diagnostic

The PM panel's Granite mapping dialog and the CLI both require an explicit
table version, presence mask, two core masks and SMT selection. For example,
this is a **synthetic** sparse-input diagnostic, with no device access:

```sh
octool-cli amd-granite-map --version 0x620105 --presence-mask 2 --core-mask0 0xffffffff --core-mask1 0x81 --smt on
```

The result keeps eight PM core slots for the one present firmware target.
Only two cores are enabled. Their command indexes are 0/1 and 2/3, encoding
32/33 and 46/47. The absent target's mask is retained as unconsumed input.
Neither sequence is an OS CPU ID. The original-byte oracle checks 18 cases,
including sparse masks, high mask bits, absent targets and SMT off.

The diagnostic rejects a table-width/presence conflict. It does not obtain
these masks from PM floats or silently infer them from CPUID. It is independent
of the existing Shimada `--map-ccd` path. Physical CCD identity, V-Cache binding,
APIC/OS association and live runtime provider selection remain unresolved.

## Evidence and remaining work

- [Scalar](amd-granite-pbo-scalar.md), [four limits](amd-granite-pbo-limits.md),
  [mode](amd-granite-oc-mode.md), [all-core CO](amd-granite-curve-all.md).
- [Curve Shaper saved offsets, baselines and interpolation](amd-granite-curve-shaper.md).
- [Guarded Shaper saved-offset write](amd-granite-shaper-write.md).
- [Core status GUID HOB](amd-granite-map-binding.md) separates the fuse mask
  from the runtime mask and retains three per-core states. The caller supplies
  the complete 528-byte record with `amd-core-status-decode --file capture.hob`, or loads
  it in the GUI topology area. The allocator rounds the 524-byte request to
  eight-byte alignment; the last four bytes are padding, not payload. This is
  not a live acquisition or an APOB record.
  Its low eight mask bits and two opaque flags do not reconstruct the SMU
  mapper's full input or identify physical CCDs and OS CPUs.
- [Two-channel automatic rail policy](amd-granite-rail-policy.md) explains
  automatic caps and manual overrides. No independent rail writer or device
  readback has been established.
- [Mapping inputs and diagnostics](amd-granite-mapping-diagnostic.md).
- [Reference UEFI acquisition](amd-granite-map-acquisition.md) traces the
  presence query through a selected SMN service. Provider selection and equality
  between its fuse byte and the SMU initializer's core mask are still unverified.
- [Host mailbox routing](amd-granite-host-routing.md): MP1 command 70 and
  RSMU command 70 are different table entries; a neighboring table is not an
  extension of RSMU's valid range.
- [Local configuration C](amd-granite-local-config.md): a 32-bit step target
  can produce a software mirror that differs from the submitted low byte.
  This metadata is shared by GUI, CLI and capture re-decoding; it is not device
  readback and the 73h hardware writer remains closed.

Eight core/CCD row units, physical PM-to-OS mapping, independent second-rail
write/readback and additional Granite tuning commands remain unverified.
Manual OC frequency and arbitrary Granite SMU writes remain unavailable.
Build, package, screenshot and replay results are recorded separately in the
[current validation report](amd-granite-validation.md).
