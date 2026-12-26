#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build and run all 13 standalone R9 GUI QtTest suites (r9_d01..r9_d13) under
# real Linux Qt5 (QT_QPA_PLATFORM=offscreen by default) with -Wall -Wextra -Werror.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
build_dir="$root/build/r9-gui-tests"
results_dir=""
qmake_bin="${QMAKE:-}"
jobs="${JOBS:-}"
platform="${QT_QPA_PLATFORM:-offscreen}"
filter_regex=""
build_only=0
timeout_sec="${TEST_TIMEOUT_SEC:-180}"

usage() {
    cat <<'EOF'
Usage: port/ci/run-r9-gui-tests.sh [options]
  --build-dir <dir>    Shadow build directory (default: build/r9-gui-tests)
  --results-dir <dir>  Output directory for per-suite logs, JUnit XML & summary.json
  --qmake <path>       Explicit qmake binary (default: auto-detect Qt5 qmake)
  --jobs <N>           Parallel make jobs (default: nproc)
  --platform <qpa>     QT_QPA_PLATFORM value (default: offscreen)
  --filter <regex>     Optional ERE filter on suite names (e.g. 'r9_d0[12]')
  --timeout <sec>      Per-suite timeout in seconds (default: 180)
  --build-only         Configure and compile all 13 suites without running them
  -h, --help           Show this help
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --build-dir)   build_dir=${2:?--build-dir requires a path}; shift 2 ;;
        --results-dir) results_dir=${2:?--results-dir requires a path}; shift 2 ;;
        --qmake)       qmake_bin=${2:?--qmake requires a path}; shift 2 ;;
        --jobs)        jobs=${2:?--jobs requires an integer}; shift 2 ;;
        --platform)    platform=${2:?--platform requires a value}; shift 2 ;;
        --filter)      filter_regex=${2:?--filter requires a regex}; shift 2 ;;
        --timeout)     timeout_sec=${2:?--timeout requires seconds}; shift 2 ;;
        --build-only)  build_only=1; shift ;;
        -h|--help)     usage; exit 0 ;;
        *)             echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [ -z "$jobs" ]; then
    if command -v nproc >/dev/null 2>&1; then
        jobs=$(nproc)
    else
        jobs=2
    fi
fi

# Resolve Qt5 qmake cleanly across Ubuntu 20.04, Ubuntu 24.04, EL8/EL9, and static SDKs.
if [ -z "$qmake_bin" ]; then
    for cand in /usr/lib/qt5/bin/qmake qmake-qt5 qmake /opt/octool-qt/bin/qmake; do
        if command -v "$cand" >/dev/null 2>&1; then
            cand_path=$(command -v "$cand")
            if QT_SELECT=qt5 "$cand_path" -query QT_VERSION 2>/dev/null | grep -q '^5\.'; then
                qmake_bin=$cand_path
                break
            fi
        fi
    done
fi

if [ -z "$qmake_bin" ]; then
    echo "ERROR: Qt5 qmake not found (checked /usr/lib/qt5/bin/qmake, qmake-qt5, qmake, /opt/octool-qt/bin/qmake)." >&2
    exit 1
fi

export QT_SELECT=qt5
qt_version=$("$qmake_bin" -query QT_VERSION)
if [[ ! "$qt_version" =~ ^5\. ]]; then
    echo "ERROR: Expected Qt 5.x from $qmake_bin, got QT_VERSION=$qt_version" >&2
    exit 1
fi

mkdir -p "$build_dir"
build_dir=$(cd "$build_dir" && pwd)
if [ -z "$results_dir" ]; then
    results_dir="$build_dir/results"
fi
mkdir -p "$build_dir/bin" "$results_dir"
results_dir=$(cd "$results_dir" && pwd)

echo "=== R9 GUI QtTest Build & Runner ==="
echo "Repo root   : $root"
echo "Build dir   : $build_dir"
echo "Results dir : $results_dir"
echo "qmake       : $qmake_bin (Qt $qt_version)"
echo "Compiler    : $(g++ --version | head -n 1)"
echo "Jobs        : $jobs"
echo "QPA platform: $platform"

# Recursive qmake up front avoids parallel .qmake.stash races during make -j.
(
    cd "$build_dir"
    "$qmake_bin" -r "$root/gui/tests/r9_gui_tests.pro" \
        CONFIG+=release CONFIG-=debug
    make -j"$jobs"
)

suites=(
    r9_d01_gui_test
    r9_d02_gui_test
    r9_d03_gui_test
    r9_d04_gui_test
    r9_d05_gui_test
    r9_d06_gui_test
    r9_d07_gui_test
    r9_d08_gui_test
    r9_d09_gui_test
    r9_d10_gui_test
    r9_d11_gui_test
    r9_d12_gui_test
    r9_d13_gui_test
)

for name in "${suites[@]}"; do
    if [ ! -x "$build_dir/bin/$name" ]; then
        echo "ERROR: Expected compiled test binary missing: $build_dir/bin/$name" >&2
        exit 1
    fi
done

echo "All 13 R9 GUI test binaries compiled cleanly with -Wall -Wextra -Werror."

if [ "$build_only" -eq 1 ]; then
    exit 0
fi

xdg_dir=$(mktemp -d "${TMPDIR:-/tmp}/octool-r9-gui-xdg.XXXXXX")
chmod 700 "$xdg_dir"
cleanup() {
    rm -rf -- "$xdg_dir"
}
trap cleanup EXIT

total=0
passed=0
failed=0
failed_suites=()
status_tsv="$results_dir/suite-status.tsv"
: > "$status_tsv"

for name in "${suites[@]}"; do
    if [ -n "$filter_regex" ] && ! [[ "$name" =~ $filter_regex ]]; then
        continue
    fi
    total=$((total + 1))
    bin="$build_dir/bin/$name"
    txt_log="$results_dir/$name.txt"
    xml_log="$results_dir/$name.xml"

    echo ""
    echo "--- Running $name (QT_QPA_PLATFORM=$platform) ---"
    start_s=$(date +%s)
    set +e
    QT_QPA_PLATFORM="$platform" \
    OCTOOL_SUPPRESS_DIALOGS=1 \
    XDG_RUNTIME_DIR="$xdg_dir" \
    timeout --kill-after=15 "$timeout_sec" \
        "$bin" -o "$txt_log,txt" -o "$xml_log,xunitxml" -o -,txt
    rc=$?
    set -e
    end_s=$(date +%s)
    elapsed=$((end_s - start_s))

    printf '%s\t%d\t%d\n' "$name" "$rc" "$elapsed" >> "$status_tsv"
    if [ "$rc" -eq 0 ]; then
        passed=$((passed + 1))
        echo "[PASS] $name (${elapsed}s)"
    else
        failed=$((failed + 1))
        failed_suites+=("$name(rc=$rc)")
        echo "[FAIL] $name (rc=$rc, ${elapsed}s)" >&2
    fi
done

if [ -z "$filter_regex" ] && [ "$total" -ne 13 ]; then
    echo "ERROR: Expected 13 suites executed, got $total" >&2
    exit 1
fi

if command -v python3 >/dev/null 2>&1; then
    python3 - "$status_tsv" "$results_dir/summary.json" "$qt_version" "$platform" <<'PY'
import json, pathlib, sys
tsv_path, out_path, qt_ver, qpa = sys.argv[1:5]
rows = []
for line in pathlib.Path(tsv_path).read_text(encoding="utf-8").splitlines():
    if not line.strip():
        continue
    name, rc, secs = line.split("\t")
    rows.append({"suite": name, "exit_code": int(rc), "passed": int(rc) == 0, "duration_sec": int(secs)})
summary = {
    "qt_version": qt_ver,
    "qpa_platform": qpa,
    "total_suites": len(rows),
    "passed_suites": sum(1 for r in rows if r["passed"]),
    "failed_suites": sum(1 for r in rows if not r["passed"]),
    "suites": rows,
}
pathlib.Path(out_path).write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
PY
fi

echo ""
echo "=== R9 GUI QtTest Summary (Qt $qt_version, $platform) ==="
echo "Total: $total | Passed: $passed | Failed: $failed"

if [ "$failed" -ne 0 ]; then
    echo "FAILED SUITES: ${failed_suites[*]}" >&2
    exit 1
fi
