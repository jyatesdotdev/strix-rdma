# Rail groups: one verbs device over two Thunderbolt links

Status: rail grouping is a revised design, **not yet approved or implemented**.
The current driver still uses wire v3 and independent devices.
Only the independently useful data-ring batching prerequisite below is
implemented and hardware-validated. Grouping remains gated; nothing has been
pushed.

## Objective and evidence boundary

One `ib_device` per peer host, with its RC QP spreading large SEND, WRITE and
WRITE-with-immediate operations across two USB4 links. Keep READ on one link.
Keep the independent-device mode available. Preserve byte-exact SEND smoke and
`write 200`, small-operation latency, and NPU access: **no IOMMU changes**.

On the lab pair the links use different NHI PCI functions, `c4:00.5` and
`c4:00.6`. Independent `strix-verbs-tp2` flows on the two existing devices
achieved about 2.39 and 2.37 GB/s each way at 20 MiB. This establishes hardware
capacity, **not** one-QP throughput, one-poller capacity, or tail latency.
Measurements and previous single-link limitations: `docs/ZEROCOPY_VERBS.md`,
particularly rounds nine, eleven, twelve, eighteen, twenty and twenty-one.

The first proposal overpromised automatic failover and promotion. Those are
not prerequisites for extra bandwidth and are deferred. Initial grouped mode
will be opt-in until its gates pass. There is no claim of transparent recovery
from pulling either cable during an operation.

## Review disposition

First review workflow: `5b334283-cfd0-43da-8d4d-86b7a6e5ce82` (2026-10-24).
Protocol and lifecycle verdicts: UNSOUND; performance: NEEDS CHANGES. Three
native reviews completed; the additional Codex review failed authentication
and supplied **no review**. These were static reviews, not runtime tests.

| Finding | Disposition / revised constraint |
|---|---|
| Delayed HELLO_ACKs can pin peers to different links after rotation | Accept. No timeout rotation in the initial design. S is immutable within a device lifetime; its loss fails closed. |
| REPLAN can race READY for an older plan | Accept. Exact-plan refusal is sticky; fallback is one-way per sequence. No READY may ever have been issued for a refused plan. |
| Association epochs do not retire a restarted secondary data ring | Accept. Add link incarnation challenges; quarantine restarted secondary rings. Control association alone never re-enables D1. |
| `kthread_park()` waits forever without cooperative poller support | Accept. Explicit park acknowledgement and sleep predicate required; no outside-lock traversal survives acknowledgement. |
| Promotion can queue work after `cancel_work_sync()` | Accept. Remove promotion from initial scope; orphans remain inert. |
| Flush may release the last MR reference before D1 stops DMA | Accept, strengthened after follow-up: join affected DMA before exposing its CQE; pin references or holding the device mutex alone do not protect immediate buffer reuse. |
| Shared thread pointer races between member shutdown and removal | Accept. One group-wide lifecycle owner covers both callbacks, not just probe/remove. |
| DMA-BUF import can finish into a detached or reused link slot | Accept. Reference the DMA device and incarnation across import; revalidate on publication. |
| Waiting for path release with the poller parked stalls healthy S | Accept. Park only to unpublish and stop local DMA; retry path release with S running and detached resources retained. |
| Single-poller CPU feasibility is tested too late | Accept. Move batching and the feasibility gate ahead of four-way DMA/lifecycle expansion. |
| More data rings add withheld-final-frame tail opportunities | Accept. F1-only is a useful checkpoint; mean, elapsed throughput and tails gate D1, not medians alone. |
| Grouped `rails=1` hides grouping overhead in the latency baseline | Accept. Compare against the committed independent-device implementation too; use matched boots when grouping is load-time-only. |
| Weights are undefined for tiny messages / percentages >=100 | Accept. Define total parameter behavior before using unsigned weight arithmetic. |
| Additional parent hardware check: router UUID is not host identity; native GIDs collide | Confirmed on both hosts. Require explicit shared host-instance discovery before grouping or leader selection; see below. |

The revised contracts below require executable tests and a focused follow-up
review. Removing a feature is not evidence that all remaining races are fixed.

## Delivery ledger and dependency gates

One parent writer owns this checkout. Read-only reviews can run in parallel;
changes to shared protocol/header/ring state are integrated serially. The
prerequisite batching change is independent of the new wire/grouping design.
Host maintenance runs concurrently; quiet A/B workload arms are serialized
because they share both hosts and the measured rings. With user permission,
standalone gufo is stopped during measurement and restored on both hosts after
verification. Evidence/scripts live outside the repository under
`~/.cache/strix-rdma-lab/rail-batch-a1847691ba7b/` on the Mac.

| Unit | State | Prerequisite and evidence required |
|---|---|---|
| Commit tested v3 work; do not push | Done | Four commits through `4b61382` |
| First adversarial review and disposition | Done, design rejected/revised | Saved protocol/lifecycle/performance reports |
| Bounded data-ring enqueue/repost batching | Validated | Two code reviews, 88 offline checks, six sanitizer-tested adapters, nine compiled mutations, both kernel builds and initial/controlled hardware arms pass |
| Baseline A on current live v3 modules | Passed | Full quiet suite passed; SEND n=5 range 1921–1929 MiB/s/direction; logs/profile saved; this A boot predates B, so CPU/latency comparisons remain boot-confounded |
| Batching install/reboot on max | Passed | Boot ID changed; loaded batching build ID, original parameters/cmdline match; both links ACTIVE, zero-copy live |
| Batching install/reboot on max2 | Passed | Concurrent transition finished; new boot/build identity, unchanged parameters/cmdline and both links verified |
| Initial batching B regression suite | Passed | All gates, GPU and perftest pass; SEND n=5 1924–1937 MiB/s/direction; first 5 MiB sample includes a 111 ms maximum |
| Initial B CPU profile | Rejected as invalid | strix_nhi0 changed from 1-2.0 to 0-2.0 after reboot; profiler incorrectly stayed on 1-2.0 (idle). Do not infer CPU savings from it |
| B transient recovery gates | Passed | READ fallback, lost/late READY and ACK loss injected on both peers; counters increased, faults cleared, final SEND smoke/WRITE pass |
| Controlled baseline A2 on max | Passed transition | Fresh baseline boot; monitor rejected a normal Host-is-down reboot interval, then guarded first-load resume verified build/parameters and both links |
| Controlled baseline A2 on max2 | Passed transition | Same monitor correction; no extra reboot or verbs reload; baseline identity and ACTIVE links verified |
| Controlled A2 profile and regression | Passed | Physical 1-2.0, CFS/CPU2 and apps CPU6; profiles each placed 10.46 GB/6 s and >2.67M frames each way; no new kernel entries; SEND n=5 1886–1985 MiB/s/direction |
| Controlled batching B2 on max | Passed transition | Fresh batching boot, matching loaded build ID and unchanged parameters/cmdline; both links ACTIVE |
| Controlled batching B2 on max2 | Passed transition | Concurrent transition inspected; same identity/parameter/ACTIVE gates pass |
| Controlled B2 profile and regression | Passed | Correct active link, no new kernel entries; SEND n=5 1937–1942 MiB/s/direction. Doorbell sample share falls, but no material bulk gain or four-ring capacity proof |
| Restore standalone gufo on max | Passed | Service active/running, /ready and /v1/models pass, zero restarts; default CFS/affinity restored; both links ACTIVE and accel0 present |
| Restore standalone gufo on max2 | Passed | Concurrent restore inspected; same service/API, scheduling, link and NPU-enumeration checks pass |
| Shared host-instance identity and discovery | Pending | Router UUIDs differ within each host and native GIDs collide; specify and verify the explicit instance-token exchange |
| Reviewed link/session and planner models | Pending | Host-instance discovery, revised contract, independently scheduled links and lifecycle tests; not only the old atomic data model |
| `sn_link` extraction without grouping | Pending | No-behavior-change tests/build and hardware gates; preserve independent mode |
| Minimal grouping + F1 (three payload rings) | Pending | Lifetime/session review resolved; early one-poller feasibility measurement; no promotion/failover |
| D1 / CPU MR mappings (four rings) | Pending | F1 tails and application gain established; DMA lifetime tests; coordinated initial ring lifetime |
| D1 / GPU DMA-BUF attachment | Pending | Referenced import and publication race tests; CPU D1 gates pass |
| End-to-end application validation | Pending | Every selected path verified; benchmark spread, mean and tails; gufo output comparison |

A two-device/two-QP `strix-verbs-tp2` experiment is a useful application-level
ceiling with the existing driver. It is not a decision to change gufo or to
replace the general transport with an application-only solution. Do not add a
transparent provider-level multiplexer: it would need composite PD/MR/QP and
completion/key translation, not a small provider change.

## Early performance prerequisite

Native verbs currently uses individual `tb_ring_tx/rx` enqueues. The core
already has batched enqueue with one IRQ-saving lock round and trailing MMIO
doorbell (`kernel/zerocopy/0016-*.patch`). Use that API before inventing another.

First change: **data-ring TX and RX only**, at most 16 frames per batch.
Prepare DMA lookups and slot fields outside the core ring lock. Begin a batch,
add those frames, commit promptly. Advance ownership heads and byte cursors
only after successful submission. A failed begin must leave both unchanged.
Previously committed prefixes remain valid if preparation of a later batch
fails. Do not hold the core lock across protocol processing, MR lookup/sync,
callbacks or allocation. Control-ring latency and wire framing stay unchanged.

At 4.7 GB/s each way, half framed / half headerless traffic entails about
2.33 million payload-frame events/s per host. The earlier one-link profile
implies roughly 520–630 ns of active poller work/event; the target allows about
430 ns. Thus one poller needs a substantial measured reduction in active cost.
Batching addresses core locks/doorbells; later timestamp consolidation and
completion publication may help, but neither is assumed sufficient. The MR
lookup cursor is **already** amortized; do not count it as a new saving.

Measure CPU time, elapsed goodput and frame rate. Do not emulate one poller by
pinning two spinning pollers to one core: scheduler time-slicing dominates that
experiment. If one poller still saturates, revisit per-link workers with short
shared critical sections; two workers holding the same whole-pass mutex do
not provide parallelism.

## Group and session model (not yet implemented)

```text
sn_device: ib_device, PD/QP/CQs/MRs, poller, d->lock, lifecycle ownership
  parent: service that owns the ib_device's sysfs identity
  S: session link (stable, not necessarily the local parent)
  links[2]: sn_link, each with rings, slots, HopIDs, readiness, incarnation
```

Keep the bound `strixv1` service as the IB device's parent: the userspace
provider checks `device/driver` against the `strix_nhi` Thunderbolt driver.
Do **not** group by the XDomain's `remote_uuid` or its derived GID. Neither is
a host-wide unique identity on this pair (see below). Group only after an
explicit, matching remote host-instance token has been discovered and confirmed
on each member. Reject equal local/remote tokens rather than attempting leader
election. Reserve the member slot under a short groups-list mutex; do not hold that mutex
across IB unregister, exporter fence waits, thread joins or path-release retries.
Service drvdata owns a referenced `sn_link`; callbacks must acquire a live group
reference before accessing it. REMOVING/unload-stopping state prevents new
attachments. A slot number is not a lifetime identity.

### Host identity: additional hardware-discovered prerequisite

Read-only sysfs checks on 2026-10-24 show:

| Host | Domain 0 router UUID | Domain 1 router UUID |
|---|---|---|
| max | `fcdd3804-2021-a5db-ffff-ffffffffffff` | `fcdd3804-2121-a5db-ffff-ffffffffffff` |
| max2 | `c81b3804-f05d-1889-ffff-ffffffffffff` | `c81b3804-f15d-1889-ffff-ffffffffffff` |

The remote XDomain UUID on each cable is the opposite router's UUID. Current
`sn_gid_from_uuid()` copies the low 64 bits: every native GID on both hosts is
`fe80:0000:0000:0000:ffff:ffff:ffff:ffff`. The first design's GID-based
leader/grouping rule cannot work; replacing it with full router UUIDs would
prevent the two links from grouping at all. Do not mask a controller-ID byte
or assume a vendor-specific UUID pattern.

Required discovery contract: one fresh nonzero 128-bit **host-instance token**
per module load, shared across all that host's NHI services, and a reciprocal
exchange associating each candidate link with the complete peer token. The
logical grouped GID must derive from the instance identity rather than the
colliding router suffix. This is session identity, not authentication or a
persistent machine ID. A module reload changes the instance and retires all
old memberships.

The precise v4 discovery encoding and probe-before-grouping lifetime are **not
yet specified or verified**. Static inline property words (already used for
rxhop rendezvous) are a candidate, but their full-token snapshot and reciprocal
confirmation must be tested before use. A partial token, mismatched incarnation
or unresolved identity must not merge devices. The batching prerequisite does
not change existing GIDs or claim to repair discovery.

### S selection: no automatic rotation

Once the instance-discovery gate passes, the host with the larger full
host-instance token is leader. It picks one ready link once
(parent preferred), sends session HELLO only there, and never switches S within
the device lifetime. While unestablished, the follower may solicit on each link,
but adopts S only from the leader's HELLO, not from an unsolicited HELLO_ACK.
Queued handshake messages retain their destination link/incarnation; they do
not follow a mutable S pointer.

All ordinary session/QP traffic goes over S, including descriptors, READY,
ACKs, READs, staged fragments and the primary framed segment. The peer on the
other physical end of the leader-selected cable adopts that cable regardless
of local enumeration order. Before accepting ACK, require the currently
selected link and the existing local-epoch echo. Other-link session frames
are rejected before mutating any epoch, echo, capability, queue or readiness
state, not merely before establishing readiness. S's loss fails the QP/session; it does **not**
trigger automatic reselection. Recovery initially requires coordinated reprobe
or reboot, with all old DMA quiesced. Parent removal unregisters the group.

A mismatched grouped/independent configuration must fail closed for secondary
use and expose a diagnostic. It must not reinterpret an independent QP as a
second rail. Keep explicit independent-device mode for compatibility and A/B.

### Secondary association and ring lifetime

A secondary link starts unassociated and carries no QP payload until a
same-link LINK_HELLO/ACK exchange proves membership in the current session.
Include session epoch pair and **both fresh link-incarnation nonces**, with the
ACK echoing the requester's current nonce. Replaced-ring ACKs are stale even
when the session survived. Keep tx- and rx-association distinct; each direction
must prove the condition it uses. Reset invalidates all associations.

A fresh nonce detects stale messages; it does **not** restore E2E credits.
The first D1 use requires that both rings belong to the coordinated initial
lifetime. After unilateral ring stop/restart, detach or reset, quarantine D1
for the remainder of the group lifetime. Store quarantine in group-owned
identity/incarnation state, not just the current link slot, so replacing the
slot or recreating the QP cannot erase it. No local rebind or control handshake
may clear quarantine. Initially, rejoin is deferred until coordinated group
reinitialization on both hosts. Quarantine F1 too unless independent framed
recovery has been separately demonstrated. Never restart a secondary RX ring
to recover a partial burst. No headerless burst is re-sent.

## Four-segment plan (wire v4 proposal)

For total T, contiguous segments are:

| Segment | Range | Ring |
|---|---|---|
| D0 | `[0,p0)` | S data |
| D1 | `[p0,p1)` | secondary data (optional) |
| F1 | `[p1,p2)` | secondary framed/control (optional) |
| F0 | `[p2,T)` | S framed/control (optional) |

The v3 descriptor's `offset` encodes p0 (zero means all T in D0); reserved
header words 104..111 can encode p1/p2. Zero extension words mean no secondary
segments. Encode extensions only on zero-copy SEND/WRITE/WRITE_IMM descriptors;
other opcodes keep those words zero. Wire version becomes 4 **when the new
codec and engine are integrated**, not for preliminary tests or batching.

D0 is nonempty. Internal boundaries are frame-aligned; T may have a final short
frame. If T < one frame, use the current unstriped representation (or staged
path when eligible), not an impossible frame-sized minimum. For a zero-copy
READ use only S, preserving its existing response/fallback ownership rules.

Normalize parameters before arithmetic. Preserve today's `stripe_percent >=
100` behavior as disabled control striping (effective control weight zero),
not unsigned `100-percent` wraparound. With percentage 0 both framed segments
are empty; data-only multirail may use D1 only after its gates. Allocate at
least one frame to D0 when T permits, then distribute remaining full frames by
available weights, with any final partial frame assigned once. An absent or
quarantined ring has zero weight. Test 0,1,99,100,UINT_MAX, tiny T, exact frame
sizes, 64 MiB and every subset of available rings. Preserve the old single-link
split exactly where it is valid.

### Descriptor/READY/refusal causality

Before READY, validate the entire plan, target permissions and mapping
availability. Do not post any D0 or D1 landing for a plan that will be refused.
If secondary use is unavailable, retain a **sticky exact-plan refusal** for the
current binding and sequence and send REPLAN. Every duplicate of that rejected
plan gets REPLAN, even if association or mapping availability subsequently
improves. A refused plan must never generate READY, including fault-injection
and delayed-control queues.

The sender latches one plan. It may switch once, only from the refused
multirail plan to an S-only plan before any payload is sent. A second REPLAN
cannot replace an accepted S-only plan. Replacement must match the original
operation identity except its explicitly permitted plan fields. The separate one-way SEND transport fallback is explicitly allowed:

| Current sender path | Reply | Allowed transition |
|---|---|---|
| Multirail ZC, WAIT, no payload posted | REPLAN | S-only ZC, same operation identity |
| Multirail ZC or S-only ZC, WAIT, SEND <= staged limit | STAGED | Staged SEND, same operation identity |
| S-only ZC or staged SEND | Late REPLAN | Ignore; never return to multirail |
| Staged SEND | Late READY or STAGED | Ignore; never start a data burst |
| Any accepted/SENDING/SENT ZC path | Refusal | Do not change plans; fail on incompatible protocol state |

Thus `multirail ZC -> S-only ZC -> staged SEND` is legal; an arbitrary third
ZC layout or a backwards transport transition is not. Retain refusal records
through fallback until the operation commits or the binding retires: a duplicate
refused multirail descriptor still gets REPLAN, and a descriptor refused for
alignment still gets STAGED, never READY. Scoped delayed READY state must not
cross a refused/replacement plan or transport boundary. After commit, existing
operation-class replay rules govern late descriptors and return the retained
result without placing bytes again.

Before READY, preflight validation and mapping cover the **complete** target
ranges, but post only an initial bounded window (at most 63 frames) on each
nonempty data segment. Sliding-window replenishment then progresses independently
on each ring. Requiring whole-segment preposting would deadlock any segment
larger than a ring. Once any landing window has been posted, the plan is accepted
for resource-ownership purposes: if D1 arming fails after D0 posting, quiesce all
posted landings and fail the QP, never send REPLAN or silently rearm. A duplicate
descriptor during preparation cannot produce READY until both initial windows
are armed. No READY is sent on partial-arm failure. Only READY permits
any of the four payload segments to be sent. A pass feeds all selected segments
even if one returns EAGAIN; service order rotates under bounded per-ring budgets.
A segment's completion is retained until **all** segments finish. Only aggregate
completion publishes receive CQEs, commits replay state and sends ACK. That ACK
is the cross-link barrier before the next operation. Probes never re-burst and
must match the complete retained plan even if D0 finished before D1/F1.

No global FIFO between cables is assumed: descriptor-before-READY-before-data
and all-data-before-ACK-before-next-operation supply the required causality.
Each framed segment still requires its own in-order offset validation.

## DMA and MR ownership

Each NHI needs a separate DMA mapping (unless the actual DMA device is shared).
Use independent CPU-page scatterlists and lookup cursors; never overwrite one
controller's mapped SG entries with another controller's mapping. Keep device
references for the full mapping lifetime. The IOMMU remains enabled.

A DMA-BUF secondary import snapshots referenced DMA device and incarnation
under `d->lock`, reserves its quota, drops that lock for exporter operations,
then revalidates link membership/incarnation before publishing. Detach sweeps
published mappings only; an unpublished import must independently notice
removal and release itself. A reused slot must not inherit an old attachment.
Do not hold a group lifecycle mutex or groups-list mutex across exporter waits.

**Flush invariant:** stop/join every affected DMA ring **before publishing its
error or flush CQE**, not merely before unlocking or dropping the final MR
reference. CQ polling uses its own lock; a caller may reuse a still-registered
buffer immediately upon observing a completion. Keeping pages pinned or holding
`d->lock` does not protect that reuse. If quiescence is deferred, defer the CQEs
as well as retaining DMA ownership. Apply to ERR, RESET, destroy,
disassociation and link loss. The current `sn_flush_qp()` publishes CQEs before
`sn_engine_reset()` aborts DMA; correcting that inherited seam is a prerequisite
for grouping, and is **not** part of the independent batching change.
Quiescing is not permission to restart; touched secondary data rings stay
quarantined. The existing engine's no-op abort cannot prove this. Include an
asynchronous-DMA test that reuses the buffer on the first visible flush CQE.

## Lifecycle ownership

Use one referenced group-wide lifecycle transition owner shared by member
shutdown, both removes and attach publication. Other callbacks wait on an
explicit completion or observe a fully quiesced state; none can independently
stop/free the same task or ring. Never wait while holding `d->lock` or the
short global groups-list mutex. Document a lock order before implementation.

Poller parking is cooperative: check `kthread_should_park()` and call
`kthread_parkme()` at a point outside `d->lock`, after every outside-lock
pending/reap/rearm traversal ends. Include park in the sleep predicate and
wake it explicitly. After acknowledgement the poller holds no transient link
pointer. Safe traversal requires this protocol; `sn_ring_pending()` actually
reaps descriptors and is not just a harmless hint.

Secondary detach:

1. Claim lifecycle ownership; under `d->lock` mark REMOVING, invalidate
   association and stop admission. If an operation uses it, quiesce the DMA
   ownership of that operation before releasing flush references.
2. Park/acknowledge the poller, unpublish the link, synchronously stop its local
   DMA and join callbacks. Hold a private reference to stopped resources.
3. Resume healthy S promptly and complete/release the **short group lifecycle
   transition**. Transfer the detached link and its referenced group/service,
   stopped rings, buffers, HopIDs and mappings to separate cleanup ownership.
   Retry nonblocking exact-path release there: EAGAIN retains those resources,
   but holds neither the group transition nor its completion pending. Parent
   removal/shutdown can independently quiesce remaining members without waiting
   for detached cleanup; preserve the existing bounded shutdown rule. Unload
   joins retained cleanup before freeing its module code. Never free retained
   resources on an unexpected error.
4. After path ownership release, unmap/free the detached resources and drop
   cleanup's references. Imports finishing in parallel must fail incarnation
   revalidation. Define the exact reference and wait graph in the lifetime
   model before implementing this ownership transfer.

Parent removal unregisters the IB device, quiesces every member and leaves
remaining services **inert** until explicit reprobe/reload. No promotion work
is queued. Module unload first blocks new attachment, then unregisters member
services. Shutdown from any member claims the same transition owner and
quiesces the whole group once. Keep the current suspend rejection.

Losing a secondary while idle permits later S-only operations if S and its
rings were not reset. An in-flight multirail operation fails rather than
silently completing partial placement. The remote host may learn failure via
its bounded watchdog, not necessarily an immediate peer error notification.

## Latency, throughput and tail gates

Do not keep an otherwise unused secondary warm merely because S carries small
operations. Track secondary activity separately; measure the cold first bulk
transfer rather than paying unconditional secondary keepalives during decode.
S retains its proven keepalive policy.

For each implemented checkpoint:

- Byte-exact SEND smoke and `write 200`; include SEND/WRITE_IMM and READ recovery.
- Ping 256 B and 10 KiB exchange, gap 0/200 us/long idle: committed independent
  baseline vs grouped rails=1 vs grouped rails=2. If mode is load-time-only,
  use matched boots; **do not unsafe-reload the NHI stack** for a same-boot arm.
- Bulk SEND at least five runs per arm, report run count and range; WRITE too.
- 5/20 MiB bidirectional exchange: elapsed verified bytes/time, average,
  p50/p99/p99.9/max and per-segment stalls/progress timestamps, across multiple
  boots. Median-derived bandwidth alone cannot pass a stage.
- gufo TP2 prefill/decode and identical output, with the same binary/model and
  workload. F1-only can remain the useful checkpoint if D1 hurts tails.

The withheld-final-frame stall may gain a second opportunity with D1; its
probability/correlation must be measured, not assumed independent or unchanged.
If any host wedges or needs physical recovery, stop and ask; do not retry a
reload. Cable-pull validation requires an operator and remains a separate gate.

## Required adversarial tests

Use production codec/engine helpers, independent per-link packet queues and
explicit asynchronous DMA ownership; do not claim a handwritten model proves
an unconnected implementation. Mutation runs count only if the mutant compiles
and then fails the intended assertion.

- Delayed HELLO/ACK on both links, mismatched enumeration, stale epochs and no
  timeout rotation; other-link ACKs cannot establish S.
- Refusal -> association improves -> duplicate old descriptor -> replacement,
  with stale/delayed READY and both `zc_send_fault` modes.
- Every order of D0/D1/F0/F1 completion; partial posts, full rings, repeated
  descriptors and probes; exactly-once aggregate completion and MR retention.
- Unilateral secondary unbind/rebind must stay quarantined; fresh association
  never alone clears E2E quarantine. Hardware recovery requires real testing.
- Park acknowledgement, concurrent member shutdown/remove, imports finishing
  after detach, and deregistration racing flush vs callback joins. Use real
  kernel lockdep/KASAN tests for lifecycle claims, not source grep or the old
  engine harness's no-op abort.

## Remaining design gates

Follow-up reviewers accepted the original repairs at **contract level** and
permitted the separate batching checkpoint to proceed. They also found the
whole-burst-preposting deadlock, the need for an explicit STAGED/REPLAN chain,
CQE publication before DMA quiescence, and cleanup ownership blocking bounded
shutdown. Those are corrected above but not yet validated by executable models
or a further review. The performance reviewer found a test-helper bug on a
second completion cycle; it was fixed and repeated TX/RX rollover/refill and
CPU-sync assertions added. Neither code reviewer found a batching production
bug. The simplified S rule, sticky refusal and lifetime contracts remain
proposed repairs, not proven implementations. Full wire layouts for shared host-instance discovery and link-incarnation
challenges, logical GID derivation, group lock ordering, and executable
lifetime/selection models remain to be specified before grouping implementation. One-poller feasibility and D1 tail
acceptance remain experimental. Automatic promotion/failover/rejoin are deferred,
not silently promised by the initial bandwidth feature.
