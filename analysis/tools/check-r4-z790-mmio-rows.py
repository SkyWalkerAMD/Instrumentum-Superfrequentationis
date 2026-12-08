#!/usr/bin/env python3
"""Compare the four MMIO rows reported by the offline CLI with original ELF replay."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile


def padded(value, digits):
    return f"0x{int(value, 16):0{digits}x}"


def capture(case):
    absent = "0xffffffffffffffff"
    result = {
        "format": "octool-intel-adl-mmio-rows-v1", "cpu": "intel-06_b7", "host_bridge": "8086:a700",
        "rtl": [absent if int(case["bank"], 16) else "0x0000000000000000", absent, absent, absent],
        "mmio_reads": [],
    }
    for index, native in enumerate(case["rows"]):
        call = {"field": native["field"], "offset": padded(native["offset"], 8)}
        source = case["inputs"][index] if index < len(case["inputs"]) else {}
        if case["mode"] == "kmod":
            record = {"completion_reads": [padded(word, 16) for word in source.get("completion_reads", [])]}
            if source.get("returned_word") is not None:
                record["returned_word"] = padded(source["returned_word"], 16)
            if source.get("request_status") is not None:
                record["request_status"] = source["request_status"]
            call["kmod_result"] = record
        elif source["mapping"] == "mapped":
            call["raw"] = padded(source["word"], 8)
        elif source["mapping"] == "null_mapping":
            call["mapping_failed"] = True
        else:
            assert source["mapping"] == "mapping_result_missing"
            call["mapping_unobserved"] = True
        result["mmio_reads"].append(call)
    return result


def compare(case, result):
    fields = result["fields"]
    assert len(fields) == 4 and not result["set_text_observed"]
    assert all(row["display"] is None for row in fields), case["case"]
    for index, native in enumerate(case["rows"]):
        field = fields[index]
        assert (field["name"], int(field["offset"], 16), field["buffered"], field["confirmed"]) == (
            native["field"], int(native["offset"], 16), native["display"], native["confirmed"]
        ), (case["case"], native, field)
        if "completion_reads_consumed" in native:
            assert field["samples_consumed"] == native["completion_reads_consumed"], (case["case"], field)
    for field in fields[len(case["rows"]):]:
        assert field["buffered"] is None and not field["confirmed"], (case["case"], field)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("replay", type=Path)
    parser.add_argument("--scratch", type=Path, required=True)
    args = parser.parse_args()
    cases = json.loads(args.replay.read_text(encoding="utf-8"))["cases"]
    args.scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.scratch) as temp:
        path = Path(temp) / "mmio-rows.json"
        for case in cases:
            path.write_text(json.dumps(capture(case)), encoding="utf-8")
            raw = subprocess.check_output([str(args.cli.resolve()), "intel-memory-decode", "--file", str(path)])
            response = json.loads(raw)
            assert response["ok"], case["case"]
            compare(case, response["data"]["memory"])
    print(f"{len(cases)} Z790 MMIO groups matched the original instruction replay")


if __name__ == "__main__":
    main()
