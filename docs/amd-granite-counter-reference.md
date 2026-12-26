# Granite CCD counter acquisition and its frequency-model reference

Reference: ASUS ProArt X870E-CREATOR WIFI BIOS 2503, MP5 98.84.0.
This is retained REA/Ghidra instruction evidence and bounded synthetic replay.
The 9950X3D is unavailable, and its installed BIOS remains unknown.
**No additional physical unit or hardware measurement is established.**

The [counter-reference proof](../analysis/tools/firmware-granite-counter-reference.py)
adds a different consumer of the counter behind CCD row 6. The earlier
[producer proof](amd-granite-producer-paths.md) established its arithmetic tail;
this experiment follows acquisition, intermediate accumulation, the optional
snapshot, and that row's use of the snapshot.

## Newly composed path

MP5 `0x2d59c` obtains its configuration through the original `0x26820`
accessor. For argument zero, an enabled configuration with both blocking bytes
clear permits these three reads, in order:

| MP5-local address | Role in the checked path |
|---|---|
| `0x32001c0` | Current timer word |
| `0x187f134` | Counter later latched for CCD row 6 |
| `0x187f14c` | Auxiliary counter whose delta is included only if configuration byte `+0x1d` is nonzero |

These are synthetic register inputs, not host physical addresses or recovered
event names. The preceding interrupt-mask instruction does not establish
peripheral sampling coherence.

The same function loads float `0x1287c`, the CCD row 5 frequency model whose
GHz scale was separately traced through the documented Fmax interface in the
[frequency-model study](amd-granite-clock-models.md). For every capture it
forms a reference count by multiplying the unsigned timer delta by that model,
then by the firmware's binary32 literal `10.0`, and truncating to uint32.
Each truncated count is accumulated. A changing model therefore does not
reduce to evaluating only its last value over the complete time interval.

When its second argument is nonzero, the function publishes these four values:

| Local RAM | Arithmetic role |
|---|---|
| `0x128cc` | Accumulated counter delta times `float32(reciprocal(elapsed) * 0.1f)` |
| `0x128d0` | Accumulated truncated reference counts times the same factor |
| `0x128d4` | Gated auxiliary delta divided by the accumulated counter delta |
| `0x128d8` | The lesser of the reference rate and the counter rate plus `reference_rate * auxiliary_ratio * 0.25f` |

The expressions describe dataflow, not alternative implementations: original
binary32 operation order is retained by the replay. The capture also copies
the current timer and counter into `0x12898` and `0x128a0`, preserves the
elapsed total at `0x128bc`, and clears its four interval accumulators.
With the second argument zero, it accumulates without publishing that snapshot.

The proof then executes `0x2cae8..0x2cb6a`, including the subtraction of the
previous latched timer and counter. The resulting CCD row 6 source `0x128a8`
equals the `0x128cc` counter rate in the checked finite test domain with
synchronized baselines. The two calculations use different binary32
operation orders.

## Coverage and boundaries

There are 324 acquisition scenarios, each with two captures and a model that
changes between them, followed by the CCD row 6 consumer. The fixtures vary
timer deltas 1/8/64, models 0.125/1/4 followed by an increase of 0.125, counter
deltas 1/4/16, auxiliary deltas 0/4/16, the auxiliary gate, and normal/wrapping
starting words. Seven additional disabled configurations return without any
peripheral read or RAM mutation.

For example, two one-tick intervals with models 0.125 and 0.25 accumulate
reference counts 1 and 2. Their reference rate is approximately 0.15, not the
models' arithmetic mean 0.1875. The per-capture integer truncation is observable
even before asking what the peripheral counts mean.

Timer and counter replies, reciprocal results, and interrupt delivery are
explicit boundaries. Reciprocal denominators are positive powers of two in
these fixtures. Zero denominators, saturation, long-window accumulator
overflow, non-finite inputs and actual reciprocal approximation are not
covered. The first two counters cross uint32 wrap in selected cases; this does
not establish coherent peripheral reads or real sample freshness. Adjacent
row 8 prelude values are fixtures and do not establish that row's event.

## Counter baselines at reset and transition

The [reset and transition proof](../analysis/tools/firmware-granite-counter-reset.py)
follows `0x2d6e8`, called at `0x2e441`. The reset copies the current timer to
each core and the row 6 previous timer at `0x1289c`, and initializes that row's
previous counter at `0x128a4` to zero. It then calls `0x2d698`, which primes
the separate accumulation path with the supplied current timer, counter and
auxiliary words. The first publication after reset can therefore differ even
when the two calculations use the same elapsed interval. With a starting
counter of 64, a first result of 65 and eight elapsed ticks, the PM table exports
0.8125 for row 6 and the accumulation path reports approximately 0.0125.

The `0x2a1f3..0x2a207` sequence accumulates before a transition and primes the
accumulator again immediately afterward. The accumulator excludes the
simulated transition interval and its counter increments. Row 6 retains its
previous publication baseline and includes the full interval in the checked
cases. Reports derived from a reset or transition can use different baselines
even when both values come from the same underlying counter.

The replay uses the original reset, primer, row computation and PM scatter.
It checks 288 reset/export cases, including 216 first-window differences, seven
primer rejection cases, and 24 transition cases, including 12 divergences.
The second reset window agrees in the tested fixtures. Register words, the
transition's peripheral effects and reciprocal results are supplied by the
test. The exported row retains its existing scale and unknown physical unit.

```sh
python3 analysis/tools/firmware-granite-counter-reset.py \
  --mp5 build/firmware-input/mp5-62-54-body.bin \
  --study build/firmware-evidence/mp5/smu-study.json \
  --output build/firmware-evidence/granite-counter-reset.json
```

## Why this still does not prove GHz or percent

The new relation shows that the firmware compares a counter rate with a value
derived from its GHz model. It supplies an additional numeric consistency
constraint. It does not independently identify the timer clock or prove that
the counter increments on clock cycles. Giving a number the same arithmetic
scale as a reference model is insufficient to identify the measured physical
quantity.

The official [AMD Model 44h PPR archive](https://www.amd.com/content/dam/amd/en/documents/processor-tech-docs/programmer-references/57896.zip)
was independently downloaded for this check. Revision 3.00 identifies REFCLK
on page 31 and separately describes x86 timers on page 43 and MPERF/APERF on
page 122. Those definitions do not bind these MP5-local addresses to REFCLK,
TSC, MPERF or APERF. This study makes no such substitution.

| Reference input | SHA-256 |
|---|---|
| MP5 body | `fb5d96c17b909cc4f681523ccc931796e27c7457ba5ad637a3d4fce1c78ce556` |
| AMD `57896.zip` | `5ffaa95d1d4438afa79f8fb025f712efb29bfcbb0d0711d85df60c5151da7288` |
| Contained `57896-B0-PUB_3.00.pdf` | `643cae09d0bdae788ab090c0c4185168482b424e79f9feeced3f14c6de1817e5` |

Core rows **0/4/12**, CCD rows **0/1/2/6/8**, and common configuration words
**259/260/261/262/269** retain unverified physical units. No decoder, GUI/CLI
label, scaling, write permission or verified-unit count changes in this study.

```sh
python3 analysis/tools/firmware-granite-counter-reference.py \
  --mp5 build/firmware-input/mp5-62-54-body.bin \
  --study build/firmware-evidence/mp5/smu-study.json \
  --output build/firmware-evidence/granite-counter-reference.json
```

The script pins the firmware body and validates every retained instruction
against its original bytes. Its JSON records the study-file digest and test
trace. A local pass is independent of a future cloud validation result.
