# Rail groups: one verbs device over two Thunderbolt links, with recovery

Status: **design v4, stage 3 implemented; on hardware except the cable-pull
gates.** `rail_group=1` (default off) makes one device per peer host over both
cables (`d79d31e` and fixes to `1802cf2`). Validated on hardware, rail groups
on: one faux-parented device per host, both links up; the grouped arm at
baseline (SEND ×5 1,940–1,944, WRITE ×5 1,907–1,915 MiB/s); failover byte-exact
on an unbind of the carrying link, a fault marked on the receiver, and a fault
on the sender's link with a burst in flight (the operation restarted on the
other cable); detach of a quarantined link under traffic; grouped shutdown.
Rail groups off: every gate and the recovery gates on the same build. **Cable
pulls (2026-10-25):** requirement 1 held for every pull, idle, during a
verified transfer and with a write in flight; requirement 4 held; requirement
2 held after idle and between-operation pulls (rejoin in about 1 s) but **not
after a pull that cut a heavy burst**: that cable's DMA path stays dead across
re-plugs until a warm reboot. Stock thunderbolt-net recovers from the same pull,
so the cause is in our stack (LOG.md, 2026-10-25). Nothing has been pushed.

## Requirements

One `ib_device` per peer host. Small operations, latency and NPU access (IOMMU
unchanged) are not regressed; SEND smoke and `write 200` stay byte-exact; the
independent-device mode (`rail_group=0`) stays available. Recovery (owner
requirement, 2026-10-24):

1. Pulling **either** cable, idle or mid-transfer, does not take the device
   down and the QP survives: in-flight operations complete over the remaining
   cable, without corruption and without an application error.
2. Re-plugging the cable rejoins it automatically: no reboot, module reload or
   application action.
3. Which cable probed first does not matter.
4. Only losing every cable ends the session (QP error); the device then goes
   with its last cable, as a single cable's device does today.

Then bandwidth: one QP spreads large SEND/WRITE over both cables' rings.

Out of scope: more than two cables per peer, striping READ, suspend/resume
(still refused), thunderbolt-net on grouped links.

## Review history

Three design-review rounds, all static, all fresh-context:

| Round | Design | Verdicts | Outcome |
|---|---|---|---|
| 1 (`5b334283`, 2026-10-24) | v1: fixed session link, promotion | protocol, lifecycle UNSOUND; performance NEEDS CHANGES | rejected |
| 2 (follow-ups) | v2: deferred recovery | repairs accepted at contract level | scope rejected by the owner: recovery is required |
| 3 (`7e409141`, Opus) | v3: session on any link, per-segment repair, in-place bilateral restart | protocol, lifecycle UNSOUND; simplicity NEEDS CHANGES | v4 below |

Round 3's blocking findings and v4's answers:

| Finding | v4 |
|---|---|
| No rule takes an up link down when the peer's incarnation changes; a one-sided restart leaves a link half-open forever | A peer nonce change, or an echo of a nonce that is not ours, on an associated link **quarantines** it. Liveness counts only frames of the current pairing |
| In-place ring and path restart is the operation that wedged a router, and v3 ran it automatically on both hosts | **No in-place restart.** A link that goes down while its service stays bound is quarantined until its service is re-probed. Re-plug re-probes through XDomain removal, which is proven on this hardware (`kernel/verbs/README.md`, hot-unplug test) |
| The QP retry budget (8 × 67 ms ≈ 0.54 s) is shorter than 1 s silence detection; retransmits never change link | Retransmits **alternate across up links**; replies go on the link the request arrived on. A one-way wedge cannot exhaust the budget while another link works |
| `SN_LINK_DOWN` was one best-effort frame that every ordering fence depended on | Per-link must-send slot, retransmitted until acknowledged; superseding attempts also carry the dead nonce themselves |
| Framed segments bound to no incarnation; per-segment repair underspecified | Stage 3 has no cross-link segments. Failure of a link **supersedes the whole attempt**: the operation restarts as attempt n+1 on a surviving link |
| Link-scoped send/receive errors still fail the QP | ENOLINK, canceled slots, repost failures and CRC/overrun on a link quarantine that link; the QP fails only when no link is up |
| Concurrent detaches (pull both) corrupt parking and free the group twice | Per-group lifecycle mutex with a park refcount; `DYING` state; the group is freed only through its kref, whose release calls `ib_dealloc_device` |
| Rendezvous work can use a removed service or attach after remove; unload can orphan a group | `get_device` on the service, a busy flag that remove waits for, a private ordered workqueue, unload order block → cancel → unregister |
| Faux name collides on re-creation; racing creators register visible devices | Name carries a serial; one ordered creator, so no race path |
| Nothing publishes the token for a pending link | Published at probe and retried by the rendezvous work |
| LINK frames count as activity: idle hosts would keepalive forever | LINK frames and session HELLOs are not activity (as `SN_CREDIT` already is) |
| Asymmetric "up" for a HELLO period drops frames sent once | Frames are **accepted** once the peer incarnation is recorded; only **sending** waits for the echo |
| RNR/STAGED/READY not attempt-tagged | Every attempt is numbered; READY, RNR and STAGED echo it and are ignored for other attempts |
| Three rings on one poller not shown feasible | Striping stages gated on measured poller CPU and compared against two independent devices striped by the application |
| Stage "wire v4 on one link" rewrote validated recovery logic it could not exercise | Reordered: recovery (whole-attempt failover) first; plans/masks only in the striping stage; every stage reruns the round-11/13 fault suites |

Decided, not deferred: a link that fails **without** its cable being pulled
(ring error, silence, peer restart while our service stays bound) stays out
until its cable is re-plugged or both services are rebound; the other cable
carries on. In-place restart may come later only as an opt-in with hardware
evidence for both restart orders.

## Architecture

```text
module: instance token T_local, groups list (sn_groups_lock),
        private ordered workqueue running the rendezvous work
group (sn_device, one per peer instance token):
    faux parent "strix_nhi-<peer token 16 hex>-<serial>"
    ib_device, PD/QP/CQ/MRs, poller, d->lock, session epochs
    lifecycle mutex, park count, attached count, state LIVE/DYING
    links[2]
link (sn_link, one per XDomain service):
    service, HopIDs, rings, slots, incarnation nonce N (drawn at probe)
    peer nonce P, state STARTING/UP/QUARANTINED, per-link control queue,
    LINK_DOWN slot, last_rx, data landing
```

## Identity and grouping

- `T_local`: 128 random nonzero bits at module load. Published at probe in each
  service's native property directory as `inst0`..`inst3` beside `rxhop`/
  `rxhop2` (probe may take `svc->lock`, never `xd->lock`). `EAGAIN` from
  `tb_service_try_native_properties_changed` is retried by the rendezvous work.
- The rendezvous work reads the peer's four words under one `svc->lock` hold
  (the core replaces `svc->remote_properties` wholesale under it). Read once,
  at rendezvous. A later change is detected from the token every
  `SN_LINK_HELLO` carries.
- Grouping key: the peer token. Equal local and peer tokens are refused.
- Grouped GIDs: `fe80::` plus the low 64 bits of each instance token. Today's
  GIDs collide on this pair (`fe80::ffff:ffff:ffff:ffff` on both hosts).
  `rail_group=0` keeps today's GIDs.

## The device and its parent

The ib_device's sysfs parent is a `faux` device, so links come and go without
the device moving. The children (the ib device, `uverbs_dev->dev.parent`,
the compat cdev's parent) hold it only until `device_del()` in
`ib_unregister_device`, so the faux device is destroyed right after that and
`ib.dev.parent` is cleared: nothing prints through the ib_device afterwards
(`ibdev_*` reads the parent). The provider
(`providers/strix_nhi/identity.h`) accepts either parent: the thunderbolt
`strix_nhi` driver, or `faux_driver` with a device name prefixed
`strix_nhi-`. Only kernel code can create such a device. The device lives
while at least one link is attached (its service bound).

## Links

**Incarnation.** `N` is drawn at probe and lives as long as the service is
bound. No ring or path is restarted in place; paths are disabled only at
service removal, as today.

**Association** is one opcode, `SN_LINK_HELLO`: token (128 bits), sender `N`,
echoed `P` (0 if none), caps. It is sent every 100 ms on every link that is not
quarantined, and at once when the recorded `P` changes. At most one is queued
per link. On receipt:

- token ≠ the group's peer token → quarantine (peer instance changed);
- recorded `P` is 0 → record `P := N_sender`;
- recorded `P` ≠ 0 and `N_sender` ≠ `P` → quarantine (peer re-probed while we did not);
- echoed value ≠ 0 and ≠ our `N` → quarantine.

**Accept and send.** A link **accepts** session and QP frames once `P` is
recorded, and **sends** them only when **up**: `P` recorded and the peer has
echoed our `N`. The peer only sends after seeing our echo, by which time our
rings exist; the first frame it sends is never dropped for a missing echo.

**Liveness.** `last_rx` is refreshed only by frames of the current pairing.
Quarantine causes: service removal; `is_unplugged` or `native_dma_stopping`;
a canceled slot, failed repost, CRC or overrun on any of the link's rings; a
token, nonce or echo mismatch; `SN_LINK_DOWN` from the peer; and silence of an
up link for 1 s. Silence counts only time the local poller actually ran (a
pass gap longer than 50 ms restarts the clock), and never quarantines the
**last** up link: the QP's own retry budget handles a dead last link.

**No TX-stall quarantine.** v4 as reviewed also quarantined a link whose
control TX frames sat 100 ms with none completing. This NHI withholds a lone
final frame for more than 67 ms (`docs/ZEROCOPY_VERBS.md`, round twelve), and
an idle grouped link sends exactly such frames, one LINK_HELLO per period: on
hardware the rule took a healthy link down at boot (2026-10-25). It is now a
counter, `link_tx_stalls`. A link that truly cannot send goes silent to the
peer, which quarantines it for silence and says so on the other link.

The platform reports link failures it sees inside a send or a ring harvest by
marking the link **faulted**; the engine quarantines it at the start of its
next pass, between steps, where the offline suite kills links. Sends on a
faulted link report `-EAGAIN`, so no caller fails the QP for it, and its rings
are no longer harvested. Without grouping, the same failures fail the QP as
before.

**MR mappings.** The two cables sit on different NHIs, so an attempt that
fails over bursts through another device: each MR holds a mapping per NHI. A
CPU MR maps on first use there (the first from the umem's own table, another
from a copy, because `dma_map_sg()` writes each device's addresses into the
entries). A grouped GPU MR is attached for every supported NHI in the system at
registration, the only time the DMA-BUF fd is at hand. A message over 2 MiB
can only go zero-copy, so this cannot wait for the striping stages.

**Quarantine** (under `d->lock`): stop the link's four rings (`tb_ring_stop`
joins the callbacks, so no DMA from it can land afterwards); mark it
QUARANTINED; fail over its in-flight work (below); arm its `SN_LINK_DOWN` on
every other up link. Paths, HopIDs and slots stay until service removal.

**`SN_LINK_DOWN`** names the dead pairing by both nonces. It lives in a
must-send slot of the device (`SN_DOWN_SLOTS`), not the coalescing control
queue, so it outlives a link whose service is removed, and is resent every
100 ms until the peer answers with the same pair flagged ACK. (v4 as reviewed
put the slot in the link, which a detach frees.) A receiver
whose current pairing matches quarantines that link; it acknowledges any
notice naming a pairing it has quarantined.

**Re-plug**: XDomain removal detaches the old link on both hosts; the new
service probes a new link with a new `N`, which rendezvouses into the
existing group (same peer token) and associates.

## Session and routing

Session epochs (`SN_HELLO`/`SN_HELLO_ACK`) and the QP binding
(`SN_BIND`/`SN_BIND_ACK`) belong to the group and are accepted on any link
that accepts. The session is ready while the epochs match and at least one
link is up; the port is ACTIVE while it is ready. It resets (QP error) only
when no link is up.

Routing:
- Each SQ attempt is **bound to one up link**: its descriptor, staged
  fragments, stripes, data burst and `SN_ZC_READ` all use that link, as one
  cable does today.
- Replies (READY, RNR, STAGED, ACK, READ replies, READ_ACK) go on the link the
  triggering frame arrived on, or on any up link if that one is down.
- Retransmissions of an attempt's **control** frames (descriptor, probe,
  READ_PROBE) alternate between up links. Every one is idempotent by sequence
  and attempt, and its reply follows it back. Data and stripes never move
  within an attempt.
- HELLO, BIND and LINK frames, and `SN_CREDIT` keepalives, are per link and
  are **not** activity.

v3 relied on a single control ring's order in places; with attempts bound to
one link, that order still holds within an attempt. Across links the causal
rules are: READY before payload, payload before ACK, ACK before the next
operation, and `SN_LINK_DOWN` before a superseding attempt on the same link
(plus the dead nonce in the attempt itself).

## Whole-attempt failover

Every SQ operation carries an **attempt** number, starting at 1, in
`ack_sequence` (zero in requests today). READY, RNR and STAGED echo it; a
reply for another attempt is ignored. `SN_ACK` stays attempt-free: a committed
operation is committed.

**When an attempt's link is quarantined** before the operation is ACKed:

1. The sender abandons the attempt. The link's rings are already stopped:
   nothing more of it is sent or lands.
2. It starts attempt n+1 from scratch (zero-copy state NONE, every offset 0)
   on a surviving up link, after that link's `SN_LINK_DOWN`. A new
   zero-copy descriptor, `SN_READ` or `SN_ZC_READ` carries the
   receiver-side nonce of the dead link as an 8-byte payload (staged data
   needs none: it never lands by DMA).
3. No surviving link: the session resets.

**Receiver** of an attempt-n+1 frame for its active inbound operation:
- If the named dead incarnation is still up locally, quarantine it first. The
  sender's word is authoritative; this makes the restart bilateral without
  depending on frame order.
- Discard the superseded attempt: its landing ring is stopped (sync the range
  for the CPU), stripes and staged assembly reset.
- Then accept the new attempt like a fresh one: arm the landing on the new
  link, answer READY(n+1).
- Already committed (replay): answer the retained ACK. Frames of a
  superseded attempt, or of a committed sequence, are dropped silently.

**READ**: an attempt arms its landing on its bound link and sends
`SN_ZC_READ` there; the responder bursts on the arrival link. On that link's
quarantine, the requester starts attempt n+1 on another link. The responder
abandons the old response (its TX ring is stopped, so it counts as posted and
drained), resets the offset and bursts on the new arrival link. The existing
staged fallback (`zc_read_staged`) still covers timeouts on a live link. A
staged reply that was mid-send restarts from offset 0.

Overwriting already landed bytes with the same bytes before completion is
harmless: RC permits retransmission, the source cannot change before
completion, and the target is unpublished until the CQE.

**Flush.** A QP flush stops and joins the data rings of every link that has
them started (never a quarantined link's freed rings), then publishes CQEs.
Data rings are reclaimed only at a QP flush, and both QPs must flush before
they can bind again (generation check), so both ends' data rings restart
before any new burst. This is today's QP-teardown sequence, validated on
hardware in rounds 9–13. Within a QP lifetime a live data ring is never
reclaimed one-sided: arming that fails after a window was posted quarantines
the link instead.

## Lifecycle

Lock order: group `lifecycle_mutex` → `sn_groups_lock` → `d->lock` → CQ lock
/ `ring_lock`. The poller never takes the lifecycle mutex. Nobody waits (park,
`kthread_stop`, `ib_unregister_device`, path-release retry, exporter fences)
while holding `sn_groups_lock` or `d->lock`.

- **Poller parking** is cooperative (`kthread_should_park()` at the loop top,
  outside `d->lock`, after every outside-lock traversal; the sleep predicate
  includes it) and refcounted under the lifecycle mutex: park on 0→1, unpark
  on 1→0. `links[]` is published with release/acquire for the lock-free
  pending hint.
- **Probe**: allocate the link (kref), HopIDs, publish properties, add to the
  pending list, queue the rendezvous work. Drvdata is the link.
- **Attach** publishes the link with a release store under `d->lock`, without
  parking: the poller sees either nothing or a complete link whose rings have
  not started. Only unpublishing needs the poller parked.
- **Rendezvous** (private ordered workqueue): for each pending, non-REMOVING
  link, take `get_device(&svc->dev)` and set `rendezvous_busy` under
  `sn_groups_lock`. Retry publishing; read the peer token and rxhops. Find the
  LIVE group for the token, or create one outside the lock (faux device,
  ib_device, poller, registration). Then, under `sn_groups_lock` nested with
  `d->lock`, re-check REMOVING, unloading and LIVE, and insert. Clear busy,
  `put_device`, wake waiters. A group created for a link that went away is
  torn down by the same work. It is the only creator.
- **Remove** (service): mark REMOVING under `sn_groups_lock`, wait until
  `rendezvous_busy` clears. Pending: unlink, release, free. Attached: under
  the group's lifecycle mutex, park; under `d->lock`, quarantine and unpublish
  the link; unpark. Then the path-release retry as today (the poller runs
  again, the link is unreachable). Under `sn_groups_lock`, decrement
  `attached`; at zero mark the group DYING and unlink it. The last detacher
  then runs `ib_unregister_device`, `kthread_stop`, `faux_device_destroy` and
  puts the group kref; its release calls `ib_dealloc_device`. Every detacher
  and rendezvous holds a group reference.
- **Shutdown** of any member, under the lifecycle mutex: once per group, stop
  the poller and every link's rings with today's bounded retry. Later removes
  find the poller gone and skip parking.
- **Unload**: set unloading, `cancel_delayed_work_sync(rendezvous)`, unregister
  the service driver (detaching every link), destroy the workqueue,
  `WARN_ON(!list_empty(groups))`.

## Striping stages (after recovery)

Requirements carried from round 3, to be designed in detail at stage 4:
- Plans in the descriptor, READY framed mask, one inbound burst per link data
  ring, initial windows. Masks are honoured by sending framed, through
  `sn_mr_copy` when the source has no CPU pointer (iomem). Every operation is
  then failover-able.
- Any link failure during a cross-link operation supersedes the **whole
  attempt** (no per-segment repair). Data segments already posted on
  surviving links finish posting; the new attempt plans around rings still
  busy with them (masked framed).
- Per-TX-ring arbitration between an SQ segment and a READ response on the
  same link.
- Gate: one-poller CPU (ms/GiB with and without spin) for three rings, compared
  against two independent devices striped by the application. A one-poller
  group may lose that comparison, in which case grouping buys recovery only.

## Tests

**Offline.** The link state machine (association, quarantine, `SN_LINK_DOWN`,
failover) lives in `protocol.c`, so the harness runs production code. The
harness gains per-link control queues and data in-flight queues, a
seeded scheduler that interleaves links while keeping each link FIFO, and
quarantine that discards a link's queued frames at the stopping end. For a
small reference workload of each operation type, inject a link failure after
every frame, on each link, with each detection order (sender first, receiver
first, both). Check byte-exact placement, exactly one CQE per side, no write
after its CQE, and that the QP survives while a link is up. Plus the
single-link cases: either side's peer incarnation changing, stale and
retransmitted `SN_LINK_DOWN`, the asymmetric accept window, LINK frames not
being activity.

**Kernel.** lockdep and KASAN for attach, detach, concurrent detach, shutdown,
unload and parking.

**Hardware, every stage:** byte-exact gates on both cables, latency against
the matched-boot baseline, SEND/WRITE ×5 with spread, 5/20 MiB exchanges (mean,
p99, p99.9, max), perftest, and the round-11/13 fault suites (`zc_send_fault`,
`zc_read_fault`, `ack_drop`). Recovery, with someone at the machines (each a
stop-and-ask gate): pull and re-plug each cable idle, mid 20 MiB exchanges and
mid `write`; pull both and re-plug both; unbind one service with its cable in.

## Wire v4 (stage 3)

`SN_VERSION` 4; a v3 peer is refused at its first frame.

| Frame | Fields and validation |
|---|---|
| `SN_LINK_HELLO` 20 | `sequence`/`ack_sequence`: token (nonzero); `src_epoch`: `N` (nonzero); `dst_epoch`: echoed `P`; `total`: caps ⊆ known; QP fields, offset, length, address, rkey, status zero. Valid on any link |
| `SN_LINK_DOWN` 21 | `src_epoch`/`dst_epoch`: the dead pairing (both nonzero); `sequence`/`ack_sequence`: token; `status`: 0 notice, 1 ACK. Accepted on a link that accepts |
| Requests (descriptors, staged fragments, stripes, `SN_READ`, `SN_ZC_READ`, `SN_READ_PROBE`) | `ack_sequence`: attempt (≥ 1); frames of a superseded attempt are dropped |
| Zero-copy descriptors, `SN_READ`, `SN_ZC_READ` with attempt > 1 | `length` 8, payload = the receiver-side nonce of the dead link. Staged data fragments do not carry it: they assemble in a kernel buffer, never by DMA into user memory, so a late fragment of the old attempt is simply dropped |
| READY, RNR, STAGED | `ack_sequence` already names the operation; the attempt moves to `offset` (zero in these today) |

## Stages

1. **Done.** Batching; DMA stopped before flush CQEs; `sn_link` extraction.
2. **Stage 3, recovery:** wire v4 above, link state machine and quarantine,
   whole-attempt failover, instance tokens and rendezvous, faux parent and
   provider identity, group lifecycle, per-link control queues, harness
   extension. `rail_group=0` stays the default until the hardware recovery
   gates pass.
3. **Stage 4, three-ring striping** (second cable framed), gated on poller CPU.
4. **Stage 5, four rings** (data on the second cable; per-NHI mappings came in
   stage 3), gated
   the same way.
5. Defaults, tuning, gufo TP2.
