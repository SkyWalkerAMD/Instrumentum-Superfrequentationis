#!/usr/bin/env python3
"""Package the native CLI without Qt, display, polkit or DKMS dependencies."""
import argparse
import json
import shutil
import subprocess
import tarfile
import tempfile
from pathlib import Path
from build_packages import ROOT, copy, version, write
from check_elf import elf_info, violations

ALLOWED = {"libc.so.6", "libm.so.6", "libpthread.so.0", "libdl.so.2", "librt.so.1",
           "libstdc++.so.6", "libgcc_s.so.1", "ld-linux-x86-64.so.2"}


def stage_cli(stage, binary, floor=None):
    info = elf_info(binary)
    if floor and violations(info, floor):
        raise ValueError("CLI ABI gate failed: " + "; ".join(violations(info, floor)))
    if set(info["needed"]) - ALLOWED or info["rpaths"]:
        raise ValueError("CLI must link only the target system C/C++ runtime: " + json.dumps(info))
    if len(info["gnu_stack_flags"]) != 1 or info["gnu_stack_flags"][0] & 1:
        raise ValueError("CLI must have a non-executable stack")
    copy(binary, stage / "usr/bin/octool-cli", 0o755)
    subprocess.run(["strip", "--strip-unneeded", str(stage / "usr/bin/octool-cli")], check=True)
    copy(ROOT / "gui/LICENSE", stage / "usr/share/licenses/octool-cli/LICENSE")
    copy(ROOT / "docs/headless-cli.md", stage / "usr/share/doc/octool-cli/headless-cli.md")
    copy(ROOT / "docs/original-board-panels.md", stage / "usr/share/doc/octool-cli/original-board-panels.md")
    for pattern in ("board-*.json", "w790-rails-refresh.json", "z790-adl-timings-simulated.json",
                    "z790-tppd-sources-simulated.json", "z790-kmod-tppd-simulated.json",
                    "z790-adl-mmio-rows-simulated.json", "z790-adl-primary-simulated.json", "granite-hob-pm-*.hob",
                    "granite-hob-pm-*.pm", "granite-hob-pm-*.hoblist", "granite-apob-pair-r4.hoblist",
                    "granite-apob-pair-r4.apob", "granite-shaper-feature-mask-*.qz", "granite-shaper-upload-*.qz"):
        for fixture in (ROOT / "analysis/fixtures").glob(pattern):
            copy(fixture, stage / "usr/share/doc/octool-cli/examples" / fixture.name)
    copy(ROOT / "docs/umc-offline.md", stage / "usr/share/doc/octool-cli/umc-offline.md")
    copy(ROOT / "docs/intel-uncore-recovery.md", stage / "usr/share/doc/octool-cli/intel-uncore-recovery.md")
    copy(ROOT / "docs/ddr5-xmp-recovery.md", stage / "usr/share/doc/octool-cli/ddr5-xmp-recovery.md")
    copy(ROOT / "docs/ddr5-expo-recovery.md", stage / "usr/share/doc/octool-cli/ddr5-expo-recovery.md")
    copy(ROOT / "docs/ddr4-xmp-recovery.md", stage / "usr/share/doc/octool-cli/ddr4-xmp-recovery.md")
    copy(ROOT / "docs/spd-cas-recovery.md", stage / "usr/share/doc/octool-cli/spd-cas-recovery.md")
    copy(ROOT / "docs/spd-base-timings.md", stage / "usr/share/doc/octool-cli/spd-base-timings.md")
    copy(ROOT / "docs/spd-profile-geometry.md", stage / "usr/share/doc/octool-cli/spd-profile-geometry.md")
    copy(ROOT / "docs/spd-asymmetric.md", stage / "usr/share/doc/octool-cli/spd-asymmetric.md")
    copy(ROOT / "docs/ddr4-asymmetric.md", stage / "usr/share/doc/octool-cli/ddr4-asymmetric.md")
    copy(ROOT / "docs/intel-memory.md", stage / "usr/share/doc/octool-cli/intel-memory.md")
    copy(ROOT / "docs/intel-memory-extended.md", stage / "usr/share/doc/octool-cli/intel-memory-extended.md")
    copy(ROOT / "docs/intel-memory-refresh.md", stage / "usr/share/doc/octool-cli/intel-memory-refresh.md")
    copy(ROOT / "docs/intel-memory-temperature.md", stage / "usr/share/doc/octool-cli/intel-memory-temperature.md")
    copy(ROOT / "docs/amd-pstates-legacy.md", stage / "usr/share/doc/octool-cli/amd-pstates-legacy.md")
    copy(ROOT / "docs/amd-pstates-electrical.md", stage / "usr/share/doc/octool-cli/amd-pstates-electrical.md")
    copy(ROOT / "docs/intel-clock.md", stage / "usr/share/doc/octool-cli/intel-clock.md")
    copy(ROOT / "docs/intel-tvb.md", stage / "usr/share/doc/octool-cli/intel-tvb.md")
    copy(ROOT / "docs/turbo-thresholds.md", stage / "usr/share/doc/octool-cli/turbo-thresholds.md")
    copy(ROOT / "docs/spd-user-enhanced.md", stage / "usr/share/doc/octool-cli/spd-user-enhanced.md")
    copy(ROOT / "docs/amd-pm-recovery.md", stage / "usr/share/doc/octool-cli/amd-pm-recovery.md")
    return info


def package_deb(stage, output, ver):
    write(stage / "debian/control", "Source: octool-cli\n\nPackage: octool-cli\nArchitecture: amd64\n")
    report = subprocess.check_output(["dpkg-shlibdeps", "-O", "-e" + str(stage / "usr/bin/octool-cli")], cwd=stage, text=True)
    deps = next(line.split("=", 1)[1] for line in report.splitlines() if line.startswith("shlibs:Depends="))
    shutil.rmtree(stage / "debian")
    write(stage / "DEBIAN/control", "Package: octool-cli\nVersion: " + ver + "-1\nArchitecture: amd64\n"
          "Section: admin\nPriority: optional\nMaintainer: OCTool maintainers <octool@example.invalid>\n"
          "Depends: " + deps + "\nSuggests: octool-hwio-dkms\n"
          "Description: OCTool command-line hardware interface without a desktop\n"
          " Uses the existing OCTool core and Linux backend; no Qt or display server.\n")
    subprocess.run(["dpkg-deb", "--root-owner-group", "-Zgzip", "--build", str(stage),
                    str(output / ("octool-cli-" + ver + "-1.amd64.deb"))], check=True)


def package_rpm(stage, output, ver, workspace):
    top = workspace / "rpm"
    for name in ("SOURCES", "SPECS", "BUILD", "BUILDROOT", "RPMS", "SRPMS"):
        (top / name).mkdir(parents=True)
    with tarfile.open(top / "SOURCES" / ("octool-cli-" + ver + ".tar.gz"), "w:gz") as archive:
        archive.add(stage, arcname="octool-cli-" + ver)
    spec = top / "SPECS/octool-cli.spec"
    write(spec, (ROOT / "port/packaging/octool-cli.spec.in").read_text().replace("@VERSION@", ver))
    subprocess.run(["rpmbuild", "-bb", "--define", "_topdir " + str(top), str(spec)], check=True)
    for package in (top / "RPMS").rglob("*.rpm"):
        if "debuginfo" not in package.name and "debugsource" not in package.name:
            shutil.copy2(package, output / package.name)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--format", choices=("deb", "rpm"), required=True)
    parser.add_argument("--binary", type=Path, default=ROOT / "build/cli/octool-cli")
    parser.add_argument("--output", type=Path, default=ROOT / "dist/cli")
    parser.add_argument("--floor", choices=("el7", "el8"))
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="octool-cli-pack-") as temp:
        workspace = Path(temp)
        stage = workspace / "stage"
        stage.mkdir()
        info = stage_cli(stage, args.binary.resolve(), args.floor)
        if args.format == "deb":
            package_deb(stage, output, version())
        else:
            package_rpm(stage, output, version(), workspace)
        (output / "cli-elf.json").write_text(json.dumps(info, indent=2) + "\n")


if __name__ == "__main__":
    main()
