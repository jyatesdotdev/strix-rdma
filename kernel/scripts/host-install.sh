#!/usr/bin/env bash
# Install the built module set into /lib/modules/$(uname -r)/updates/. Run
# after host-build.sh (and host-sign.sh on Secure Boot hosts), then bring the
# stack up with tools/scripts/strix-verbs-bringup.sh: it reloads the core from
# updates/ and loads strix_nhi, with thunderbolt_net kept out.
set -euo pipefail

KREL=$(uname -r)
LOCALVER=-${KREL#*-}
SRC=${SRC:-$HOME/src/linux-stable}
cd "$SRC"

sudo make M=drivers/thunderbolt modules_install INSTALL_MOD_DIR=updates LOCALVERSION="$LOCALVER"
sudo make M=drivers/net/thunderbolt modules_install INSTALL_MOD_DIR=updates LOCALVERSION="$LOCALVER"
sudo make M=drivers/infiniband/hw/strix_nhi modules_install INSTALL_MOD_DIR=updates LOCALVERSION="$LOCALVER"
sudo depmod -a

for m in thunderbolt thunderbolt_stream thunderbolt-net strix_nhi; do
    path=$(modinfo -n "$m")
    case "$path" in
        */updates/*) echo "ok: $m -> $path" ;;
        *) echo "error: $m resolves to $path (not updates/)" >&2; exit 1 ;;
    esac
done

echo "== installed; now: sudo tools/scripts/strix-verbs-bringup.sh"
