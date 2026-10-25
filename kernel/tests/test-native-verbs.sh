#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d "${TMPDIR:-/tmp}/strix-native-tests.XXXXXX")
trap 'rm -rf -- "$tmp"' EXIT HUP INT TERM
cc=${CC:-cc}
# Optional sanitizer flags are supplied by the caller, not assumed portable.
for test in wire order engine; do
    # CFLAGS intentionally permits normal compiler flag word splitting.
    # shellcheck disable=SC2086
    "$cc" -std=gnu11 -Wall -Wextra -Werror ${CFLAGS:-} \
        "$here/test-native-$test.c" -o "$tmp/test-$test"
    "$tmp/test-$test"
done
CC="$cc" sh "$here/test-native-objects.sh"
CC="$cc" sh "$here/test-native-ring.sh"
sh "$here/../verbs/generate-patch.sh" > "$tmp/native.patch"
cmp "$tmp/native.patch" "$here/../verbs/0002-RDMA-add-opt-in-native-NHI-software-verbs.patch"
printf 'ok - generated kernel patch exactly matches canonical sources\n'
# The core pre-fills the legacy write commands (ALLOC_PD, REG_MR, MODIFY_QP,
# QUERY_DEVICE, ...); plain assignment would disable them for libibverbs.
grep -F 'd->ib.uverbs_cmd_mask |= BIT_ULL(IB_USER_VERBS_CMD_POST_SEND)' "$here/../verbs/main.c" >/dev/null
if grep -E 'uverbs_cmd_mask[[:space:]]*=' "$here/../verbs/main.c" "$tmp/native.patch" >/dev/null; then
    echo 'uverbs_cmd_mask must be extended with |=, never assigned' >&2; exit 1
fi
printf 'ok - uverbs_cmd_mask extends the core default write commands\n'
# Source-contract checks only (no kernel runtime): netdev and poller lifetime.
main=$here/../verbs/main.c
awk '
 /^static int sn_net_event\(/ { f=1 }
 f && /event == NETDEV_UNREGISTER\) ib_device_set_netdev\(&d->ib, NULL, 1\);/ { core=1 }
 f && /l->netdev = NULL;/ { own=1 }
 f && /event == NETDEV_UNREGISTER\) dev_put\(netdev\);/ { if (!core || !own) exit 1; passed=1; exit }
 END { if (!passed) exit 1 }
' "$main"
awk '
 /^static int sn_probe_single\(/ { f=1 }
 f && /ib_device_set_netdev\(&d->ib, l->netdev, 1\)/ { set=1 }
 f && /register_netdevice_notifier\(/ { if (!set) exit 1; passed=1; exit }
 END { if (!passed) exit 1 }
' "$main"
awk '
 /^static void sn_remove_single\(/ { f=1 }
 f && /kthread_stop\(d->thread\)/ { stopped=1 }
 f && /sn_rings_stop\(l\)/ { if (!stopped) exit 1 }
 f && /ib_unregister_device\(/ { if (!stopped) exit 1 }
 f && /ib_dealloc_device\(/ { if (!stopped) exit 1; passed=1; exit }
 END { if (!passed) exit 1 }
' "$main"
printf 'ok - netdev released on NETDEV_UNREGISTER; poller stopped before ring teardown (source contract)\n'
# A reboot must quiesce the poller and the DMA rings before the NHI below them
# shuts down (thunderbolt_net does the same), and must never wait on the core
# lock without bound: a 2026-10-12 reboot hung in that path.
grep -q '\.shutdown = sn_shutdown' "$main"
awk '
 /^static void sn_shutdown\(/ { f=1 }
 f && /kthread_stop\(d->thread\)/ { stopped=1 }
 f && /sn_rings_stop\(l\)/ { if (!stopped || $0 !~ /--tries/) exit 1; rings=1 }
 f && /^}/ { if (rings) passed=1; exit }
 END { if (!passed) exit 1 }
' "$main"
# Grouped, the first member to shut down does the same for the whole group.
awk '
 /^static void sn_shutdown_grouped\(/ { f=1 }
 f && /kthread_stop\(d->thread\)/ { stopped=1 }
 f && /sn_rings_stop\(x\)/ { if (!stopped) exit 1; rings=1 }
 f && /--tries/ { if (!rings) exit 1; bounded=1 }
 f && /^}/ { if (bounded) passed=1; exit }
 END { if (!passed) exit 1 }
' "$main"
printf 'ok - reboot quiesces the poller and the rings first, with a bounded wait, grouped too (source contract)\n'
# Grouped remove: the link is unpublished only with the poller parked, and its
# paths are released after, never under a held lock across the wait.
awk '
 /^static void sn_remove_grouped\(/ { f=1 }
 f && /sn_poller_park\(d\)/ { parked=1 }
 f && /sn_link_detach\(d, l\)/ { if (!parked) exit 1; detached=1 }
 f && /sn_poller_unpark\(d\)/ { if (!detached) exit 1; unparked=1 }
 f && /sn_rings_stop\(l\)/ { if (!unparked) exit 1 }
 f && /msleep\(1\)/ { if (!unparked) exit 1; passed=1 }
 f && /^}/ { exit }
 END { if (!passed) exit 1 }
' "$main"
awk '
 /^static void sn_remove_grouped\(/ { f=1 }
 f && /mutex_unlock\(&d->lock\);/ { unlocked=1 }
 f && /msleep\(1\)/ { if (!unlocked) exit 1; passed=1; exit }
 END { if (!passed) exit 1 }
' "$main"
printf 'ok - grouped remove unpublishes the link with the poller parked, then releases paths unlocked (source contract)\n'
# sn_rings_stop() is retried on EAGAIN (hot unplug makes that routine), so it
# must stop each ring pair only while that pair runs: tb_ring_stop() WARNs on
# a ring already stopped (seen on hardware, 2026-10-12 hot-unplug test).
awk '
 /^int sn_rings_stop\(/ { f=1 }
 f && /if \(l->data_rings_started\)/ { guard=1 }
 f && /tb_ring_stop\(l->data_(tx|rx)_ring\)/ { if (!guard) exit 1; n++ }
 f && /^}/ { if (n == 2) passed=1; exit }
 END { if (!passed) exit 1 }
' "$here/../verbs/ring.c"
printf 'ok - sn_rings_stop stops the data rings only while they run (source contract)\n'
# A polling control RX ring is stopped only unmasked, with its vector held off
# (tb_ring_stop() warns on a masked one: seen on hardware, 2026-10-25).
! grep -q 'tb_ring_stop(l->rx_ring)' "$here/../verbs/ring.c"
awk '
 /^static void sn_ctl_rings_stop\(/ { f=1 }
 f && /disable_irq\(rx->irq\)/ { off=1 }
 f && /tb_ring_poll_complete\(rx\)/ { if (!off) exit 1; unmasked=1 }
 f && /tb_ring_stop\(rx\)/ && !stopped { if (!unmasked) exit 1; stopped=1 }
 f && /enable_irq\(rx->irq\)/ { if (!stopped) exit 1; passed=1; exit }
 END { if (!passed) exit 1 }
' "$here/../verbs/ring.c"
printf 'ok - a polling control RX ring is unmasked, vector held off, before it stops (source contract)\n'
# The dynamic session handshake must be wire-carried: no DATA property blob,
# handshake frames gated on local paths only, one-shot static rendezvous.
if grep -F 'tb_property_add_data(dir, "session"' "$main" "$tmp/native.patch" >/dev/null; then
    echo 'session DATA property must not return; handshake is wire-carried' >&2; exit 1
fi
awk '
 /^int sn_link_send\(/ { f=1 }
 f && /bool hs = h->opcode >= SN_HELLO && h->opcode <= SN_BIND_ACK;/ { hs=1 }
 f && /hs \? !sn_local_ready\(&d->ready\) : !sn_ready\(&d->ready\)/ { if (hs) { passed=1; exit } }
 END { if (!passed) exit 1 }
' "$here/../verbs/ring.c"
grep -F 'tb_property_add_immediate(dir, "rxhop", l->in_hop)' "$main" >/dev/null
printf 'ok - wire handshake: no DATA property, handshake gate, static rxhop rendezvous (source contract)\n'
