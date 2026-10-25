#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Portable no-device test of the exact provider identity predicate.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/strix-provider-identity.XXXXXX")
trap 'rm -rf -- "$tmp"' EXIT HUP INT TERM
mkdir -p "$tmp/sys/bus/thunderbolt/drivers/strix_nhi" "$tmp/sys/ib/device"
ln -s "$tmp/sys/bus/thunderbolt/drivers/strix_nhi" "$tmp/sys/ib/device/driver"
# Rail group: the ib device's parent is a faux device bound to faux_driver.
mkdir -p "$tmp/sys/bus/faux/drivers/faux_driver" "$tmp/sys/devices/faux/strix_nhi-0123456789abcdef-1" \
    "$tmp/sys/devices/faux/other-1" "$tmp/sys/devices/faux/strix_nhi-fake-2" "$tmp/sys/fake/faux_driver" \
    "$tmp/sys/ib2" "$tmp/sys/ib3" "$tmp/sys/ib4"
ln -s "$tmp/sys/bus/faux/drivers/faux_driver" "$tmp/sys/devices/faux/strix_nhi-0123456789abcdef-1/driver"
ln -s "$tmp/sys/bus/faux/drivers/faux_driver" "$tmp/sys/devices/faux/other-1/driver"
ln -s "$tmp/sys/fake/faux_driver" "$tmp/sys/devices/faux/strix_nhi-fake-2/driver"
ln -s "$tmp/sys/devices/faux/strix_nhi-0123456789abcdef-1" "$tmp/sys/ib2/device"
ln -s "$tmp/sys/devices/faux/other-1" "$tmp/sys/ib3/device"
ln -s "$tmp/sys/devices/faux/strix_nhi-fake-2" "$tmp/sys/ib4/device"
# shellcheck disable=SC2086
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror ${CFLAGS:-} \
    "$here/test-identity.c" -o "$tmp/test-identity"
"$tmp/test-identity" "$tmp/sys/ib" "$tmp/sys/ib2" "$tmp/sys/ib3" "$tmp/sys/ib4"
