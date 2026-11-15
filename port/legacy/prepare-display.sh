#!/bin/bash
# Display-only diagnostic image. No target kernel, driver, or hardware access.
set -euo pipefail
[ "${OCTOOL_DISPOSABLE_CONTAINER:-}" = 1 ]
target=${1:?target id required}
root=$(cd "$(dirname "$0")/../.." && pwd)
. /etc/os-release
case "$target" in
    el7)
        test "$ID" = ol && test "${VERSION_ID%%.*}" = 7
        ;;
    el8|el9|el10)
        case "$ID" in rocky|almalinux|rhel) ;; *) echo "wrong image ID: $ID" >&2; exit 2;; esac
        test "${VERSION_ID%%.*}" = "${target#el}"
        ;;
    ubuntu20.04|ubuntu22.04|ubuntu24.04|ubuntu26.04)
        test "$ID" = ubuntu && test "$VERSION_ID" = "${target#ubuntu}"
        ;;
    debian11|debian12|debian13)
        test "$ID" = debian && test "${VERSION_ID%%.*}" = "${target#debian}"
        ;;
    *) echo "unknown diagnostic target: $target" >&2; exit 2;;
esac
test "$(uname -m)" = x86_64
if [ "$target" = el7 ]; then
    bash "$root/port/ci/bootstrap-el7.sh" runtime
    yum install -y gcc libstdc++ libX11-devel strace dejavu-sans-fonts which
elif command -v apt-get >/dev/null; then
    export DEBIAN_FRONTEND=noninteractive
    if [ "$target" = debian11 ]; then
        # Same signed LTS-end snapshot used by port/ci/bootstrap.sh.
        cat > /etc/apt/octool-bullseye-snapshot.list <<'EOF'
deb [check-valid-until=no] http://snapshot.debian.org/archive/debian/20260831T235959Z/ bullseye main
deb [check-valid-until=no] http://snapshot.debian.org/archive/debian-security/20260831T235959Z/ bullseye-security main
EOF
        cat > /etc/apt/apt.conf.d/99octool-snapshot <<'EOF'
Dir::Etc::sourcelist "/etc/apt/octool-bullseye-snapshot.list";
Dir::Etc::sourceparts "-";
Acquire::Retries "3";
EOF
    fi
    apt-get update
    apt-get install -y --no-install-recommends ca-certificates gcc libc6-dev libstdc++6 libx11-dev python3 passwd \
        util-linux fonts-dejavu-core strace dbus-x11 xauth
    display=$(python3 "$root/port/legacy/legacy_targets.py" --display "$target")
    if [ "$display" = xwayland ]; then
        apt-get install -y --no-install-recommends xwayland-run mutter xwayland
    else
        apt-get install -y --no-install-recommends xvfb
    fi
else
    dnf install -y dnf-plugins-core epel-release
    if [ "$ID" = rocky ]; then
        dnf config-manager --save --setopt=baseos.mirrorlist= --setopt=appstream.mirrorlist= \
            --setopt="baseos.baseurl=https://dl.rockylinux.org/pub/rocky/${target#el}/BaseOS/x86_64/os/" \
            --setopt="appstream.baseurl=https://dl.rockylinux.org/pub/rocky/${target#el}/AppStream/x86_64/os/"
        dnf clean metadata
    fi
    for repo in crb powertools; do
        if dnf repolist --all | awk '{print $1}' | grep -qx "$repo"; then
            dnf config-manager --set-enabled "$repo"
        fi
    done
    dnf install -y gcc libstdc++ libX11-devel python3 shadow-utils util-linux dejavu-sans-fonts strace \
        /usr/bin/dbus-run-session /usr/bin/xauth
    display=$(python3 "$root/port/legacy/legacy_targets.py" --display "$target")
    if [ "$display" = xwayland ]; then
        dnf install -y xwayland-run mutter xorg-x11-server-Xwayland
    else
        dnf install -y xorg-x11-server-Xvfb
    fi
fi
useradd -u 10001 -m smoke
