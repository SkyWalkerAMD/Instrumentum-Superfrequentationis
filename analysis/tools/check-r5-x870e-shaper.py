#!/usr/bin/env python3
"""Compare the offline CLI against the byte-exact MP5 snapshots in the R5 replay."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib


ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "analysis" / "fixtures"
EVIDENCE = ROOT / "docs" / "validation" / "r5-x870e-b-rea.json"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def unique_fields(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("duplicate JSON field")
    return result


def table_from_masks(counts, masks):
    values = []
    for point in range(3):
        for tier in range(5):
            count = counts[tier][point]
            if not masks[tier] & (1 << point):
                count = -128 if count == 127 else count + 1
            values.append(count)
    return struct.pack("<15f", *values)


def run(cli, scratch):
    evidence = json.loads(EVIDENCE.read_bytes())
    source = evidence["fixture"]
    packed = (FIXTURES / source["file"]).read_bytes()
    assert digest(packed) == source["sha256"]
    local = zlib.decompress(packed[4:])
    assert len(local) == int.from_bytes(packed[:4], "big") and digest(local) == source["local_sha256"]
    local_path = scratch / "smu-local.bin"
    local_path.write_bytes(local)
    table_path = scratch / "mp5.bin"
    counts = []
    for tier, word in enumerate(evidence["sender_words"][:5]):
        selector, a, b, c = struct.unpack("<Bbbb", int(word, 16).to_bytes(4, "little"))
        assert selector == tier
        counts.append((a, b, c))
    checks = []

    def compare(name, masks, expected_sha, table=None):
        if table is None:
            table = table_from_masks(counts, masks)
        assert digest(table) == expected_sha, name
        table_path.write_bytes(table)
        process = subprocess.run([str(cli), "amd-curve-shaper-preview", "--smu-local",
                                  str(local_path), "--mp5-file", str(table_path)],
                                 capture_output=True, check=True)
        reply = json.loads(process.stdout, object_pairs_hook=unique_fields)
        assert reply["ok"] and reply["error"] == 0, (name, reply)
        data = reply["data"]
        upper = next((tier for tier, mask in enumerate(masks) if mask != 7), 5)
        assert data["mp5_tier_match_masks"] == masks and data["mp5_max_possible_completed_tiers"] == upper, name
        assert data["mp5_matched_points"] == sum(bin(mask).count("1") for mask in masks), name
        assert data["same_boot_verified"] is False and data["mp5_commit_verified"] is False, name
        assert data["hardware_accessed"] is False and data["mp5_capture_identity_verified"] is False, name
        checks.append(dict(case=name, table_sha256=expected_sha, matched_points=data["mp5_matched_points"],
                           tier_match_masks=data["mp5_tier_match_masks"], max_possible_completed_tiers=upper))

    for row in evidence["witness_cases"]:
        index = row["focus_tier"]
        compare(f"tier-{index}-mask-{row['masks'][index]}", row["masks"], row["table_sha256"])
    for row in evidence["sequential_stores"]:
        compare(f"store-{row['tier']}-{row['point']}", row["masks"], row["table_sha256"])
    for row in evidence["early_commits"]:
        compare(f"commit-after-{row['complete_tiers']}", row["masks"], row["table_at_rebuild_sha256"])
    for row in evidence["identical_table"]:
        compare(row["name"], [7]*5, row["final_sha256"])
    partial = (FIXTURES / "granite-shaper-mp5-partial-r5.bin").read_bytes()
    compare("tracked-partial-fixture", [7, 7, 1, 0, 0], source["torn_mp5_sha256"], partial)
    compare("complete-fixture-from-sender-words", [7]*5, source["full_mp5_sha256"])
    assert len(checks) == 70
    return dict(platform="X870E", track="B", command="amd-curve-shaper-preview",
                hardware_accessed=False, same_boot_verified=False, mp5_commit_verified=False,
                cli_subprocesses=len(checks), distinct_tables=len({r["table_sha256"] for r in checks}),
                cases=checks)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--scratch", required=True, type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("CLI comparison requires assertions")
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch, prefix="x870e-shaper-") as work:
        report = run(args.cli.resolve(), Path(work))
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2) + "\n").encode())
    print(f"{report['cli_subprocesses']} MP5 CLI comparisons, {report['distinct_tables']} distinct tables")


if __name__ == "__main__":
    main()
