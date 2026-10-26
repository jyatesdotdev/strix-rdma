#!/usr/bin/env bash
# Build the strix-rdma module set on a Fedora 7.2.x host (7.2.8 since
# 2026-10-25). Clones the running kernel's stable tag, applies kernel/core
# (MSI-X flush, ring statistics, batched doorbells) and kernel/verbs (native
# path ownership, strix_nhi), and builds thunderbolt, thunderbolt-net and
# thunderbolt_stream (stock sources, rebuilt against the patched core's symbol
# versions) plus strix_nhi, with a version string matching the running kernel
# exactly. The retired zero-copy series (kernel/zerocopy) is not applied.
set -euo pipefail

KREL=$(uname -r)          # 7.2.8-100.fc43.x86_64
BASE=${KREL%%-*}          # 7.2.8
LOCALVER=-${KREL#*-}      # -100.fc43.x86_64
SRC=${SRC:-$HOME/src/linux-stable}
CORE_PATCHES=$(cd "$(dirname "$0")/../core" && pwd)
VERBS_PATCHES=$(cd "$(dirname "$0")/../verbs" && pwd)

if ! git -C "$SRC" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    if [ -e "$SRC" ] &&
       [ -n "$(find "$SRC" -mindepth 1 -maxdepth 1 -print -quit 2>/dev/null)" ]; then
        echo "error: SRC exists but is not a Git worktree: $SRC" >&2
        exit 1
    fi
    mkdir -p "$(dirname "$SRC")"
    git clone --depth 1 --branch "v$BASE" \
        https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git "$SRC"
fi
cd "$SRC"

if ! git diff-index --quiet HEAD --; then
    echo "error: kernel source tree has uncommitted changes" >&2
    exit 1
fi

apply_series() {
    for patch in "$@"; do
        # RFC 2822 Subject headers may be folded across continuation lines.
        subject=$(awk '
            function emit() {
                if (!emitted) {
                    print subject
                    emitted = 1
                }
            }
            /^Subject: / {
                subject = substr($0, 10)
                collecting = 1
                next
            }
            collecting && /^[ \t]/ {
                sub(/^[ \t]+/, " ")
                subject = subject $0
                next
            }
            collecting { emit(); exit }
            END { if (collecting) emit() }
        ' "$patch" | sed -E 's/^\[PATCH[^]]*\] //')
        if [ -z "$subject" ]; then
            echo "error: no Subject found in $patch" >&2
            exit 1
        fi
        # Do not use grep -q under pipefail: an early match can SIGPIPE
        # git-log and make an applied patch look absent.
        if git log -64 --format=%s | grep -Fx "$subject" >/dev/null; then
            echo "== already applied: $subject"
            continue
        fi
        echo "== applying: $subject"
        git -c user.name=builder -c user.email=builder@localhost am "$patch"
    done
}

apply_series "$CORE_PATCHES"/*.patch
apply_series "$VERBS_PATCHES"/0001-thunderbolt-native-path-lifetime.patch \
             "$VERBS_PATCHES"/0002-RDMA-add-opt-in-native-NHI-software-verbs.patch

cp "/boot/config-$KREL" .config
scripts/config --module CONFIG_USB4_STREAM
# The core's native path code is compiled only with strix_nhi configured.
scripts/config --module CONFIG_INFINIBAND_STRIX_NHI
scripts/config --disable CONFIG_LOCALVERSION_AUTO
# unsigned is fine where Secure Boot is off; max2 signs explicitly (host-sign.sh)
scripts/config --disable CONFIG_MODULE_SIG_ALL
make olddefconfig LOCALVERSION="$LOCALVER"
grep -qx 'CONFIG_INFINIBAND_STRIX_NHI=m' .config || {
    echo "error: CONFIG_INFINIBAND_STRIX_NHI did not survive olddefconfig (dependencies?)" >&2
    exit 1
}

REL=$(make -s kernelrelease LOCALVERSION="$LOCALVER")
if [ "$REL" != "$KREL" ]; then
    echo "error: kernelrelease '$REL' != running '$KREL'" >&2
    exit 1
fi

make -j"$(nproc)" modules_prepare LOCALVERSION="$LOCALVER"
[ -e "/usr/src/kernels/$KREL/Module.symvers" ] && cp "/usr/src/kernels/$KREL/Module.symvers" .

make -j"$(nproc)" M=drivers/thunderbolt modules LOCALVERSION="$LOCALVER"
# The patched core changes symbol versions: its dependents link against the
# Module.symvers just built, not the stock one.
make -j"$(nproc)" M=drivers/net/thunderbolt modules LOCALVERSION="$LOCALVER" \
    KBUILD_EXTRA_SYMBOLS="$SRC/drivers/thunderbolt/Module.symvers"
make -j"$(nproc)" M=drivers/infiniband/hw/strix_nhi modules LOCALVERSION="$LOCALVER" \
    KBUILD_EXTRA_SYMBOLS="$SRC/drivers/thunderbolt/Module.symvers"

echo "== built modules:"
ls -l drivers/thunderbolt/thunderbolt.ko drivers/thunderbolt/thunderbolt_stream.ko \
      drivers/net/thunderbolt/thunderbolt_net.ko drivers/infiniband/hw/strix_nhi/strix_nhi.ko
echo "== vermagic: $(modinfo -F vermagic drivers/thunderbolt/thunderbolt.ko)"
