#!/usr/bin/env python3
"""Exercise independent host, SMU-local and MP5 inputs through the Linux CLI."""
import argparse
import errno
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib


FIXTURES = Path(__file__).resolve().parents[2] / "analysis/fixtures"
CONFIG, BASELINE, SAVED, GATE = 0x134c4, 0x4c0, 0x4cf, 0x82fd
UPLOAD, MAX_LOCAL = 0x594, 1 << 20


def fixture(tag, digest):
    packed = (FIXTURES / f"granite-shaper-upload-{tag}.qz").read_bytes()
    body = zlib.decompress(packed[4:])
    assert len(body) == int.from_bytes(packed[:4], "big")
    assert hashlib.sha256(body).hexdigest() == digest
    return body


def signed(value):
    return (value + 128) % 256 - 128


def changed(raw, at, value):
    data = bytearray(raw)
    data[at] = value
    return bytes(data)


def run(cli, scratch):
    host = fixture("host", "39e4932d88dd332d5c368e1e27a2d01e9849854a16337b61d43d7917273e137f")
    local = fixture("local", "5266293b45e92a8561d6f8d900f7407c9801e433f67c6b73b61d2adba11e5d1b")
    assert local[CONFIG:] == host[:UPLOAD] and len(local) == CONFIG + UPLOAD
    cases = []

    def case(name, host_bytes, local_bytes, table=None, error=0):
        local_path, host_path, mp5_path = (scratch / suffix for suffix in ("local.bin", "host.bin", "table.bin"))
        local_path.write_bytes(local_bytes)
        host_path.write_bytes(host_bytes)
        command = [str(cli), "amd-curve-shaper-preview", "--smu-local", str(local_path),
                   "--host-config", str(host_path)]
        if table is not None:
            mp5_path.write_bytes(table)
            command += ["--mp5-file", str(mp5_path)]
        result = subprocess.run(command, capture_output=True, text=True, timeout=30)
        assert (result.returncode == 0) == (error == 0) and not result.stderr, (name, result.stderr)
        obj = json.loads(result.stdout)
        assert obj["command"] == command[1] and obj["schema_version"] == 1
        assert obj["ok"] == (error == 0) and obj["error"] == error, (name, obj)
        data = obj["data"]
        assert data["offline"] and not data["hardware_accessed"]
        assert not any(data[key] for key in ("same_boot_verified", "origin_verified", "device_application_verified"))
        if table is not None:
            assert not data["mp5_capture_identity_verified"] and not data["mp5_commit_verified"]
        if error:
            assert not data["points"]
            assert all(data[key] is None for key in ("host_matching_baselines", "host_matching_saved_offsets",
                                                      "upload_prefix_matches", "callback_gate_byte",
                                                      "rebuild_if_feature_8_callback_runs"))
            if table is not None:
                assert data["mp5_matched_points"] is None
            cases.append({"case": name, "errno": error})
            return
        assert data["callback_gate_byte"] == local_bytes[GATE]
        assert data["rebuild_if_feature_8_callback_runs"] == (local_bytes[GATE] == 0)
        assert data["upload_prefix_matches"] == (host_bytes[:UPLOAD] == local_bytes[CONFIG:CONFIG+UPLOAD])
        assert len(data["points"]) == 15
        baseline_hits, saved_hits, mp5_hits = 0, 0, 0
        for i, point in enumerate(data["points"]):
            tier, n = divmod(i, 3)
            assert (point["tier"], point["point"]) == (tier,n)
            baseline, saved = (signed(local_bytes[CONFIG+at+i]) for at in (BASELINE,SAVED))
            host_base, host_saved = (signed(host_bytes[at+i]) for at in (BASELINE,SAVED))
            norm = min(30, max(-50, saved))
            forwarded = signed(baseline + norm)
            assert (point["baseline_count"], point["saved_count"], point["normalized_count"],
                    point["forwarded_count"], point["wrapped"]) == (
                        baseline, saved, norm, forwarded, forwarded != baseline+norm)
            assert (point["host_baseline_count"], point["host_saved_count"]) == (host_base, host_saved)
            assert (point["baseline_matches"], point["saved_offset_matches"]) == (baseline == host_base, saved == host_saved)
            baseline_hits += point["baseline_matches"]
            saved_hits += point["saved_offset_matches"]
            if table is not None:
                receiver, = struct.unpack_from("<f", table, 4*(5*n+tier))
                assert point["mp5_count"] == receiver and point["mp5_matches"] == (receiver == forwarded)
                mp5_hits += point["mp5_matches"]
        assert (data["host_matching_baselines"], data["host_matching_saved_offsets"]) == (baseline_hits, saved_hits)
        if table is not None:
            assert data["mp5_matched_points"] == mp5_hits
        row = {"case": name, "baseline_matches": baseline_hits, "saved_matches": saved_hits,
               "upload_prefix_matches": data["upload_prefix_matches"]}
        if table is not None:
            row["mp5_matches"] = mp5_hits
        cases.append(row)
        return baseline_hits, saved_hits, data["upload_prefix_matches"], mp5_hits

    for size in (UPLOAD, 0x598, 0x59c):
        tail = bytes(range(0x80, 0x80+size-UPLOAD))
        assert case(f"allocation-tail-{size:x}", host[:UPLOAD]+tail, local)[:3] == (15, 15, True)
    assert case("callback-gate-independent", host, changed(local, GATE, 0))[:3] == (15, 15, True)
    assert case("last-transferred-byte", changed(host, UPLOAD-1, host[UPLOAD-1]^1), local)[:3] == (15, 15, False)
    assert case("maximum-local-image", host, local.ljust(MAX_LOCAL, b"\xf0"))[:3] == (15, 15, True)

    # Two different captured configurations produce the very same canonical
    # receiver table, via the SMU clamp at point 0 and signed wrap at point 1.
    def host_configuration(first, second):
        result = bytearray(host)
        result[BASELINE:SAVED+15] = bytes(30)
        for i, (base, value) in enumerate((first, second)):
            result[BASELINE+i], result[SAVED+i] = base & 255, value & 255
        return bytes(result)

    a = host_configuration((1,29), (127,1))
    b = host_configuration((0,31), (-128,0))
    pre_a, pre_b = local[:CONFIG]+a[:UPLOAD], local[:CONFIG]+b[:UPLOAD]
    normalized_b = changed(pre_b, CONFIG+SAVED, 30)
    receiver = bytearray(60)
    struct.pack_into("<f", receiver, 0, 30)
    struct.pack_into("<f", receiver, 20, -128)
    assert case("a-before-rebuild", a, pre_a, receiver) == (15, 15, True, 15)
    assert case("b-before-rebuild", b, pre_b, receiver) == (15, 15, True, 15)
    assert case("a-host-b-local-a-receiver", a, pre_b, receiver) == (13, 13, False, 15)
    assert case("b-host-a-local-b-receiver", b, pre_a, receiver) == (13, 13, False, 15)
    assert case("b-after-rebuild-normalized", b, normalized_b, receiver) == (15, 14, False, 15)
    swapped = bytearray(receiver)
    swapped[:4], swapped[20:24] = receiver[20:24], receiver[:4]
    assert case("swapped-receiver-slots", a, pre_b, swapped) == (13, 13, False, 13)

    for size in (0x593, 0x595, 0x597, 0x599, 0x59b, 0x59d):
        case(f"invalid-host-length-{size:x}", host[:size].ljust(size, b"x"), pre_b, receiver,
             -errno.EFBIG if size > 0x59c else -errno.EINVAL)
    case("truncated-local", a, pre_b[:-1], receiver, -errno.EINVAL)
    case("oversized-local", a, pre_b.ljust(MAX_LOCAL+1,b"x"), receiver, -errno.EFBIG)
    case("truncated-mp5", a, pre_b, receiver[:-1], -errno.EINVAL)
    case("oversized-mp5", a, pre_b, receiver+b"x", -errno.EFBIG)
    bad = bytearray(receiver)
    struct.pack_into("<I", bad, 56, 0x80000000)
    case("noncanonical-negative-zero", a, pre_b, bad, -errno.EINVAL)

    return {"platform":"X870E", "command":"amd-curve-shaper-preview", "hardware_accessed":False,
            "same_boot_verified":False, "mp5_commit_verified":False,
            "cli_subprocesses":len(cases), "accepted":sum("errno" not in c for c in cases),
            "rejected":sum("errno" in c for c in cases),
            "collision_receiver_sha256":hashlib.sha256(receiver).hexdigest(), "cases":cases}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path, metavar="OCTOOL_CLI")
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    if not __debug__:
        parser.error("Assertions must be enabled")
    with tempfile.TemporaryDirectory(dir=args.scratch) as folder:
        result = run(args.cli.resolve(), Path(folder))
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
