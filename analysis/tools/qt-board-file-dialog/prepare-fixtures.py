#!/usr/bin/env python3
"""Materialize R1–R4 desktop inputs from the checked-in simulation fixtures."""
import argparse
import hashlib
from pathlib import Path
import shutil
import struct
import zlib


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    source = Path(__file__).resolve().parents[2] / "fixtures"
    args.output.mkdir(parents=True, exist_ok=True)
    for pattern in ("board-*.json", "w790-rails-refresh.json", "z790-*.json", "granite-hob-pm-*",
                    "granite-apob-pair-r4.*", "legacy-tr5-first-apply.json", "legacy-wrx90e-panel.json"):
        for path in source.glob(pattern):
            shutil.copyfile(path, args.output / path.name)

    for tag, filename, digest in (
        ("feature-mask-fresh", "x870e-simulated-save-area.bin", "b392cd155ddeb786a46931e5ac184b3d90f14a60a95b74904d79537ad4d383d4"),
        ("feature-mask-reversed", "x870e-reversed-save-area.bin", "d4612850c5647853426766b710bf72068a852fdc995276a307f34a9d9a59555a"),
        ("upload-host", "x870e-host.bin", "39e4932d88dd332d5c368e1e27a2d01e9849854a16337b61d43d7917273e137f"),
        ("upload-local", "x870e-smu-local.bin", "5266293b45e92a8561d6f8d900f7407c9801e433f67c6b73b61d2adba11e5d1b"),
    ):
        packed = (source / f"granite-shaper-{tag}.qz").read_bytes()
        raw = zlib.decompress(packed[4:])
        if len(raw) != int.from_bytes(packed[:4], "big") or hashlib.sha256(raw).hexdigest() != digest:
            raise ValueError(f"Unexpected capture for {tag}")
        (args.output / filename).write_bytes(raw)

    # Three MP5 points, each holding the five tiers. This independent simulated
    # table pairs with upload-local; the GUI result is not used to construct it.
    values = (-91, -49, -7, 35, 77, -77, -35, 7, 49, 91, -63, -21, 21, 63, 105)
    (args.output / "x870e-mp5-table.bin").write_bytes(struct.pack("<15f", *values))


if __name__ == "__main__":
    main()
