#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Execute production data-ring submission bodies against deterministic adapters.
# Not a test of real DMA, callbacks, core locking or hot-unplug lifetime.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
source=${RING_SOURCE:-$here/../verbs/ring.c}
tmp=$(mktemp -d "${TMPDIR:-/tmp}/strix-native-ring.XXXXXX")
trap 'rm -rf -- "$tmp"' EXIT HUP INT TERM
extract() {
    awk -v name="$1" '
        !body && $0 ~ ("^[a-zA-Z_].*[ *]" name "\\(") { body=1 }
        body { print; if ($0 == "}") { found=1; exit } }
        END { if (!found) exit 1 }
    ' "$source"
}
grep '^#define SN_DATA_BATCH ' "$source" > "$tmp/native-ring.inc"
for fn in sn_data_enqueue sn_data_burst sn_zdata_repost; do
    extract "$fn" >> "$tmp/native-ring.inc"
done
# shellcheck disable=SC2086
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror ${CFLAGS:-} \
    -I"$tmp" "$here/test-native-ring.c" -o "$tmp/ring"
"$tmp/ring"
