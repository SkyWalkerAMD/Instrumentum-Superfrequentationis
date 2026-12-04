# Granite initializer tail and the APOB register boundary

The remaining tail of SMU initializer `0x1e8ec` does **not** supply the
missing PM-to-APOB identity edge. Its two register updates use different
coordinates from topology provider A's `+0x48` operation. Completing this
path removes one specific untested possibility; it does not exclude a
connection elsewhere in the firmware.

Reference inputs are ASUS ProArt X870E-CREATOR WIFI BIOS 2503 and SMU 98.84.0.
The target machine is unavailable and its installed BIOS is unknown. Every
register value, write effect and APOB record below is synthetic. No firmware
or hardware is executed on the host.

## Original bytes and observed path

| Artifact | SHA-256 | Executed addition |
|---|---|---|
| SMU body | `5d7951d30fefea6c5f435ac219fe4879adb0d8f66727211e32af1ff89d6b7596` | Initializer tail `0x1eafc..0x1eb3b`, register wrappers `0x1db30` and `0x1db50` |
| Topology provider A | `8ea4e45882f053775e87943b20b092d2086787a9500a120fb9f35af62d424295` | Existing original-byte `0x2118` register route, composed as an independent comparison |

The retained REA export of provider A's route is
`ev_05299b486a264daf0fafb44393fd188e4a18ceed8c95a65f57ac45b1dccb7dc4`
in `build/dec2-rea-artifacts/rea-granite-study/rea-topology-provider-a/pseudo-0x2118.json`.
The SMU original-byte listing and pseudocode are in that study's `smu`
directory. The proof compares each executed Xtensa instruction with the
hash-pinned body and executes the x64 provider bytes in Unicorn 2.1.4.
REA pseudocode is supporting navigation; the results below come from the
bounded byte replay, not inferred C variable names.

The [existing initializer proof](amd-granite-slot-binding.md) stops at
`0x1eafc`, after constructing the core/thread lists and command remap. The
new proof continues the same emulated state through the actual return. It
does not substitute a second independently invented active-target mask in
these composed cases.

1. `0x1eb00` reads the active-target mask at `0x6816`, formed earlier from
   presence and the **nonzero low 16 bits** of each core-mask reply.
2. For each set target bit 0 or 1, it reads selectors stored at image
   `0x11640` and `0x11644`: `0x20370100` and `0x20371100`.
3. It writes each prior DWORD OR `3` back to the same coordinate. Both reads
   precede both writes for each target.
4. The tail makes no RAM writes and leaves the initialized core/thread
   records and the complete 64-word command remap unchanged.

The wrappers execute their original target-base calculation, using the
selector's low 22 bits. Their downstream `0x2b70` read and `0x2be4` write
transports are explicit callbacks, not real SMN transactions.

| Firmware target | First coordinate | Second coordinate |
|---|---|---|
| 0 | `0x20370100` | `0x20371100` |
| 1 | `0x20b70100` | `0x20b71100` |

The observed low-two-bit update has no recovered physical meaning. In
particular, those bits are not asserted to identify cores, threads, APICs,
or operating-system processors.

## Why this does not connect APOB core ordinals

Provider A's separately executed `+0x48` body uses
`uint32(0x203c0020 OR (group_stored_id << 23))` and a bit derived from the
first core's thread-flag prefix, selected **core ordinal**, and thread
argument. The [earlier route proof](amd-apob-register-targets.md) already
established that the selected core's stored identifier is not that bit's
source.

The new comparison executes the provider for every non-sentinel group byte
`0..254`, with both one- and two-thread prefixes. None of its resulting
register coordinates matches either SMU tail coordinate for either target.
Therefore the proposed direct common-register connection through this tail
is false for the pinned code. Different offsets do not prove that the two
paths control different physical targets; their physical effects remain
unknown.

There is a second ambiguity even when considering only a common target
address block: group IDs `0` and `64` both yield `0x203c0020`; `1` and `65`
both yield `0x20bc0020`. Matching that block cannot uniquely authenticate a
stored identifier. Neither the SMU tail nor its wrappers read an APOB record,
an APOB descriptor, a CPUID leaf or an OS CPU number. A live record producer
and an independent discriminator are still required to establish identity.

## Repeatable coverage

```sh
PYTHONPATH=build/firmware-tools/python python3 analysis/tools/firmware-granite-initializer-tail.py \
  --smu build/firmware-input/smu-62-54-body.bin \
  --study build/dec2-rea-artifacts/rea-granite-study/smu/smu-study.json \
  --provider-a build/firmware-input/uefi-granite-topology-provider-a.bin \
  --output build/granite-initializer-tail.json
```

Local original-byte replay passes **1,386 cases**:

- **484** tail cases vary all four active masks and independent prior DWORD
  patterns, preserving all bits above bit 1. They execute **50 distinct
  original tail/wrapper instructions** and **1,936 transport callbacks**.
- **392** cases continue the existing initializer with presence masks 0–3,
  both SMT settings, and sparse, zero, full and upper-byte core masks. In
  **104** cases at least one target has a nonzero high byte but no low-byte
  enabled cores; that target still receives the two register updates.
- **510** provider-A cases compare every non-sentinel stored group byte
  with one- and two-thread prefixes. They yield **128** distinct coordinates
  and no intersection with the four SMU tail coordinates.

Trace digests, respectively:

```text
c7255c1b6e1d0638512f2bf54ccfeee1bed38143561e6a4740aff18dbc2246eb
a7c1959544ef43b58ae5fd2ee46690a5c3bde95583df5f44ec81ed9130bc16cb
edd24ac02a445cc05ae85c3658b7140f3c45756d1498c2245a9f5ef0b8c24097
```

This adds a completed initializer path and a rejected bridge hypothesis. It
adds no product hardware access, no new write permission, and no physical
CCD/core/APIC/OS binding. The input record's origin, installed firmware and
runtime provider remain unverified. Other firmware paths are outside this
proof's execution boundary.
