"""Rebuild each R7 inventory from fixed originals and compare the archived bytes."""

import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[2]
SOURCES = ROOT / "analysis/tools/r7_panel_inventory"
PLATFORMS = ("wrx90", "w790", "w890", "trx50", "z790", "x870e")


def check(platform):
    report = ROOT / f"docs/validation/r7-{platform}-inventory.json"
    stages = {
        "w790": [("qtreplay.py",), ("peqt.py",), ("routes.py",),
                 ("inventory.py", "--check", str(report))],
        "trx50": [("finish.py", "--check", str(report))],
        "x870e": [("inventory.py", "--check", str(report))],
    }.get(platform, [("inventory.py", "--check")])
    scratch = ROOT / ".tmp-codex"
    scratch.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=f"r7-inventory-{platform}-", dir=scratch) as folder:
        env = dict(os.environ, OCTOOL_R7_INVENTORY_WORK=folder, TEMP=folder,
                   TMP=folder, TMPDIR=folder, PYTHONDONTWRITEBYTECODE="1", PYTHONUTF8="1")
        for program, *arguments in stages:
            subprocess.run([sys.executable, "-B", str(SOURCES / platform / program), *arguments],
                           check=True, cwd=ROOT, env=env)
    print(f"{platform}: {hashlib.sha256(report.read_bytes()).hexdigest()}  {report.name}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("platforms", nargs="*", metavar="PLATFORM",
                        help="one or more of " + ", ".join(PLATFORMS))
    arguments = parser.parse_args()
    for name in arguments.platforms or PLATFORMS:
        if name not in PLATFORMS:
            parser.error(f"unknown platform {name!r}")
        check(name)
