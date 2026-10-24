# Verbs fast path: scheduling fix + zero-copy design

Goal: make the native verbs path a viable general transport. That required
closing the ~16x throughput gap vs USB4STREAM: 62.9 MiB/s for the staged verbs
path against 1016-1146 MB/s per direction for the stream path, measured
2026-10-06 on the lab host pair at window 4 x 2 MiB in both directions.

## Phase 1 — kill the 1 ms cadence (implemented, offline-verified)

Implemented in `main.c`/`ring.c`: the worker drains until idle with a bounded
budget, then busy-polls (`SN_IDLE_SPIN_US`, lock-free `sn_ring_pending` peek)
before sleeping; bursts reschedule at zero delay and the 1 ms requeue is a
backstop for missed callbacks only.

## Phase 2/3 — zero-copy data plane (engine offline-verified; kernel glue
## compiles on 7.2.8; hardware test pending lab window)

Implemented and offline-validated (16/16 engine tests incl. 8 ZC tests, 37/37
suite, ASan/UBSan clean):

- Wire: `SN_ZC_SEND` and `SN_ZC_WRITE` descriptors, `SN_ZC_READY`,
  `SN_CAP_ZDATA` cap bit (all in `native_wire.h`). `ZC_SEND` forbids
  rkey/address because its payload lands in a receive WQE the peer already
  posted; `ZC_WRITE` requires both, because its payload lands in the
  requester's remote MR.
- Engine (`protocol.c`): sender state NONE -> WAIT -> SENDING -> SENT with the
  existing ACK/retry/RNR machinery reused; receiver descriptor matching,
  duplicate-descriptor restart, byte-count completion, staged fallback when
  the peer lacks ZDATA; page-alignment required on both burst addresses.
- Core (`0001` patch): native path-lifetime API now admits **two** exact
  tuples (control + data); the 7-test core-contract model passes.

## Hardware bring-up status

Bring-up is solved and the data plane is validated end to end on
max <-> max2 (Strix Halo, 7.2.8-100.fc43, no-TB-IP mode). All figures below
were measured there on 2026-10-10.

### Measured results

Correctness: `strix-verbs-smoke --live` PASS on both nodes (18,878,353 bytes
verified, standard-verbs setup/window4/ERR-flush); 31/31 offline tests green.

Latency, 256 B ping-pong RTT over 2000 iterations (`... ping 2000`):

| | min | avg | max tail |
|---|---|---|---|
| workqueue receive path (before) | 35-37 us | ~52 us | 773 us - 6.4 ms |
| resident poller (now) | **31 us** | **35.1 us** | **345 us** |

~32 us is the hardware floor (two NHI hops plus the wire), so the average now
sits within ~4 us of it.

Throughput, window-4 x 2 MiB bidirectional (`... 200`):

- **1182-1238 MiB/s (9.9-10.4 Gbps) per direction**, consistent across 8/8
  consecutive runs, and sustained over a 6.4 GiB long run (800 iters,
  5168 ms, 1238.39 MiB/s). These runs were measured *pre-reboot*. After a clean
  reboot plus bring-up the same stack measures 1127-1191 MiB/s (mean 1158 over
  5 runs, `bad_frames` 0), which is at or above the 1070-1156 MiB/s recorded for
  previous script-brought-up post-reboot runs -- so a post-reboot number in the
  1130s is normal for this stack, not a regression. That is the practical
  single-ring ceiling: iperf3 over `thunderbolt-net` on the same pair tops out
  at 9.49-9.51 Gbit/s one-way (measured 2026-09-18), and raising
  `thunderbolt.dma_credits` above its default 14 did not lift it. It is also
  above the USB4STREAM zero-copy path's 1146 MB/s. The link itself is two bonded
  20 Gb/s lanes (40 Gb/s per direction); the limit is one NHI DMA ring's, and
  two rings in parallel reached ~19 Gbit/s (round eighteen).
- Earlier builds were **bimodal** (18-1313 MiB/s run to run); root cause and
  fix below.

On-host 200 ms sampling of `placed_send_bytes` during a healthy run confirms the
rate is steady, not a warm-up artifact (1066/1046/1016/1282/1037/1313/1095
MiB/s across consecutive samples).

### Defects found and fixed

Each of these came from a measurement that contradicted the model, so the
numbers are recorded with them.

1. **Sustained-load deadlock.** A burst aborting on timeout cleared the zc
   state but never reclaimed the data rings, so posted RX buffers and stale TX
   payload lingered, filled the 64-slot rings, and deadlocked every later burst
   (both rings frozen full with `zc_expect=0`). `sn_data_abort` now
   stops/starts both rings, drains canceled slots and resyncs head/tail on
   every abort. Before: 0/4 sustained runs completed. After: they complete.
2. **Two-workqueue-hop receive path.** NHI interrupt -> `ring_work` -> frame
   callback -> `sn_work` -> drain. Replaced with a resident poller thread
   running the identical pass logic (`sn_pass`/`sn_thread`): re-pass while
   busy, peek-spin while cold, then sleep on the same 1 ms maintenance tick.
   `sn_schedule` became a wake, so every existing caller is unchanged.
3. **Lost-wake latch.** `poll_kick` was cleared immediately before
   `wait_event_timeout`, discarding a kick that raced the cold spin (`wake_up`
   is a no-op when the thread is not yet queued). `wait_event` re-tests its
   condition and sleeps again when false, so the frame waited a full tick:
   ping-pong min was pinned at exactly 2004 us = 2 x 1 ms. Fixed by consuming
   the latch only when a pass acts on it -> min 32 us.
4. **Poller pinned at ~88% CPU.** `sn_ring_pending` peeked TX slots, but a
   completed-but-unreaped TX slot is only bookkeeping (the send path reaps it
   before needing the space), so it read as pending forever. RX-only peek ->
   ~9% idle.
5. **Peek lock contention.** `sn_slot_peek` took `ring_lock` per check and the
   poller peeks ~1x/us: roughly 2M acquisitions/sec contending with the
   callback that sets the flag. The peek is an advisory hint, so it is now a
   lock-free `READ_ONCE`; the drain still re-reads and clears under the lock.
6. **Cold spin starved the ring work.** The spin had no `cond_resched`, so it
   monopolised the CPU and starved the very `ring_work` that sets the flags it
   waits for. Spinning longer made latency *worse*, monotonically: 128 us
   window 1308 us avg, 1 ms 1492 us, 5 ms 5161 us, 20 ms 17646 us, while min
   stayed ~31 us. Restored the yield every 32 iterations.
7. **Quadratic MR DMA walk.** `sn_mr_dma` rescanned the scatterlist from the
   head for every 4 KB frame, so a 512-frame burst cost
   O(map_nents x 512). `dma_map_sg` returns *merged* segments, so the cost
   depended on allocation contiguity. Cursor-cached, now O(1) amortized.
8. **The latency probe was measuring RNR, not the path.** The ping-pong armed
   its next receive only after waiting for its echo's send completion, so the
   peer's next ping usually arrived with no receive posted: **1992 RNR
   responses in 2000 iterations**, each retry then waiting on the 1 ms tick.
   Reported ~2000 us avg. Arming before echoing -> `rnr_sent` ~0 and the true
   36.4 us.
9. **Per-frame interrupt storm on the data rings** -- the dominant defect, and
   the cause of the bimodal throughput. Neither data ring had interrupt
   moderation, so every 4 KiB frame raised an interrupt (~290k/s per ring per
   host at wire speed), starving the softirq/workqueue layer that drives the
   drain. `tb_ring_throttling(128 us)` on both data rings, as thunderbolt_net
   does, cut interrupts 42x and made throughput consistent. Full analysis in
   the next section.

`native_stats` now exposes the diagnostics that produced all of the above:
`data_tx`/`data_rx` head/tail, `zdata_posted`, `qp_zc_state`/`offset`/
`expect`/`received`, `zc_bursts`/`zc_retries`/`zc_aborts`, `poll_passes`/
`poll_sleeps`/`poll_wake_kick`/`poll_wake_tick`, `sched_calls`, `rnr_sent`.
`idle_spin_us` is a 0644 module param so the latency/CPU knee can be swept
without a reload.

### Resolved: the intermittent multi-second stall was a per-frame interrupt storm

The cause of the bimodal throughput. Captured simultaneously on both nodes
mid-stall (250 ms sampling), frozen for ~6 s of a 7.7 s run:

```
max : zc_state=SENDING  data_tx 3034686/3034623 (63 = FULL) frozen
      zc_timeouts frozen at 212   sq=3
max2: zc_expect=1       data_rx 3033462/3033399 (63 buffers armed) frozen
      zc_received 0/2097152       sq=0 (its own sends all completed)
```

Frames queued on one side, buffers armed on the other, nothing moving, then it
self-resolves. `zc_timeouts` (renamed `zc_retries`; it counts RNR and ACK
retries alike) frozen proves no retransmit was in flight, so this
was not the software ring-reset desync first suspected (tested and ruled out),
and not gradual E2E credit leakage either: raising `thunderbolt.dma_credits`
from 14 to 64 left the degradation pattern unchanged.

The actual cause was interrupt load. `/proc/interrupts` on a live link showed
the two data rings at 6,042,981 and 6,043,218 interrupts against ~41k on the
control rings -- **one interrupt per 4 KiB frame**, ~290k/s per ring per host
at wire speed. Counting precisely over 4.7 GiB received (1,228,800 frames):
RX ring 1,229,852 interrupts, TX ring 1,229,852 before moderation. That storm
starves the softirq/workqueue layer that drives the drain, and the pipeline
collapses into the frozen state above; whether a given run survived it was the
per-run lottery.

`thunderbolt_net` avoids exactly this on the same NHI with
`tb_ring_throttling(tx, 128000)` plus NAPI on the RX side. This driver had
neither. Applying the same 128 us moderation to both data rings (the control
ring stays unthrottled so ack latency keeps its floor) fixed it outright.

Interrupts for 1,638,400 frames (6.4 GiB) after the change: data TX 38,728,
data RX 38,656 -- a **42x reduction**, one interrupt per ~42 frames. Batching is
safe because the drain consumes every pending frame per pass (~37 frames
accumulate per 128 us at wire speed, well inside the 64-slot ring).

Two fixes were tried and reverted along the way, both recorded so they are not
retried:

- A `SN_ZC_SENDING` watchdog. It bounded the stall correctly but 5/6 runs then
  hard-failed: stalls last ~6 s, so a 67 ms watchdog always exhausts
  `retry_cnt=3` and errors the QP. A recoverable stall beats a dead QP -- and
  with moderation the stall no longer occurs.
- Larger data rings (1024 slots), which broke correctness; see below.

### Operational notes

`tools/scripts/strix-verbs-bringup.sh` performs the whole sequence below and is
idempotent: if strix_nhi is already loaded and the port is ACTIVE it changes
nothing, because reloading a live data plane is the one operation that can wedge
the router. It exits 3 (advisory, not fatal) when the module loaded but the port
has not gone ACTIVE yet, which is the normal case when both nodes boot together
-- the handshake retransmits every 100 ms and converges without intervention.

- The nodes' initramfs carries the **stock** thunderbolt module (no custom
  symbols). After any reboot, reload the stack from the updates build before
  strix_nhi will probe: `modprobe -r thunderbolt` then `modprobe thunderbolt`.
  The script verifies the loaded core actually exports
  `tb_xdomain_try_enable_native_paths` rather than trusting the path.
- thunderbolt_net **auto-loads** via its module alias when the XDomain appears.
  For no-TB-IP mode it must be blacklisted; `blacklist` alone is insufficient
  because it only suppresses alias-based autoload, so an explicit
  modules-load.d entry would still pull it in. The script writes `blacklist`
  plus `install thunderbolt_net /bin/false` to
  `/etc/modprobe.d/strix-nhi-verbs-zc.conf`.
- `strix_nhi` is not auto-loaded at boot; load it **once** per boot.
- Re-probe (`rmmod`/`modprobe`) has been reliable across many cycles when only
  the staged path or short benches ran. The router-level wedge seen earlier
  (`DMA RX path activation failed: -110`) correlated with heavy data-plane
  bursts, is not cleared by a clean teardown, a settle, or an NHI PCI FLR --
  only a power cycle. Treat reboot as the safe path after intensive benching.
- This mode conflicts with the USB4STREAM setup, which requires thunderbolt_net
  present and carrier up (see `tools/systemd/tbstream-lifecycle.md`). The two
  cannot be enabled on the same link at the same time.

### Reverted experiments (recorded so they are not retried blind)

- **1024-slot data rings.** Raised sustained throughput 254 -> 351 MiB/s but
  broke correctness: the data plane is one-burst-at-a-time per device (single
  `zc_expect`, one shared ring pair), and a ring large enough to hold a whole
  512-frame burst lets bursts interleave and defeats the retransmit
  flow-control that the 64-slot ring provides by pacing. Verified transfers
  hung with `zc_expect=0` and 512 frames stranded.
- **4 ms workqueue idle spin.** Unlocked a 1183 MiB/s peak but did not keep the
  worker resident and added contention; superseded by the poller thread.
- **SENDING watchdog** (see above).

- `ring.c`: data ring pair alloc/start/stop/free (`sn_data_rings_start`),
  `sn_data_send_burst` (header-less frames straight from the send MR's DMA
  pages), `sn_zdata_repost`/`sn_data_recv_start`/`sn_data_recv_restart`
  (receive-MR pages posted to the data RX ring), `sn_data_receive` drain
  feeding `sn_engine_zc_bytes`, per-burst `dma_sync_sg_for_device/cpu`.
- `mr.c`: lazy `dma_map_sg` of the MR's umem sg list for the ring DMA device
  (`sn_mr_ensure_mapped`), `sn_mr_dma` sg-walk, unmap at deregistration.
- `main.c`: second in/out HopID (`in_hop2`/`out_hop2`, rendezvous immediate
  `rxhop2`), data-plane bring-up in `sn_rings_start` with EAGAIN retry in
  `sn_refresh`, teardown in `sn_rings_stop`/`sn_remove`.

Historical analysis (superseded by the resident poller; kept because the
diagnosis still holds): the worker drained one batch (<=64 RX frames) and slept
up to 1 ms. Frames arriving *during* a pass had their wake-up callback lost
(the work item was already queued, `mod_delayed_work` is a no-op), so they
waited for the next tick. At 512 frames per 2 MiB message that cadence
dominated.

The planned fix was drain-until-idle plus a bounded spin before requeueing --
the NAPI/busy-poll shape. That is what `sn_pass`/`sn_thread` now implement,
with the spin window runtime-tunable via `idle_spin_us`. Two refinements only
measurement revealed: the pending peek must be lock-free and must not look at
TX slots, and the cold spin must keep yielding, or it starves the ring work
that sets the flags being polled. See "Defects found and fixed" above.

No protocol change; the offline engine tests model the ring, not the scheduler,
so they were unaffected throughout.

## Phase 2/3 — architecture (as designed; implementation state above)

The staged path copies payload: app MR -> coherent ring buffer -> cable ->
coherent ring buffer -> app MR. Zero-copy requires the NHI to DMA directly
from/to the application's registered-MR pages. The blocker is the per-frame
SNH1 header: an NHI ring descriptor is a single contiguous buffer, so a
112-byte header cannot be prepended to a payload that lives in an MR page
without a copy, and a header frame landing in an MR page corrupts app data.

A single ring cannot route control frames to scratch buffers and data frames
to MR pages — the NHI consumes posted buffers strictly FIFO, and the peer does
not know what is posted. The Strix NHI has exactly 3 ring HopIDs per direction
(0 = thunderbolt ctl, 1 = thunderbolt-net, 2 = strix_nhi), so a second verbs
ring requires giving up TB-IP coexistence on that host.

**Chosen architecture: two ring pairs, control + data.**

- **Control ring pair** (existing staged ring): coherent buffers, full SNH1
  protocol — HELLO/BIND handshake, ACK/RNR, small sends (below a threshold),
  and per-message **ZC descriptors** (`SN_ZC_SEND`: sequence, total length —
  SEND needs no rkey since the receiver picks the WQE; `SN_ZC_WRITE`: the same
  plus rkey and remote address, since the receiver must place into the
  requester's MR instead of a posted receive).
- **Data ring pair**: posted with the current receive-WQE MR pages. Payload
  frames are header-less; message framing comes from the NHI sof/eof PDFs;
  ordering and reliability come from E2E (the link does not lose or reorder
  frames). The sender DMAs frames directly from its send-MR pages (TX
  zero-copy); the NHI writes them directly into the receiver's MR pages (RX
  zero-copy).

**Large-send flow** (2 MiB chunks):

1. Sender sends a staged `SN_ZC_SEND` descriptor on the control ring.
2. Receiver matches it to a posted receive WQE (or RNRs), posts the WQE's MR
   pages on the data ring, and ACKs `ZC_READY` on the control ring.
3. Sender blasts the payload as header-less frames on the data ring.
4. Receiver counts bytes; at `total` it completes the WQE and sends the
   completion ACK on the control ring, then posts the next receive WQE's
   pages (a consumer's window buffers are normally persistent, so reposts are
   cheap and steady-state-stable).

**Large-write flow** differs only in where the payload lands. The descriptor is
`SN_ZC_WRITE` and carries the requester's rkey and remote address; the receiver
resolves and holds that remote MR instead of matching a posted receive WQE, so
there is no RNR path and no receive completion. It then ACKs `ZC_READY`, the
sender blasts the same header-less frames, and at `total` the receiver retires
the remote MR, counts the bytes into `placed_write_bytes`, and sends the
completion ACK. Eligibility adds one rule over `SN_ZC_SEND`: the *remote*
address must also be frame-aligned, because both sides cap each frame at
`SN_FRAME` from a frame-aligned offset and the sender's `d->zdata_posted`
bookkeeping has to track the wire exactly. A WRITE that is below the threshold,
unaligned locally or remotely, or whose MR lacks `IB_ACCESS_REMOTE_WRITE`, stays
on the staged path.

Ordering: the engine already serializes one SQ operation at a time, so at most
one ZC burst is in flight per direction; the data ring carries exactly one
message's frames between descriptor/ACK pairs. E2E guarantees those frames
arrive in order and intact.

**Threshold**: messages <= one staged frame keep the current staged path
(control, ACKs, small sends) — copies are irrelevant there.

**TB-IP coexistence**: zero-copy mode needs ring HopID 1 (TB-IP's). The driver
detects at probe: if thunderbolt-net is absent it claims both hops and runs
zero-copy-capable; if present it runs staged-only (today's behavior). A
consumer's TCP control/metadata channel can use LAN addresses when TB-IP is
down. Management SSH to the nodes is over the LAN, not TB-IP, so dropping TB-IP
during zero-copy runs is survivable — to be confirmed on hardware.

## Failure/RNR semantics under zero-copy

- No matching receive WQE at descriptor time -> staged RNR, sender retries per
  RC rules (unchanged).
- Data-ring CRC/overrun -> count and fail the QP (E2E makes this
  theoretically unreachable; keep the check).
- Retry: a ZC burst is retried as a whole message (descriptor + payload), same
  as staged multi-fragment messages today; the receiver's byte accounting
  resets on a duplicate descriptor (same sequence).

## Next: zero-copy READ (`SN_ZC_READ`) — design

> **Status (2026-10-12): shipped, on by default, with `zc_read=0` as the
> kill-switch.** See "Outcome" at the end of this document. The sections from
> here to there are a dated record of how it got there. Statements in them that
> `zc_read` is off, gated or unsafe describe the state on that date.

Measured 2026-10-10 on the lab host pair after the WRITE work landed:

| op | path | throughput |
|---|---|---|
| SEND bulk | zero-copy data ring | 1127–1191 MiB/s |
| WRITE | zero-copy data ring | 456 MiB/s |
| **READ** | **staged control ring** | **62.6 MiB/s** |

READ is the last verb that does not use the data ring, and it is ~7x slower than
WRITE. The cost is framing, not copying: a 2 MiB READ reply is pushed through the
**control** ring as ~512 individually headered fragments by `sn_fragments_send()`,
then reassembled by `sn_fragment()`/`sn_fragment_commit()` into `read_incoming`
and copied into the requester's MR — about 32 ms per 2 MiB chunk. The responder's
`sn_mr_copy()` into `read_snapshot` is a ~0.2 ms memcpy and is not the bottleneck.

### Why READ is simpler than WRITE

The WRITE requester does not know where its payload will land until the responder
picks a posted receive WQE, so `SN_ZC_SEND`/`SN_ZC_WRITE` need an `SN_ZC_READY`
round trip before the burst may start. A READ requester *already* knows its
landing zone — it is the local MR and address it posted. So it can arm its own
data RX ring **before** sending the descriptor, and **no `ZC_READY` exchange is
needed**. One fewer round trip than either existing ZC path.

### Flow

1. Requester posts `IBV_WR_RDMA_READ`. If eligible, it sets
   `q->zc_mr = w->mr`, `q->zc_address = w->address`, `q->zc_total = w->length` and
   calls `sn_data_recv_start()` — the same arming `sn_zdata_repost()` already
   implements for the responder side — then sends an `SN_ZC_READ` descriptor
   carrying the *source* `rkey`, `address` and `total`.
2. Responder validates `IB_ACCESS_REMOTE_READ` and `max_dest_rd_atomic`, resolves
   and **retains** `q->remote_mr` (unlike the staged path, which copies and drops
   it immediately), records `read_request`, and sets `response_active`.
3. Responder bursts payload straight from `q->remote_mr` at `h->address` onto its
   data TX ring as header-less frames. No snapshot copy, no fragmentation.
4. Requester's data RX harvest counts bytes; at `total` it does the
   `dma_sync_sg_for_cpu()`, completes the READ WQE and sends `SN_READ_ACK`.
5. Responder releases `q->remote_mr` on the ACK and clears `response_active`.

### Required changes

- `native_wire.h`: `SN_ZC_READ` opcode (new value; do not renumber existing
  opcodes) plus decode validation — like `SN_ZC_WRITE` it *requires* rkey and
  address, and the reply carries no payload header at all.
- `ring.c`: `sn_data_send_burst()` currently reads `w = &q->sq[q->sq_head]` and
  bursts from that WQE's MR. A READ response has no SQ WQE, so generalise it to
  take an explicit `(mr, address, total, offset)` — or add a sibling — and have
  the SQ path call through. Land this refactor on its own with no behaviour
  change; the existing 38 assertions are its regression net.
- `protocol.c`: eligibility for READ (length above `SN_ZC_THRESHOLD`, local
  address frame-aligned, `d->zdata && d->peer_zc`, and a `zc_read` gate);
  requester arming and descriptor emission; a responder branch for `SN_ZC_READ`;
  a response-burst path parallel to the existing `response_active` block; and a
  READ case in `sn_engine_zc_bytes()` completion.
- `main.c`: `zc_read` module parameter, defaulting **off** until validated on
  hardware, exactly as `zc_write` did; flip it only after a clean run.

### Retry safety — apply the WRITE lesson up front

The WRITE replay race was found the hard way, so build the guards in from the
start rather than retrofitting them:

- The responder is now the burst *sender*, so its response-retry path must call
  `sn_data_tx_drained()` and defer the re-burst until every posted frame has been
  consumed, bounded by the retry budget. Restarting on top of frames still queued
  is what corrupted WRITE.
- The requester, on a duplicate descriptor, must reset `zc_received` and call
  `sn_data_recv_restart()` to flush its RX ring — which discards frames already
  received but cannot recall frames still in flight, hence the drain barrier
  above.
- The overshoot guard in the RX harvest already fails the QP rather than
  completing; it covers READ for free.

### One deliberate semantic change

The staged path snapshots into `read_snapshot` so a retried READ returns the
*original* bytes (offline assertion "READ retry returns original snapshot").
Zero-copy READ re-reads the source MR on retry, so a retry may observe newer
data. That is what a real RNIC does — RC guarantees per-operation consistency,
not a snapshot held across retransmits — so it is defensible, but it is a
difference between the two paths and must be documented, not discovered. Small
or unaligned READs keep the staged path and therefore keep the snapshot
guarantee.

### Test plan

Offline first, because the harness is the only way to iterate without a reboot
per hypothesis: extend the atomic `sn_data_send_burst` model to cover the
response direction, then mirror the existing ZC WRITE assertions — descriptor
validation, happy-path placement into the requester's MR, lost-ACK retry with the
drain barrier deferring, duplicate-descriptor restart, threshold/alignment
fallback to staged, and refusal without `IB_ACCESS_REMOTE_READ` or
`max_dest_rd_atomic`. Then hardware: `read 200` and `read 2000` verified
byte-for-byte against the 62.6 MiB/s staged baseline, `bad_frames` 0, and a
bulk SEND run to confirm nothing regressed.

### Hardware result: implemented, gated OFF, not yet safe to enable

`SN_ZC_READ` is implemented and offline-covered (47 assertions) but `zc_read`
**defaults off** and must stay off. Measured 2026-10-11 on the lab host pair
after a clean reboot and bring-up, `zc_read=1` forced via modprobe.d:

| run | result |
|---|---|
| `read 200` | **PASS** — 1,677,721,600 B/direction verified byte-for-byte, 410.68 MiB/s, 800 bursts, `bad_frames` 0 |
| `read 2000` | **FAIL at iteration 390** — `IBV_WC_RETRY_EXC_ERR` (status 12), `zc_retries` 37 and 48 |
| `write 200` (regression) | PASS, 451.09 MiB/s |
| SEND smoke (regression) | PASS, 18,878,353 B byte-for-byte |
| bulk SEND ×2 (regression) | 1230.14 / 1212.73 MiB/s |

So zero-copy READ is **6.6x the staged path** (410.68 vs 62.61 MiB/s) and correct
over 1.6 GB, but it does not survive sustained volume: it fails once retries
start occurring, at roughly the same place the WRITE replay race did. The
signature is the same class — the offline model's `sn_data_send_burst` is atomic,
so a partially posted response burst, a stale in-flight frame and an overshooting
byte count are all still unrepresentable, and the drain barrier that fixed WRITE
is present here (ok 20) without being sufficient.

Two bugs were found and fixed on the way, both only visible on hardware:

1. **Bidirectional deadlock.** `sn_receive_zc()` held *any* inbound burst
   descriptor while `q->zc_expect` was set. Correct for `SN_ZC_SEND`/`SN_ZC_WRITE`,
   which land inbound, but `SN_ZC_READ` answers by bursting OUT on the data TX
   ring and lands nothing, so holding it deadlocked simultaneous bidirectional
   READ: each side armed its landing zone for the response it was owed, then held
   the peer's request until that response landed. Symptom was `RETRY_EXC_ERR` on
   iteration 1 with `zc_bursts` 0 on both hosts, descriptors exchanged, no
   response, no `bad_frames`. Fixed by exempting `SN_ZC_READ` from the hold;
   ok 25 pins it and was verified differentially (reverting the one-line
   condition fails ok 25 alone).
2. **The smoke tool hid the diagnosis.** A bare "RDMA WC status/identity" failure
   does not distinguish retry-exceeded from a remote access refusal from a `wr_id`
   bookkeeping bug. It now prints status, `ibv_wc_status_str`, opcode, the
   `wr_id` decode and `qp_num` before failing.

Next step for whoever enables this: reproduce `read 2000` with the responder's
response-retry path instrumented, and extend the offline harness to deliver a
response burst in bounded chunks across engine passes so the overlap is
representable at all. Until then the staged READ path is the correct one and
keeps its snapshot guarantee.

Incidental: bulk SEND measured 1230/1213 MiB/s in this session, back inside the
1182-1238 MiB/s band and above the 1127-1191 MiB/s recorded for the previous
post-reboot runs. Post-reboot throughput on this stack varies run to run by more
than the ~4% that separates those two bands, so a single post-reboot measurement
is not evidence of regression in either direction.

### Second hardware round: one mechanism fixed, one still open

The in-flight harness model (commit `e0ba936`) immediately paid for itself: it
reproduced offline a mechanism that hardware had only shown as a failure at
iteration 390. `sn_read_response_rearm()` restarted the response whenever
`response_sent` was true, but that flag covers two different states — reply
posted with frames still queued in this host's data TX ring, or reply delivered
with the `READ_ACK` lost. Only the second owes a fresh burst. In the first, the
requester had already timed out, retransmitted and zeroed its own landing zone,
so the queued frames would complete the message by themselves; restarting as well
put two full messages into one zone. Fixed in `f2c7679` by re-bursting only when
`sn_data_tx_drained()`, and pinned by ok 27 (differentially verified).

The requester cannot guard against this itself, which is why the WRITE drain
barrier did not cover it: for WRITE the burst sender is the side that
retransmits, so its own barrier applies. For READ the roles are reversed — the
responder holds the in-flight frames while the requester retransmits, and the
requester has no visibility into the responder's ring.

Re-validated after a clean reboot with `zc_read=1`, three `read 2000` runs
(16,777,216,000 B per direction each):

| attempt | result | `zc_retries` |
|---|---|---|
| 1 | PASS, 416.36 MiB/s, byte-for-byte | 0 |
| 2 | **FAIL, payload verification** | **0** |
| 3 | PASS, 417.14 MiB/s, byte-for-byte | 0 |

**So a second mechanism remains open.** *(Correction, made after the third
round below: the inference originally drawn here — that `zc_retries` 0 meant no
descriptor was retransmitted, so the rearm path could not be involved — was
wrong. `zc_retries` is incremented only when `zc_state != SN_ZC_NONE`, and a
zero-copy READ requester always sits in `SN_ZC_NONE` because it queues no
payload. The counter cannot see READ retransmits at all; the `zc_retries` column
in this table is blind, not zero.)* `bad_frames` stayed 0 throughout and `zc_aborts` rose by
one per run. `zc_read` therefore remains **off by default** and the staged READ
path stays the correct one.

Where to look next, given that it happens with zero retries: the window-4
re-arming of the requester's landing zone across four sequential READs per
iteration; the `dma_sync_sg_for_cpu()` timing across back-to-back completions
into the same MR at different offsets; or bidirectional interleaving, where each
host is simultaneously requesting (RX armed) and responding (TX bursting) on the
same pair of data rings. The harness can now represent in-flight frames, but it
still does not separate "posted, not yet consumed by the NHI" from "consumed, not
yet landed at the peer" — that distinction is the prerequisite for modelling
chunked response posting, and it is noted in ok 27's comment.

Regression check in the same session, default paths: `write 200` PASS at
457.14 MiB/s byte-for-byte, SEND smoke PASS, bulk SEND 1070.95 / 1082.06 MiB/s.
That bulk figure is well below the 1230 / 1213 MiB/s measured earlier the same
day on the same build, immediately after three 16.8 GB READ runs. Combined with
the 1127–1191 and 1182–1238 bands recorded before it, this stack's bulk
throughput swings by more than 13% between runs for reasons not yet understood —
so no single bulk measurement on it is evidence of a regression *or* of an
improvement. Any future throughput claim needs a run count and a spread, not one
number.

### Third hardware round: instrumented, recovery path diagnosed

The blind counter is now fixed. `native_stats` exports five new counters, appended
after the existing fields so the smoke tool's fixed-order `fscanf` of the first six
is unaffected: `zc_read_retx` (READ requester retransmits — what `zc_retries`
could not see), `zc_read_dup_inflight` and `zc_read_rearm` (the two outcomes of a
duplicate READ descriptor at the responder), and `zc_seq_ahead` / `zc_seq_stale`
(the previously silent `h->sequence != q->receive.expected` drop in
`sn_receive_zc()`, split so a desync — *ahead* — is distinguishable from a benign
late retransmit — *stale*). The smoke tool also now classifies a payload mismatch
by what the bad bytes are (zeros, the previous iteration's pattern, or another
slot's pattern) instead of only reporting that one occurred.

Also ruled out this round: **bounce buffering.** The hosts log "Using software
bounce buffering for IO (SWIOTLB)", but the NHI (`c4:00.5`/`c4:00.6`) sits in a
`DMA-FQ` IOMMU domain as a trusted internal device, and
`/sys/kernel/debug/swiotlb/io_tlb_used` read 0 mid-burst across four `read 2000`
runs. DMA is translated, not bounced, so sync placement is not the culprit.

Captured failure, `read 2000` attempt 2 after a clean reboot,
`IBV_WC_RETRY_EXC_ERR` at iteration 161 slot 3 on max2:

| counter | max (responder) | max2 (requester, failed) |
|---|---|---|
| `zc_read_retx` | 0 | **3** |
| `zc_read_dup_inflight` | **3** | 0 |
| `zc_read_rearm` | **0** | 0 |
| `zc_seq_ahead` / `zc_seq_stale` | 0 / 0 | 0 / 0 |
| `bad_frames` | 0 | 0 |

No sequence drops, so the silent-drop path is not it. max2 timed out and
retransmitted three times; max received all three duplicates and ignored every
one through the "response still in flight" branch added in `f2c7679`. Its
response never drained, so it never re-armed, and max2 ran out of retries.

**Diagnosis: the zero-copy READ recovery path is unsound in both versions.** On a
retransmit the requester stops and restarts its own data RX ring
(`sn_data_recv_restart()`) while the responder may still have frames in flight.
Restarting a ring under a live peer burst cancels posted buffers and can drop
frames or strand E2E credits, so the "in flight" frames do not reliably complete
the reset zone. The original rule — re-burst on any duplicate — double-bursts into
that zone (fixed offline by `f2c7679`, ok 27). The `f2c7679` rule — ignore while
in flight — deadlocks whenever those frames cannot land, which is this failure.
Neither rule can be correct while the requester resets its RX ring underneath a
live peer burst. `f2c7679` remains a net improvement in one respect only: it
turns a silent double-burst into a loud `RETRY_EXC_ERR`.

**Proposed fix: zero-copy for the fast path, staged for recovery.** On a READ
response timeout the requester disarms the zero-copy landing zone and retransmits
as a staged `SN_READ`, whose header'd, offset-addressed control-ring fragments are
immune to stale data-ring frames and already carry snapshot/replay semantics. At
the observed rate (~1 failure per 56,000 READs) the staged fallback costs nothing
at steady state. Two questions must be settled before writing it: the responder's
replay-identity check (`sn_same_operation`) will see an `SN_READ` reusing the
sequence of an `SN_ZC_READ`, and an RX ring left unposted after disarming may
stall the peer's TX ring under E2E flow control — which would in turn block that
peer's later zero-copy responses through `sn_response_may_burst()`.

Next measurement worth taking first: split `zc_read_dup_inflight` into
"response not yet fully posted" vs "posted but TX ring not drained", to confirm
which side of the stall the responder is stuck on.

### Fourth hardware round: the stall is *undrained*, and it wedges the whole data plane

`zc_read_dup_inflight` is now split at its single increment site into
`zc_read_dup_posting` (duplicate arrived while the reply was still being posted
onto the data TX ring) and `zc_read_dup_undrained` (reply fully posted, ring not
yet drained); ok 27 asserts a fully-posted reply is attributed to the undrained
side. The smoke tool also gained a per-frame source diagnosis: within one 4 KiB
frame `pattern()` reduces to the source nonce plus one constant
`C = 2*frame ^ 29*iter ^ 53*slot`, so each bad frame reports whose buffer it came
from and its C delta.

One reboot cycle with `zc_read=1`, `read 2000` repeated:

| run | result | responder | requester |
|---|---|---|---|
| (pre-split) 1 | **corrupt payload**, whole 2 MiB slot non-zero wrong bytes | `zc_read_rearm` +1 | `zc_read_retx` +1 |
| 1–6 | PASS | — | — |
| 7 | **RETRY_EXC**, iter 189 | max2 `zc_read_dup_undrained` **+3** | max `zc_read_retx` +3 |
| 8 | RETRY_EXC at **iter 1**, both sides | `zc_read_dup_posting` +3 | `zc_read_retx` +3 |
| 9 | RETRY_EXC at **iter 1**, both sides | `zc_read_dup_posting` +3 | `zc_read_retx` +3 |

Then the default **SEND smoke failed** (`CQ poll/deadline`) on the same boot,
with the port ACTIVE, `bad_frames` 0 and dmesg silent. A normal reboot cleared
it (SEND PASS, `write 200` PASS at 457.27 MiB/s), so the wedge is boot-scoped.

What this settles:

1. **The stall is on the undrained side.** In run 7 the responder had fully
   posted its reply and its data TX ring never drained. Its frames could not be
   transmitted.
2. **It persists across QPs and is ring-wide.** Runs 8 and 9 were fresh QPs that
   could not even *post* a reply (`dup_posting`) — the stranded frames from run 7
   still filled the ring — and zero-copy SEND then failed too. One READ recovery
   failure silently disables the zero-copy data plane for the rest of the boot.
3. **Open design question 2 is answered: yes.** Restarting the requester's data
   RX ring (`sn_data_recv_restart()`: `tb_ring_stop` + `tb_ring_start`) while the
   peer still has a burst in flight leaves the peer's TX unable to drain under E2E
   flow control. The recovery path must therefore **never stop/start the data RX
   ring under a live peer burst**. Posted buffers must stay posted; late frames
   from an abandoned attempt must be absorbed and discarded, not cancelled.
4. **The drained re-burst path also corrupts** (pre-split run): with the ring
   drained the responder re-armed and re-burst, and the requester landed a whole
   slot of wrong, non-zero bytes. Re-bursting into a landing zone that was just
   stopped and restarted is not trustworthy either.

Together these rule out every recovery that keeps using the data ring after a
timeout. That is the case for the staged fallback: once a READ times out, the
requester stops expecting the data ring for that operation entirely and fetches
the bytes through header'd, offset-addressed control-ring fragments.

## Design: staged-SN_READ recovery for zero-copy READ

Zero-copy is the fast path; recovery is staged. Driven by the fourth round above:
the requester must never stop/start its data RX ring under a live peer burst, and
every recovery that keeps using the data ring after a timeout is ruled out.

**Requester, on a zero-copy READ response timeout** (the `zc_read_armed` branch
of the SQ retry path, which today zeroes `zc_received` and calls
`sn_data_recv_restart()`):

1. Do **not** restart the RX ring and do not zero `zc_received`. The landing zone
   stays armed and its buffers stay posted, so any frames the responder already
   queued land and the responder's TX ring can drain. This is the answer to the
   E2E stall question: buffers are never withdrawn under a live burst.
2. Set `zc_read_fallback` and retransmit the same operation as a **staged
   `SN_READ`** — same sequence, `total`, `address`, `rkey`; only the opcode
   differs. Count `zc_read_fallback`.
3. While falling back, the data-RX harvest keeps accounting (the overshoot guard
   stays live), but reaching `zc_total` no longer completes the WQE: completion is
   owned by the staged path. Late zero-copy frames carry the same source bytes the
   staged reply will.
4. When the staged `SN_READ_REPLY` is fully assembled, the responder has
   guaranteed (below) that its data TX ring drained before sending it, and E2E
   neither loses nor reorders frames, so nothing from the zero-copy attempt can
   still arrive. Only now is the landing zone disarmed and the RX ring reclaimed
   with `sn_data_recv_restart()` — safe because no peer burst is live. Then place,
   complete and send `SN_READ_ACK` exactly as the staged path does today.
5. Further timeouts retransmit the staged `SN_READ` through the existing staged
   retry machinery, bounded by `retry_cnt`.

**Cross-path replay identity.** `sn_same_operation()` compares `opcode`, so a
staged `SN_READ` reusing the sequence of a committed `SN_ZC_READ` currently yields
`SN_FRAGMENT_INVALID` and an `IB_WC_REM_INV_REQ_ERR` on the responder. The
comparison treats `SN_ZC_READ` and `SN_READ` as one operation class when sequence,
`total`, `address` and `rkey` all match. No wire field changes meaning; this is
local identity logic only. Every other opcode still compares exactly.

**Responder, on that staged `SN_READ` replay of a zero-copy response**:

1. A burst that has started queueing always finishes (the existing invariant), so
   if the zero-copy reply is mid-post it keeps posting until `response_sent`.
2. Once fully posted, it waits for `sn_data_tx_drained()` — the same barrier the
   response-retry path uses, bounded by the same retry budget.
3. Then it snapshots the retained source MR into `read_snapshot`, switches
   `read_request.opcode` to `SN_READ`, and serves the staged reply through
   `sn_fragments_send()`. The staged reply therefore regains the snapshot guarantee
   for retries. Count `zc_read_fallback_served`. `remote_mr` is still released on
   `SN_READ_ACK`.
4. If the zero-copy reply never started (offset 0, nothing queued), it switches to
   staged immediately.

The previous rearm logic for a duplicate `SN_ZC_READ` (re-burst only when drained)
is removed from the recovery path: a requester that times out no longer sends a
duplicate `SN_ZC_READ` at all, it sends `SN_READ`.

**Interactions.** While falling back the requester keeps `zc_expect`, so a
crossing inbound SEND/WRITE descriptor is still held (`zc_held`) until the landing
zone is disarmed, with the peer's retransmit as backstop, exactly as today.

**Proof obligations** (task 3 writes these failing first): a READ timeout whose
frames never land must complete via the staged path instead of deadlocking; a
timeout with frames still queued must not double-burst or overshoot; a staged
`SN_READ` must be accepted as the same operation as the `SN_ZC_READ` it replaces;
and the landed bytes must equal the source byte-for-byte. Hardware: `zc_read_fallback`
must be non-zero in at least one passing `read 2000` run of the 20-run streak.

### Fifth hardware round: staged fallback validated in part — streak broken at run 5

Fresh reboot with `zc_read=1` on the `18de548` build, `read 2000` streak
(evidence per run: byte counts on both sides plus counter deltas on both hosts):

| run | result | max (deltas) | max2 (deltas) |
|---|---|---|---|
| 1–3 | PASS, 411–413 MiB/s, 16,777,216,000 B/direction both sides | — | — |
| **4** | **PASS**, 411.80 MiB/s, byte-for-byte | `zc_read_retx` 1, `zc_read_fallback` 1 | `zc_read_fallback_served` 1 |
| **5** | **FAIL**, RETRY_EXC at iter 832 slot 3 on max | `zc_read_retx` 7, `zc_read_fallback` 4, `served` 1 | `zc_read_retx` 2, `zc_read_fallback` 1, `served` 3 |

What it proves:

- **The recovery path fires on hardware and works when it does** (run 4): a
  zero-copy READ timed out, fell back to a staged `SN_READ`, was served from a
  snapshot, and the run completed byte-for-byte.
- **The catastrophic mode is gone.** After run 5 failed, the default SEND smoke
  *passed on the same boot*. In round 4 the same kind of failure stranded the data
  TX ring and broke zero-copy SEND until reboot. Removing the requester's RX
  restart on timeout fixed that.
- **A residual remains:** max initiated 4 fallbacks, max2 served 3, and max then
  exhausted its retries on one. Some staged `SN_READ` was not answered by the
  responder — no corruption, no wedge, one QP failed loudly.

Candidate mechanisms, none yet confirmed: the responder holding `response_fallback`
while waiting for `sn_data_tx_drained()` and burning its own `response_retries`
under the zero-copy deadline; the fallback replay meeting a `read_request` already
released by a subsequent operation; or a benign counter gap where the original
`SN_ZC_READ` never committed, so the fallback was served as a fresh staged READ
that `zc_read_fallback_served` does not count. Distinguishing them needs counters on
each exit of the responder's staged-`SN_READ` replay branch. `zc_read` stays **off**.

### Rounds six and seven: the residual is a data-ring drain stall, contained to one QP

Every exit of the responder's fallback path is now counted (`zc_fb_wait_midpost`,
`zc_fb_wait_drain`, `zc_fb_reserve`, `zc_read_req_drop`, `zc_resp_retry_exc`,
`zc_resp_start_exc`). Two failures captured with them, on two different builds:

| round / build | requester | responder | where it parked |
|---|---|---|---|
| 6 / `18de548`+counters, run 6 | fallback 2, retx 5 | served 1, `wait_midpost` 109, `wait_drain` 38 | mid-post |
| 7 / `7977ae2`, run 2 | fallback 2, retx 5 | served 1, `wait_midpost` 1, `wait_drain` **162** | drain |

In both: zero drops, zero invalid replays, zero re-serves, zero response
exhaustions. The unanswered staged `SN_READ` was received and recognised every
time; the responder then waited on its own zero-copy burst. `7977ae2` stops
posting the moment a fallback arrives mid-post (ok 30) — harmless and correct,
since the staged reply supersedes the burst — but it only moved the wait from
mid-post to drain. **The frames already queued in the responder's data TX ring
are never transmitted.** The requester's data RX ring stops accepting them.

The shape is the same in both failures and in the round-5 one: the first
fallback of a run is served and completes, and a *later* zero-copy READ in the
same run stalls with its frames stuck. The staged completion path is the only
place that stops and restarts the requester's data RX ring, so the leading
suspect is that restart desynchronising E2E credit state with the peer's TX —
not every time (round 6 run 3 served three fallbacks in one run and passed), but
often enough. RX slot accounting was checked and is not it: the cancellation
callbacks set `done`, and the restart's drain loop reclaims them.

**Contained.** On the round-7 boot, after the READ failure, the default SEND
smoke passed and `write 200` passed at 456.62 MiB/s byte-for-byte. Round 4's
boot-wide data-plane wedge is gone; the residual fails one QP, loudly.

**Not fixable at the protocol layer with what is observable today.** The stall is
below the engine — ring and E2E state — and the offline harness has no model of
credits. The next step needs ring-level visibility at the moment of the stall:
export `data_tx_head/tail`, `data_rx_head/tail`, `zdata_posted` and the QP's
`zc_received/zc_total` in `native_stats`, capture them from both hosts while a
READ is stuck, and see whether the requester has RX buffers posted. If it does
not, the fix is in how the landing zone is reclaimed; if it does, the stall is in
the NHI's E2E credit state and needs a different reclaim than `tb_ring_stop` /
`tb_ring_start`.

`zc_read` stays **off by default**. Per this goal's contract it is not flipped:
the 20-run streak has not been achieved (best: 5 consecutive passes, two of them
with the recovery path firing and completing byte-for-byte).

### Round eight: ring state instrumented — and no natural timeout in 15 runs

The ring and QP state the previous round asked for is now visible, both live and
frozen at the moment a stall is detected:

- `native_stats` appends, after every existing counter (the smoke tool's
  fixed-order read of the first six is unaffected), `zdata`, `data_tx_head`,
  `data_tx_tail`, `data_rx_head`, `data_rx_tail` and `zdata_posted`, plus, while
  a QP exists, `qp_zc_received`, `qp_zc_total`, `qp_zc_expect`,
  `qp_zc_read_staged` and `qp_zc_read_armed`. The old combined `data_tx a/b`,
  `data_rx a/b` and `qp_zc_received a/b` lines are now separate named fields,
  and `zdata` prints at bring-up, not only while a QP is bound.
- A new `stall_snap` attribute holds two frozen snapshots. `drain_*` is taken
  when the responder waits for its data TX ring to drain under a READ fallback
  (the latest wait, at most one per millisecond). `err_*` is taken at a QP's
  first error other than a flush, before the flush clears the state. Each holds
  the driver's ring indices, the QP's zero-copy and response state, and the
  NHI's own view of both data rings from `tb_ring_get_stats()`:
  `hw_posted`/`hw_completed`, `queued`, `in_flight`. That last part answers the
  open question directly: whether the hardware still owns posted RX descriptors
  when frames stop arriving.

**Hardware: fresh reboot with `zc_read=1` on the instrumented build, 15
consecutive `read 2000` runs, all PASS byte-for-byte** (16,777,216,000 B per
direction, both sides, 410–415 MiB/s). Every READ counter delta is zero on both
hosts in every run: no `zc_read_retx`, no fallback, no drain wait, and
`drain_count = err_count = 0`. That is 30,000 zero-copy READs without one
timeout. Rounds 5–7 each saw their first timeout within the first 2–6 runs of
the boot.

What it shows: zero-copy READ is solid when nothing times out. The residual
lives entirely in the recovery path, and that path's trigger, a natural READ
timeout, is rare and varies from boot to boot. No stall was captured, so the
branch question is still open. Capturing one reliably needs the timeout to be
*induced*: make the requester time out a zero-copy READ while the responder's
burst is still live. That is the precondition of every failure captured so far.

### Round nine: an induced stall, captured on both hosts

**Inducing it.** A smoke-tool `--qp-timeout` option was the first plan, but the
driver accepts only `timeout 14` at RTS (`EINVAL` otherwise), so the timeout is
forced inside the driver instead. The new `zc_read_fault=N` module parameter
(0644, default 0, diagnostic) works like this: on every Nth zero-copy READ this
host requests, the retransmit window expires as soon as the reply is within 32
frames of landing. The requester then falls back to a staged `SN_READ` while the
tail of the responder's burst is still live, which is the precondition of every
recovery failure seen so far. `zc_read_ops` and `zc_read_fault_injected` count
it, and ok 31 covers it offline (differentially verified: with the selection
disabled, ok 31 fails and every other test passes).

**Result:** with `zc_read_fault=100` on both hosts, the first two `read 2000`
runs both failed with RETRY_EXC (run 1 at iter 51, run 2 likewise early). Both
show the same signature. In both, the injected READ fell back, was served staged
and completed byte-for-byte. The *next* zero-copy READ never received one frame.
Frozen state, verbatim (max = responder, `drain_*` taken during the stall;
max2 = requester, `err_*` taken at its retry exhaustion, before the flush):

```
--- run 1
max: drain_count 106
max: drain_status 0
max: drain_data_tx_head 102455
max: drain_data_tx_tail 102392
max: drain_data_rx_head 104448
max: drain_data_rx_tail 104448
max: drain_zdata_posted 2097152
max: drain_zc_received 2097152
max: drain_zc_total 2097152
max: drain_zc_expect 0
max: drain_zc_read_staged 0
max: drain_zc_read_armed 0
max: drain_response 1/1/1/258048
max: drain_hw_tx ret=0 head=55 tail=56 hw_posted=55 hw_completed=56 queued=0 in_flight=63 posted=102455 completed=102392 running=1 irq_en=1 hw_valid=1 tail_flags=0xc
max: drain_hw_rx ret=0 head=0 tail=0 hw_posted=0 hw_completed=0 queued=0 in_flight=0 posted=104448 completed=104448 running=1 irq_en=1 hw_valid=1 tail_flags=0x0
max2: err_count 1
max2: err_status 12
max2: err_data_tx_head 104448
max2: err_data_tx_tail 104440
max2: err_data_rx_head 102463
max2: err_data_rx_tail 102400
max2: err_zdata_posted 258048
max2: err_zc_received 0
max2: err_zc_total 2097152
max2: err_zc_expect 1
max2: err_zc_read_staged 1
max2: err_zc_read_armed 1
max2: err_response 0/1/0/2097152
max2: err_hw_tx ret=0 head=0 tail=0 hw_posted=0 hw_completed=0 queued=0 in_flight=0 posted=104448 completed=104448 running=1 irq_en=1 hw_valid=1 tail_flags=0x0
max2: err_hw_rx ret=0 head=63 tail=0 hw_posted=63 hw_completed=0 queued=0 in_flight=63 posted=102463 completed=102392 running=1 irq_en=1 hw_valid=1 tail_flags=0xc
--- run 2
max: drain_count 211
max: drain_status 0
max: drain_data_tx_head 567406
max: drain_data_tx_tail 567343
max: drain_data_rx_head 569856
max: drain_data_rx_tail 569856
max: drain_zdata_posted 2097152
max: drain_zc_received 2097152
max: drain_zc_total 2097152
max: drain_zc_expect 0
max: drain_zc_read_staged 0
max: drain_zc_read_armed 0
max: drain_response 1/1/1/258048
max: drain_hw_tx ret=0 head=55 tail=56 hw_posted=55 hw_completed=56 queued=0 in_flight=63 posted=567406 completed=567280 running=1 irq_en=1 hw_valid=1 tail_flags=0xc
max: drain_hw_rx ret=0 head=0 tail=0 hw_posted=0 hw_completed=0 queued=0 in_flight=0 posted=569856 completed=569856 running=1 irq_en=1 hw_valid=1 tail_flags=0x0
max2: err_count 2
max2: err_status 12
max2: err_data_tx_head 569856
max2: err_data_tx_tail 569848
max2: err_data_rx_head 567422
max2: err_data_rx_tail 567359
max2: err_zdata_posted 258048
max2: err_zc_received 0
max2: err_zc_total 2097152
max2: err_zc_expect 1
max2: err_zc_read_staged 1
max2: err_zc_read_armed 1
max2: err_response 0/1/0/2097152
max2: err_hw_tx ret=0 head=0 tail=0 hw_posted=0 hw_completed=0 queued=0 in_flight=0 posted=569856 completed=569856 running=1 irq_en=1 hw_valid=1 tail_flags=0x0
max2: err_hw_rx ret=0 head=63 tail=0 hw_posted=63 hw_completed=0 queued=0 in_flight=63 posted=567422 completed=567280 running=1 irq_en=1 hw_valid=1 tail_flags=0xc
```

Reading it (run 2; run 1 is identical in shape):

- **The requester still has data RX buffers posted. That answers the open
  question: yes.** max2's NHI holds 63 posted RX descriptors (`hw_posted=63
  in_flight=63`) and has completed none (`hw_completed=0`, tail flags `0xc` =
  POSTED|INTERRUPT, no COMPLETED). `zdata_posted` is 258048 = 63 frames.
- **The responder's frames are posted to the hardware and never sent.** max's
  NHI TX ring is full with 63 descriptors (`head=55 tail=56`, `in_flight=63`).
  The hardware consumer index has not moved past the software tail
  (`hw_completed=56`), and that tail descriptor is POSTED but not COMPLETED.
- **Nothing was lost.** max TX `completed` equals max2 RX `completed` exactly
  (102392 and 567280), so every frame the responder's NHI ever transmitted was
  received. Driver and core ring indices agree. The other direction (max2 TX to
  max RX) is fully drained.
- **The requester's RX ring was restarted immediately before.** Its core indices
  read `head=63 tail=0`: since the last `tb_ring_start`, exactly this READ's 63
  buffers were posted and nothing was received. The only restart in this path is
  `sn_data_recv_restart()` in the staged completion of the injected READ. In
  run 1 it canceled 8 posted buffers the truncated burst never filled
  (`data_rx_tail` 102400 minus `completed` 102392).
- **Restarting both ends recovers.** On the same boot, after each failure the
  QP teardown restarted both data rings on both hosts. The SEND smoke then passed
  and `write 200` passed at 401 MiB/s, byte-for-byte.

So a transmitter with frames posted, facing a receiver with buffers posted, sends
nothing. That is E2E credit starvation: the responder's TX ring holds no credits
for the requester's re-posted buffers. It begins exactly at a one-sided
`tb_ring_stop`/`tb_ring_start` of the requester's data RX ring while the peer's
data TX ring stays up, and it clears when both ends restart together. This also
explains rounds 5–7: in each, the first fallback of a run was served, and a
*later* zero-copy READ stalled.

### Decision: fixable in this driver (Branch A) — never restart one data RX ring alone

The round-nine capture rules out the NHI losing frames or holding stale ring
state of its own. TX completed equals RX completed, and driver and core indices
agree. Starvation begins at a single driver action, `sn_data_recv_restart()`
when a fallen-back READ completes. That restart existed only to reclaim
landing-zone buffers the truncated zero-copy reply would never fill, and the
driver created those buffers itself. In 7977ae2 the responder stopped posting
the moment a fallback arrived, so the zone could not fill and had to be
reclaimed. The cause is in this driver, so the thunderbolt core is not touched.

The fix: the zone always fills, so it never needs reclaiming.

- **Responder:** a fallback no longer truncates the zero-copy reply. The reply
  is posted in full (started if it never was, finished if it was mid-post), the
  data TX ring drains, and only then is the staged reply served. 7977ae2's
  truncation is reverted. Round six's mid-post stall was this same starvation,
  caused by an earlier fallback in the run, not by finishing the post.
- **Requester:** the staged reply completes the READ only once the abandoned
  burst has fully landed too (`zc_read_reply_ready` parks an assembled reply
  until the last byte lands). Frames that land after the fallback still count
  as progress against the retransmit deadline. The zone is then disarmed with
  every posted buffer consumed, and the data RX ring is never restarted on this
  path.
- **What this gives up:** a zero-copy reply that never fully lands now fails the
  READ with RETRY_EXC instead of completing through the staged copy. That can
  only happen if the lossless E2E data hop loses frames, and reclaiming the zone
  one-sided would starve the peer anyway. ok 19 and ok 29 now assert that loud
  failure, with no ring restart.

Offline: the harness gains an `e2e_model` in which a one-sided RX restart
starves the peer's TX: posts are accepted, never sent, and the ring never reads
as drained again. ok 32 replays round nine (a faulted READ, then the next one)
and failed first against the old code, at the third READ, with RETRY_EXC and
the responder parked in drain wait, which is the hardware signature. ok 19, 28,
29 and 30 were rewritten to the new contract. Differential check: each engine
test run in isolation passes 32/32 with the fix. With only `protocol.c` and
`strix_nhi.h` reverted to the previous commit, exactly those five fail and the
other 27 pass.

Out of scope and unchanged: a retried zero-copy SEND or WRITE descriptor still
restarts the receiver's data RX ring (`sn_receive_zc`, duplicate descriptor).
The same starvation may apply there, but that path was not exercised in this
work.

### Round ten: 20-run streak on the fix, with the recovery path firing in every run

Fresh reboot of both hosts on the `1ab0a0b` build with `zc_read=1` (test
override). The zero-copy READ timeout was induced throughout with
`zc_read_fault=1000` on both hosts, since 15 natural runs in round eight produced
none. That arms the fault on every 1000th READ, about 8 per side per run. An
armed fault becomes a real timeout only if the engine polls before the next
frame lands, because frames still landing refresh the deadline.
`zc_read_fallback` is therefore the count of timeouts that actually fired, and
`zc_read_fault_injected` the count armed. Runs 21–23 are a stress addendum at
`zc_read_fault=100`, the setting that failed two runs out of two in round nine.
Every run is `read 2000`, bidirectional, 8,000 zero-copy READs per side.
Per-run counter deltas:

| run | result (both sides, 16,777,216,000 B/direction) | max: fallback / served / retx / wait_drain / wait_midpost | max2: fallback / served / retx / wait_drain / wait_midpost |
|---|---|---|---|
| 1 | PASS, 416.99 MiB/s | 1 / 1 / 1 / 4 / 3 | 1 / 1 / 1 / 2 / 3 |
| 2 | PASS, 417.77 MiB/s | 1 / 4 / 1 / 12 / 24 | 4 / 1 / 4 / 5 / 5 |
| 3 | PASS, 416.68 MiB/s | 2 / 1 / 3 / 3 / 3 | 1 / 2 / 1 / 50 / 7 |
| 4 | PASS, 416.00 MiB/s | 3 / 3 / 3 / 10 / 15 | 3 / 3 / 3 / 34 / 10 |
| 5 | PASS, 414.30 MiB/s | 2 / 2 / 2 / 58 / 5 | 2 / 2 / 3 / 27 / 5 |
| 6 | PASS, 417.51 MiB/s | 3 / 0 / 3 / 0 / 0 | 0 / 3 / 0 / 11 / 16 |
| 7 | PASS, 416.48 MiB/s | 5 / 1 / 5 / 5 / 4 | 1 / 5 / 1 / 18 / 32 |
| 8 | PASS, 414.14 MiB/s | 6 / 2 / 6 / 58 / 0 | 2 / 6 / 3 / 23 / 37 |
| 9 | PASS, 417.21 MiB/s | 2 / 0 / 2 / 0 / 0 | 0 / 2 / 0 / 9 / 11 |
| 10 | PASS, 416.80 MiB/s | 1 / 2 / 1 / 6 / 13 | 2 / 1 / 2 / 22 / 0 |
| 11 | PASS, 416.15 MiB/s | 5 / 1 / 5 / 3 / 7 | 1 / 5 / 1 / 16 / 37 |
| 12 | PASS, 417.03 MiB/s | 1 / 2 / 1 / 28 / 3 | 2 / 1 / 2 / 4 / 5 |
| 13 | PASS, 408.23 MiB/s | 6 / 3 / 8 / 61 / 6 | 3 / 6 / 4 / 128 / 11 |
| 14 | PASS, 417.81 MiB/s | 2 / 1 / 2 / 3 / 11 | 1 / 2 / 1 / 6 / 10 |
| 15 | PASS, 416.04 MiB/s | 4 / 2 / 4 / 7 / 12 | 2 / 4 / 2 / 29 / 23 |
| 16 | PASS, 416.80 MiB/s | 3 / 0 / 3 / 0 / 0 | 0 / 3 / 0 / 11 / 21 |
| 17 | PASS, 416.51 MiB/s | 4 / 1 / 4 / 3 / 6 | 1 / 4 / 1 / 31 / 17 |
| 18 | PASS, 415.02 MiB/s | 2 / 4 / 3 / 16 / 22 | 4 / 2 / 4 / 57 / 6 |
| 19 | PASS, 417.09 MiB/s | 1 / 4 / 1 / 16 / 21 | 4 / 1 / 4 / 4 / 6 |
| 20 | PASS, 416.18 MiB/s | 2 / 2 / 2 / 26 / 6 | 2 / 2 / 2 / 6 / 13 |
| | *stress addendum, `zc_read_fault=100`* | | |
| 21 | PASS, 411.15 MiB/s | 15 / 29 / 15 / 101 / 163 | 29 / 15 / 29 / 54 / 100 |
| 22 | PASS, 410.72 MiB/s | 22 / 22 / 22 / 78 / 145 | 22 / 22 / 22 / 79 / 111 |
| 23 | PASS, 408.02 MiB/s | 17 / 24 / 17 / 172 / 131 | 24 / 17 / 26 / 71 / 104 |

- **20 of 20 consecutive runs pass byte-for-byte**, at 408–418 MiB/s. Each
  run moved 16,777,216,000 B per direction, verified on both sides. The stress
  addendum adds 3 of 3 at 408–411 MiB/s.
- **The recovery path fired in every one of the 23 runs.** Runs 1–20 totals:
  max initiated 56 fallbacks and max2 served exactly 56; max2 initiated 36 and
  max served exactly 36. Stress runs 21–23: 54 and 75 fallbacks, every one
  served. Before each staged reply, the responder finished posting and drained
  its zero-copy reply first. Runs 1–20 spent 1,248 progress passes in those two
  waits on the two hosts together (`zc_fb_wait_midpost` plus `zc_fb_wait_drain`;
  both count passes, not replies).
- **No QP error on either host in any run** (`stall_snap` `err_count` stayed 0
  all boot). No data RX ring is restarted on this path any more, so there is no
  starvation.
- **The default paths are unaffected on the same boot, with the fault back at
  0:** the SEND smoke passed, `write 200` passed at 433.37 MiB/s and `read 200`
  at 416.67 MiB/s, all byte-for-byte.

This meets the bar set for enabling zero-copy READ by default.

## Outcome (2026-10-12): zero-copy READ is on by default

`zc_read` now defaults to **on**. Every eligible READ (above the zero-copy
threshold, frame-aligned at both ends, and with a peer that advertises ZDATA)
takes the data ring at about 410 MiB/s, against 62.6 MiB/s staged. `zc_read=0`
is the kill-switch that returns every READ to the staged path. This is the same
bar zero-copy WRITE cleared: 20 consecutive `read 2000` runs byte-for-byte on a
fresh boot, with the timeout recovery forced and firing in every run (round ten).

How it behaves now:

- **No timeout (the normal case):** the responder bursts straight from the live
  source MR into the landing zone the requester armed, and the READ completes
  when the last byte lands. There is no staging copy on either side.
- **Timeout:** the requester keeps its landing zone armed and asks again with a
  staged `SN_READ` for the same operation. The responder finishes posting its
  zero-copy reply, waits for its data TX ring to drain, then serves the staged
  reply from a snapshot. The requester completes once *both* the staged reply
  and the abandoned burst have fully landed. The staged bytes are what the
  application sees, and the READ completes exactly once.
- **Never:** a data RX ring restarted one-sided. That was the root cause of the
  residual: it starves the peer's data TX of E2E credits (round nine). A
  zero-copy reply that never fully lands, which the lossless E2E data hop cannot
  produce, fails the READ with RETRY_EXC instead of being reclaimed.
- **Consistency:** like a real RNIC, a zero-copy READ gives per-operation
  consistency, not a snapshot held across retransmits. If a READ times out, the
  result is the snapshot taken when the fallback was served. Small or unaligned
  READs stay staged and keep the staged path's snapshot guarantee.

**Verified after the flip:** the default-on build was installed, the test
override removed, and both hosts rebooted. Both report `zc_read=Y` from the
compiled default, with no `zc_read` reference in any modprobe.d directory or on
the kernel command line. On that boot, with `zc_read_fault=0`:

- SEND smoke: 18,878,353 bytes, PASS.
- `write 200`: PASS at 374.80 MiB/s, byte-for-byte.
- `read 2000`: PASS at 411.12 MiB/s, 16,777,216,000 B per direction verified on
  both sides, 8,000 zero-copy READs per side. It also hit one *natural* timeout
  per side, with no injection: one fallback each way, both served, no QP error.

Diagnostics kept for the next time something stalls: the ring and QP fields in
`native_stats`, the frozen `drain_*`/`err_*` snapshots in `stall_snap`, and the
`zc_read_fault=N` injection parameter (0644, default 0).

Zero-copy SEND and WRITE had the same one-sided restart on a duplicate
descriptor. It was reproduced and removed the same day; see round eleven below.

## Round eleven (2026-10-12): the same starvation in zero-copy SEND and WRITE

Zero-copy SEND and WRITE, both on by default, still had the action that round
nine convicted. When a duplicate burst descriptor met a receive in progress,
`sn_receive_zc` zeroed the count and restarted the receiver's data RX ring on
its own. A lost or late `ZC_READY` makes the sender retransmit its descriptor,
which is enough to reach it. A timed-out burst that the sender re-burst after
the drain barrier reached it too.

**Inducing it.** `zc_send_fault=N` (0644, default 0, diagnostic) affects every
Nth zero-copy SEND or WRITE this host sends. On odd selections its first
`ZC_READY` is lost. On even ones it arrives late, applied right after the
descriptor retransmit, so the duplicate meets a burst that is already landing.
New counters: `zc_send_ops`, `zc_send_fault_injected`, `zc_desc_dup` (duplicate
descriptors for a receive in progress) and `zc_ack_probe`.

**Reproduced on the unfixed receiver.** On the same boot, a `write 2000` with no
injection passed at 437.60 MiB/s. With `zc_read=Y` and `zc_send_fault=100` on
both hosts, the next `write 2000` failed with RETRY_EXC at iteration 52 on both
sides, after 2 injections and 3 duplicates per side. `stall_snap` `err_*`
showed round nine's signature in both directions at once. max's NHI held 55
posted TX frames against max2's 55 posted RX buffers, and max2 held 21 against
max's 21. Hardware ring indices agreed on both pairs (`hw_completed` 9 and 9,
43 and 43) and nothing moved.

**Fix.** Nothing re-bursts, and no data RX ring is ever restarted:

- **Sender:** bursts each operation exactly once. When a drained burst times
  out, every frame has reached the peer, because E2E transmits only into posted
  receive buffers. So the sender re-sends the descriptor only as an ACK probe
  and stays SENT, where a `ZC_READY` is ignored.
- **Receiver:** on a duplicate descriptor it answers `ZC_READY` again if
  nothing has landed, since the posted zone is still exactly right for the one
  burst. Once bytes are landing it ignores the duplicate, and the ACK goes out
  when the burst completes.
- **Removed:** `sn_data_recv_restart()` is gone. A burst that truly never
  lands, which E2E cannot produce, now fails with RETRY_EXC instead of
  completing through a restart.

**Offline.** ok 33 (lost READY) and ok 34 (late READY, duplicate mid-burst)
replay this under `e2e_model` for SEND and WRITE, and both failed first. ok 35
covers the injection mechanics. ok 10 and ok 14, the "lost burst" tests, turned
out to be vacuous: `ZC_READY` only leaves on the receiver's next progress pass,
so when `zc_drop` was set the sender was still waiting and nothing was dropped.
They now really lose the burst and assert the loud failure. ok 9 and ok 13
assert no restart. Differential: the engine tests pass 35/35 in isolation; with
only the receiver and sender changes reverted, exactly ok 9, 10, 13, 14, 33 and
34 fail.

**Hardware, fresh reboot on the fix, `zc_send_fault=100` on both hosts:**

- `write 2000`: **20/20 PASS** byte-for-byte, 360–396 MiB/s. 80 injections per
  side per run (1,600 per side in total), each answered by exactly one
  `zc_desc_dup`, with no QP error. Run 18 also hit a natural ACK timeout, and
  the new probe handled it (`zc_ack_probe` 1).
- `send 2000` (the new verified bulk mode, every byte of every iteration
  checked): **20/20 PASS**, 391–398 MiB/s, again 80 injections per side per run
  with no QP error.

The throughput cost (about 391 against 437–461 MiB/s) is the injected 67 ms
timeouts themselves, 80 per run.

**Regression on the same boot.** `read 2000` with `zc_read_fault=1000` passed
3/3 at 416–418 MiB/s, every fallback served. With all faults at 0: the SEND
smoke passed, `send 2000` at 460.87 MiB/s, `write 2000` at 459.06 MiB/s and
`read 2000` at 418.03 MiB/s, all byte-for-byte.

## Round twelve (2026-10-12): what the natural timeouts are

Every mode shows occasional natural ACK or retransmit timeouts. On the
post-flip boot, `read 2000` had one natural fallback per side in 8,000 READs.
Round eight had none in 120,000. Each timeout costs at least one 67 ms window,
and they vary by boot. To see where the time goes, `stall_snap` gained a
third frozen snapshot, `tmo_*`, taken at every zero-copy READ retransmit, ACK
probe and descriptor retransmit. Every snapshot now also records
`since_land_us` (age of the newest harvested data frame) and
`max_pass_gap_us`, the worst gap between poller passes while work was
outstanding. The latter is also exported live in `native_stats`. The hardware
lines add the core ring's `irqs` and `work` counts.

**Capture.** On a fresh boot with all faults at 0: `read 2000` 10/10 PASS, six
runs with one natural fallback each. `write 2000` 5/5 and `send 2000` 5/5 PASS
with none. The `tmo_*` and `drain_*` snapshots from two runs, on both hosts,
all show the same thing:

- **The requester, at its timeout**, has received the whole burst except
  exactly one 4 KiB frame (`zc_received` = 2093056 of 2097152), the burst's
  last. Its NHI holds one posted RX buffer for it (`in_flight=1`, driver
  `data_rx_head - data_rx_tail = 1`). The core has processed every completion
  the hardware made (`hw_completed=63` equals the core `tail=63`), and 67 ms
  have passed since the previous frame landed.
- **The responder, waiting to drain**, holds that frame in its data TX ring,
  posted and not transmitted (`in_flight=1`, tail descriptor flags `0xc`,
  POSTED|INTERRUPT with no DONE bit). Its hardware consumer index has not
  moved past it.
- **Neither poller is behind.** Nothing is waiting to be harvested on either
  side, and the core ring work is current. The frame isn't lost: every run
  passed byte-for-byte, so it is transmitted within the retry budget, after
  more than one 67 ms window (each fallback came with 2–3 retransmits and the
  responder spent dozens of passes in its drain wait).

So the NHI withholds transmission of a burst's final frame for more than 67 ms
while the peer has a buffer posted for it, then sends it. With E2E on the
ring, the only thing a transmitter waits for is an E2E credit. This looks like
a credit grant for a lone, last-posted receive buffer being held back.
Upstream has two reports of credit-return trouble on this class of hardware:

- The 2026-07 revert of TX-side E2E in thunderbolt-net (netdev
  `1881f2efbf7f`): an ASMedia ASM4242 never returns TX credits.
- The out-of-tree thunderbolt-ibverbs project disables native E2E on AMD NHIs
  by default, because "Strix Halo has reproduced TX completion wedges with
  multiple native E2E rings active".

This driver runs two E2E ring pairs per host, control and data.

What it is not: a driver bug in either poller, or the one-sided restart
starvation of rounds nine and eleven. Here the stall clears by itself and both
sides' rings are consistent.

**Impact.** On a bad boot, roughly one stall of 100–200 ms per 8,000
operations, and the recovery paths handle it: the READ fallback, or the
SEND/WRITE drain deferral followed by an ACK probe. Throughput cost is under 1%.
WRITE and SEND are probably hit as well, but invisibly: their drained-timeout
deferral is not counted.

**Separate finding.** `max_pass_gap_us` reached 29,988 on one host and 14,641
on the other. The poller sometimes doesn't run for up to 30 ms while work is
outstanding, which points to scheduling of the poll thread against the
busy-polling application. It isn't the cause of these timeouts, but it does
add tail latency.

**Not done, and why.** The cheap test of the multiple-E2E-rings hypothesis is
to run the control rings without E2E, leaving one E2E pair per host. That
makes the control ring lossy whenever a receiver's poller stalls (see the 30 ms
gaps above), so staged traffic would then depend on whole-message
retransmission. The boot-to-boot variance (6 of 10 runs here, 0 of 15 in round
eight) also means a conclusive A/B needs several reboot cycles per arm.
Dropping hardware E2E altogether, as thunderbolt-ibverbs does, needs a
software credit scheme on the data ring, because the zero-copy recovery design
rests on E2E being lossless. Both are design decisions, not fixes.

## Round thirteen (2026-10-12): ACK loss at volume

`ack_drop=N` (0644, default 0, diagnostic) drops every Nth ACK or READ_ACK a
host sends, as if lost on the wire, and counts it in `ack_dropped`. Offline
test ok 36 covers it (differentially verified).

Hardware, fresh boot, `ack_drop=100` on both hosts, all other faults 0:

- `write 2000` 3/3 and `send 2000` 3/3 PASS byte-for-byte at 363–378 MiB/s.
  Each run dropped 80–81 ACKs per side, and each was recovered by exactly one
  ACK probe (`zc_ack_probe` equals `ack_dropped`; one run had one extra probe
  from a natural stall), with no QP error.
- `read 2000` 3/3 PASS at 411–413 MiB/s. Each run dropped 80–86 READ_ACKs per
  side, and every one was covered by the next request's implicit
  acknowledgement, the run-final READs included, with no QP error. Two runs
  also had one natural round-twelve stall each, handled by the fallback.

Known limit, unchanged (ok 24): a zero-copy READ whose READ_ACK is lost, and
which is followed by no further request from that requester, eventually fails
the responder's QP. The responder never re-bursts, and the requester only
re-sends a READ_ACK when it sees a duplicate reply. A connection that goes
idle right after a READ whose ACK was lost would hit it.

## Round fourteen (2026-10-12): 90-minute endurance

This ran on the round-thirteen build with every fault parameter at 0, on the
same boot, right after the ACK-loss runs. It was 40 rounds of `write 2000`,
`send 2000` and `read 2000`, each run verified byte-for-byte on both sides
(16,777,216,000 B per direction per run), stopping at the first failure.

**120/120 PASS in 5,445 s.** In total that is 2,013,265,920,000 B (about 1.83
TiB) per direction verified. Both hosts' `placed_send_bytes`,
`placed_write_bytes` and `placed_read_bytes` match the expected totals for the
boot exactly, `bad_frames` stayed 0, and no QP errored (`err_count` 0).

| mode | runs | MiB/s min / median / max | runs with a natural timeout |
|---|---|---|---|
| `write 2000` | 40 | 427.48 / 438.70 / 453.50 | 4 (5 ACK probes) |
| `send 2000` | 40 | 445.76 / 452.78 / 457.25 | 0 |
| `read 2000` | 40 | 406.32 / 412.23 / 415.02 | 18 (25 fallbacks, all 25 served) |

The natural timeouts are round twelve's withheld last frame. This boot was a
prone one for READ. WRITE is now visibly hit too: 5 ACK probes after drained
timeouts, each recovered. `max_pass_gap_us` reached 14,967 and 28,829 over the
boot.

## Round fifteen (2026-10-12): zero-copy SEND into an unaligned receive buffer

The sender alone decides that a SEND goes zero-copy: its own buffer must be
frame aligned and larger than 64 KiB. The receiver, though, failed the
operation with `LOC_LEN_ERR` if its *matched receive buffer* was not frame
aligned, and that took both QPs down. Receive buffers can have any alignment
in verbs, and the case is common: glibc `malloc` returns large buffers 16 bytes
past a page boundary.

**Reproduced** with the new `strix-verbs-smoke --recv-off N`, which posts the
receive buffers N bytes into their slots while the sends stay aligned. A
1 MiB SEND into a receive buffer at +16 failed on its first iteration, with
"remote invalid request" on the sender and both QPs in error. The aligned
control passed.

**Fix.**
- **Receiver:** answers a `ZC_SEND` that matches an unaligned (but large
  enough) receive with `ACK` status `STAGED` (5, a new value). It commits
  nothing and the receive stays posted.
- **Sender:** if still waiting for `ZC_READY`, it copies the payload and resends
  the same operation, under the same serial, on the staged path. A repeated or
  late refusal is ignored.
- **Identity:** `SEND` and `ZC_SEND` now replay as one operation class (as
  `READ` and `ZC_READ` already did), so a late duplicate descriptor after the
  staged SEND committed is re-acknowledged rather than failing the QP.
- A message longer than the receive buffer still fails with `LOC_LEN_ERR`, as
  verbs requires.

**Offline.** ok 37 covers the plain case, a lost refusal (the descriptor is
refused again) and a late duplicate after commit. It failed first. Mutating the
new operation class away fails only its late-duplicate part. Isolated, the
engine suite passes 37/37. The wire test (ok 6) checks that `STAGED` is valid
and `STAGED + 1` is not.

**Hardware.** Fresh boot. A 1 MiB SEND ×100 into a receive at +16 and at +4097,
on CPU memory and on GPU memory: all PASS byte-for-byte. Each run makes 400
refusals per side, each followed by exactly one staged resend, with no QP
error. The default-geometry regressions (send, write and read 500, plus the SEND
smoke) pass. Transfer-only throughput is unchanged (WRITE about 995, SEND about
1,021 MiB/s).

## Round sixteen (2026-10-12): wire version 2, and the READ_ACK probe

Two protocol changes, both needing a wire-version bump to be safe, because the
two builds of a mixed pair must not disagree about what a value means.

**Version 2.** `SN_VERSION` was 1 (SEND/WRITE/READ and their zero-copy forms);
it is now 2, adding the `SN_STAGED` refusal status and the `SN_READ_PROBE`
frame. The version has always been in every frame header and `sn_decode` has
always rejected a mismatch, but it was counted as corruption: a mixed pair
formed a session and then failed in the middle of an operation with a trail of
`bad_frames`, which reads as damage rather than as two incompatible builds.
Now the receive path tells the two apart:

```text
strix_nhi: peer speaks wire version N, this build speaks 2; refusing the session
```

`version_mismatch` counts it in `native_stats` and corruption still counts
`bad_frames`. The port never comes up. ok 39 covers it, including that a
corrupt magic byte is still corruption.

**`SN_READ_PROBE` (opcode 16).** This closes the last known failure: a
zero-copy READ response is never re-burst (a re-burst could overshoot a landing
zone the requester has already handed back), so a `READ_ACK` lost while the
connection is idle left the responder holding its retained source MR until its
retry budget failed the QP — and, with a crossing operation held behind that
response, stranded it too. Now the responder asks, and the requester answers
from its recorded completion.

Two details make it work:

- A zero-copy READ completion must record itself the way the staged path always
  did (`last_read`, `have_last_read`). It did not, so a probe had nothing to
  answer from. Recording it also lets a duplicate staged reply behind a
  zero-copy completion be re-acknowledged rather than re-assembled.
- The answer is cumulative: any READ at or before the last one completed. A
  newer probe is ignored, so an unanswered probe is still bounded by the
  responder's retry budget and cannot release an operation that never happened.

What was `ok 24 - a lost READ_ACK is unrecoverable zero-copy` is now
`ok 24 - a lost READ_ACK is recovered by the probe, and the crossing WRITE is
released`, and ok 38 covers the plain idle case.

Offline: the engine suite passes 39/39 in isolation and `make
check-native-verbs` is 66. Three mutations are each caught by the test that
should catch it: never sending the probe (ok 24, ok 38), not recording
zero-copy completions (ok 38), and counting a version mismatch as corruption
(ok 39). The wire tests cover the new opcode's field rules and the version
check (ok 10, ok 11).

**Hardware (2026-10-12), both hosts on version 2 unless stated.**

- **The probe.** The probe only runs on an idle connection, so the smoke tool
  gained `--linger-ms N`, which keeps the connection up and idle for N ms
  after the last transfer. With `ack_drop=100` on both hosts,
  `SMOKE_FLAGS="--linger-ms 500" verbs-streak.sh 1 1 read 25` (100 READs per
  side) loses the READ_ACK for each side's last READ just before the idle.
  The run passed byte-for-byte. Each host showed `ack_dropped` 1,
  `zc_read_probe` 1 and `err_count` 0. Before the probe, that lost READ_ACK
  failed the responder's QP once its retry budget ran out.
- **A mixed pair.** Version 2 ran on max and the version-1 module on max2,
  both freshly booted. The port stayed DOWN on both. max counted every frame
  it received as `version_mismatch` (1016, with `bad_frames` 0) and logged
  "peer speaks wire version 1, this build speaks 2; refusing the session".
  max2, which cannot know about versions, counted all 1032 as `bad_frames`.
  Both hosts were then returned to version 2.

## Round seventeen (2026-10-12 to 2026-10-14): control-ring E2E A/B, and a reboot that hung

### Control-ring E2E off: no effect on the stalls

Round twelve's suspect for the withheld last frame was running two E2E ring
pairs per host. `ctl_e2e` (bool, 0444, default 1, diagnostic) allocates the
control ring pair without `RING_FLAG_E2E`, which leaves the data pair as each
host's only E2E pair. The data rings always keep E2E.

**Method.** `bench/scripts/verbs-e2e-ab.sh`, two boots per arm in the order A,
B, A, B. Both hosts reboot for every arm, because the parameter is read-only
and the module is never reloaded. Each boot runs six `read 2000`, two
`write 2000`, two `send 2000` and the SEND smoke through the streak runner,
then 2000-iteration 256 B RTT probes (one on the first boots, three on the
second). All faults were 0 and `data_throttle_ns` was 128000. A READ run counts
as stalled if it recorded any natural timeout recovery (`zc_read_fallback`,
`zc_read_retx`, `zc_read_probe`, `zc_fb_wait_drain`, `zc_ack_probe` or
`zc_retries`). Rates are the streak runner's verified wall rates per direction.

| Boot | Control-ring E2E | Runs passed | READ runs stalled | READ MiB/s | WRITE MiB/s | SEND MiB/s | RTT avg (µs) | RTT worst max (µs) |
|---|---|---|---|---|---|---|---|---|
| A1 | on | 11/11 | 2 of 6 | 383–395 | 414–418 | 405–407 | 35.5 | 64 |
| B1 | off | 11/11 | 2 of 6 | 390–398 | 418–419 | 404–413 | 35.3 | 260 |
| A2 | on | 11/11 | 2 of 6 | 401–403 | 433–437 | 414–421 | 35.4–36.0 | 1,483 |
| B2 | off | 11/11 | 1 of 6 | 401–404 | 424–431 | 416–417 | 36.1–38.1 | 1,332 |

With control-ring E2E on, 4 of 12 READ runs stalled; with it off, 3 of 12.
One WRITE or SEND run (in A1) recorded a recovery, none in the other boots.
There were no `bad_frames`, version mismatches or QP errors on either host in
any boot. The RTT tails are noise: the worst one came with E2E on.

**Result.** No measurable difference, so a second E2E pair is not what makes
the NHI withhold the frame. The data ring's own E2E is still untested, and
testing it needs the software credit scheme of TODO option (c). Leave
`ctl_e2e` on.

**Caveat on these four boots.** The runner's readback was broken: the remote
command was single-quoted, so it printed the literal `$(cat …)` and the arm in
effect was never read back. The evidence that each arm applied is indirect but
consistent:

- The sudo journal on max shows the modprobe.d file written before each B boot
  and removed before each A boot.
- The bring-up loads the module with `modprobe`, which applies modprobe.d
  options. `data_throttle_ns=128000` is set the same way, and read back as
  128000 on 2026-10-14.
- No boot logged an unknown-parameter warning.

The committed runner reads `ctl_e2e` back on both hosts and stops on a
mismatch. It also fixes a run counter that ran in a pipeline subshell. That
numbered every run 1 and overwrote the per-run evidence; the summary lines,
which the table is built from, were unaffected.

### A reboot that hung in late shutdown

On 2026-10-12, max booted 22 times. The first 21 reboots out of those boots
were clean and the 22nd hung. It was the simultaneous reboot of both hosts
after boot B2, issued at 19:26:56 to restore the default:

- **max2 came back. max never did.** It stayed hung until it was power-cycled
  by hand on 2026-10-13 at 19:04. Its journal ends normally, at "Journal
  stopped" after systemd-shutdown's SIGTERM.
- **max's kernel was still running.** max answered ping and refused every TCP
  port, which is a kernel network stack with no user space left: the state
  after systemd-shutdown has killed everything.
- **Its Thunderbolt domain still worked.** At 19:33:37, max2's bring-up
  reloaded max2's thunderbolt driver. At 19:33:45 max2 rediscovered max's
  XDomain and read its hostname, which max's kernel has to answer. So 6.8
  minutes into its reboot, max had not torn down the domain. On this kernel
  that teardown is the NHI's PCI shutdown (`nhi_pci_remove`), which removes
  the whole domain and runs `sn_remove()` under the core lock. Either that
  shutdown had not run, or it had not reached the point where the control
  channel stops.
- **The watchdog did not fire.** systemd-shutdown had armed the SP5100 TCO
  watchdog for 10 minutes. It did not reset the machine.

Nothing direct is known about the cause. It lies after journald stopped and
before the domain teardown completed. `strix_nhi` was loaded with its session
up and idle, and that boot ran `ctl_e2e=0`. One earlier reboot from a
`ctl_e2e=0` boot (B1 to A2) was clean.

**Change 1: a shutdown hook.** `strix_nhi` had none. Its poller and both ring
pairs kept running through `device_shutdown()` until the NHI's own shutdown
removed them. `sn_shutdown()` now does what `thunderbolt_net`'s hook does: it
stops the poller, then the rings. Its wait on the core lock is bounded, and it
logs one line saying how the path release ended. `sn_remove()` still runs later
and finds both already stopped. This removes one candidate cause; it is not a
demonstrated fix. A source contract in `test-native-verbs.sh` covers it
(`make check-native-verbs`: 67). Three mutations are each caught: the hook not
registered, the wait unbounded, and the rings stopped before the poller.

**Change 2: a capture.** journald stops before the late shutdown steps, so the
hung reboot left nothing behind. `tools/scripts/arm-shutdown-capture.sh` arms
netconsole and `initcall_debug` for one boot, and
`tools/scripts/netconsole-listen.py` records both hosts on a third machine. The
A/B runner takes `NETCONSOLE="IFACE IP [MAC]"` to arm both hosts before its
reboot. The script was verified on both routes: through the router, with the
gateway's MAC, and on the same LAN, with the listener's own MAC.

**Hardware, 2026-10-14.** The hook build was installed on both hosts as a
first load after the power cycle. The default-path gates passed byte-for-byte:

- `write 200`, `read 500` and the SEND smoke
- `send 2000` ×5: 411.8–418.6 MiB/s, median 417.1
- `ping 500`: 35.7 µs average

Then both hosts were rebooted simultaneously with sessions up and idle and the
capture armed. Both were back in under 2.5 minutes. max's record follows;
max2's is the same:

```text
dracut: Disassembling device-mapper devices
strix_nhi 1-2.0: shutdown
strix_nhi 1-2.0: shutdown: poller and rings stopped, path release 0
thunderbolt 1-2: shutdown
...
thunderbolt 0000:c4:00.6: shutdown        <- the NHI: domain teardown, sn_remove()
thunderbolt 1-0:2.2: retimer disconnected
thunderbolt 1-0:2.1: retimer disconnected
thunderbolt 0000:c4:00.5: shutdown
...
mt7925e 0000:c0:00.0: shutdown            <- last line; the r8169 NIC is next
```

The hook took 0.5 ms and the NHI's teardown about 1 ms. The record runs past
all Thunderbolt devices, so a hang anywhere up to and including the domain
teardown will now be located. After the reboot, bring-up and `write 200`, the
SEND smoke and `read 500` all passed.

**Not done: a reboot soak.** One clean reboot shows that the hook does not
break shutdown. It does not show that the hang is gone, since the rate was 1
in 22. Every hang needs a manual power cycle, because the watchdog does not
fire. A soak is therefore an owner decision (TODO).

## Round eighteen (2026-10-14 to 2026-10-15): BIOS 3.06, and the per-ring ceiling

### Firmware

Until now the pair ran mismatched firmware, so every earlier figure in this
document was measured on it: max had BIOS 3.05 with EC 3.0.5, and max2 had BIOS
3.04 with EC 3.0.4. Both now run **BIOS 3.06 with EC 3.0.6** (Framework release
2026-08-03), installed from LVFS with `fwupdmgr` as a capsule-on-disk update:
max2 on 2026-10-14 and max on 2026-10-15.

**After an EC update, cut power to both hosts.** After max's flash, neither
host's USB-C controller detected the cable. UCSI `GET_CONNECTOR_STATUS`
returned all zeros on both connectors of both hosts, and VBUS read 0 mV. A
reboot of max2 and a cable replug changed nothing, and the replug did not even
produce a USB-C event. Powering both hosts off, unplugging AC for 30 seconds
and powering them on again restored the link: a USB-C partner on port 0, USB4
up, and two bonded lanes of 20 Gb/s each way.

The 3.06 boot no longer logs "RDSEED32 is broken" (3.06 fixes
CVE-2025-62626).

**Checks on 3.06 (one boot).** Everything passed byte-for-byte, with no
`bad_frames` and no QP errors:

- `write 200`: 430 MiB/s
- `read 500`: 400 MiB/s
- the SEND smoke
- `send 2000` ×5: 407–414 MiB/s, median 411.5
- `read 2000` ×6: 393–400 MiB/s
- `write 2000` ×2: 427 MiB/s
- RTT probes: 36–41 µs average

Two figures are worse than on the last boots before the update, but this is
one boot, and boot-to-boot variance is large:

- 4 of the 6 `read 2000` runs had a natural stall, against at most 2 of 6 per
  boot in round seventeen.
- The worst RTT reached 3.3 ms, against at most 1.5 ms before.

`gufo.service`, a GPU model server, has started at every boot on both hosts
since 2026-09-27. It holds about 85 GiB of GTT and uses about 1.4% CPU when
idle. It was therefore present for every measurement in rounds twelve to
eighteen.

### Why throughput stops near 10 Gbit/s: one DMA ring

The link is two bonded lanes of 20 Gb/s, which is 40 Gb/s per direction
(`rx_speed`/`rx_lanes` on the XDomain). The debugfs hop tables put both DMA
paths on lane adapter 0, with no hops on lane 1, which is how a bonded link
looks. The NHI's own PCIe link is 16 GT/s ×16. Yet every path measured on this
pair stops near 10 Gbit/s per direction:

- iperf3 over `thunderbolt-net`: 9.5 Gbit/s
- USB4STREAM: about 1.15 GB/s
- these verbs: 1.0–1.3 GB/s

Earlier work ruled out copies, the credit window, ring size and interrupt
throttling. What the three paths share is one NHI DMA ring per direction.

**The NHI has two usable ring pairs.** With verbs up, loading
`thunderbolt_stream` and opening a stream endpoint failed with
`TBSTREAM_ZC_ENABLE: Cannot allocate memory`. With `nhi.c` dynamic debug on,
the cause showed: `allocating TX ring -1` was followed by `invalid hop: -1`, so
the automatic search found no free ring. strix_nhi holds rings 1 and 2 (hops 1
and 2 on the NHI adapter in the path table), so `hop_count` is 3. Ring 0 is
the control channel, which leaves two ring pairs. `ENOMEM` is how the stream
driver reports a failed `tb_ring_alloc()`. Reading `REG_CAPS` directly was
refused, because the BAR is claimed by the driver.

**Measured, 2026-10-15.** Both hosts were booted with verbs not loaded, with
two stream endpoints (HopIDs 8 and 9), using `pingpong ztx`/`zrx` at 8,000 ×
1 MiB (8.39 GB) per stream. Receivers were opened before any sender started.
Every run delivered the exact byte count on both sides:

| Arrangement | Per stream (MB/s) | Total |
|---|---|---|
| One ring, one way (3 runs) | 1,333.5; 1,437.1; 1,432.3 | 1.33–1.44 GB/s (10.7–11.5 Gbit/s) |
| Two rings, same direction (2 runs) | 1,190.6 + 1,190.6; 1,211.5 + 1,211.4 | **2.38–2.42 GB/s (19.0–19.4 Gbit/s)** |
| One ring each way at once (2 runs) | 1,260.9 / 1,248.7; 1,322.7 / 1,322.5 | 1.25–1.32 GB/s each way |

So the ceiling is **per ring, not per link**. A second ring adds about 70%.
The two rings contend somewhat: each lost about 15% when sharing, and the
contention point is not identified. The two directions barely interfere. The
verbs figure of 1.0–1.3 GB/s per direction, measured with both directions
busy, is close to what one ring does under the same conditions.

The single-ring figure (1.33–1.44 GB/s) is above the 1.08–1.15 GB/s recorded
for this path on 2026-09-18 and 2026-10-06, both on the older firmware. The
cause is not isolated; 3.06 is one difference.

**Not measured:** two rings in each direction at once. `pingpong` cannot drive
one zero-copy stream in both directions, and there is no third ring pair. A
third concurrent endpoint was deliberately not opened: if it had unexpectedly
succeeded, closing it would have sent a CLOSE toward a peer endpoint that was
not open, which breaks the first wedge rule in
`tools/systemd/tbstream-lifecycle.md`.

**What it means for verbs.** Bulk zero-copy traffic uses one data ring. The
only other ring pair is the control pair. Carrying bulk data on both could
approach 2.4 GB/s per direction, about 1.7–1.8× today, but it is a design
change (TODO):

- small control frames would queue behind data bursts
- the zero-copy landing order and the recovery design assume a single data ring
- both data-carrying rings would need E2E

## Round nineteen (2026-10-16): latency for tensor parallelism

TP sends a few KiB per exchange, about 96 times per decode step. For
Qwen3.8 Flash Next (hidden size 2,560) that is 10 KiB per exchange at fp32, or
40 KiB when verifying three MTP drafts. Context length does not change the
size. Between exchanges the GPU computes for roughly 100-300 µs per layer. So
the figures that matter are per-exchange latency, its tail, and above all the
latency of an exchange that follows an idle gap.

### Tooling

`strix-verbs-smoke` gained:

- `--len N` for `ping` (default 256 B)
- an `exchange` mode: both sides send N bytes at once and each waits for the
  peer's, which is the TP all-reduce swap. Messages carry a sequence tag, so
  any loss or reordering fails the run.
- `--gap-us N`: idle between iterations. The sleep asks for 1 ns of timer
  slack; see section 6.
- `--gap-spin`: busy-wait the gap instead of sleeping
- `exchange --tp sync|persist` with `--gpu-kernels`: each iteration is a whole
  TP step from GPU memory. A kernel produces 10 KiB (or `--len`), the CPU sends
  it, and a kernel consumes and checks every word of the peer's. `sync`
  launches and waits for a kernel at each hand-off. `persist` keeps one kernel
  resident, driven through control words in coherent host memory. `--gap-gpu`
  fills `sync`'s gap with GPU work, so the launches do not meet an idle GPU.
- `--gpu-host` and `--gpu-fine`: buffer types for the GPU kernels (see GPU
  memory below)
- `--gpu` for `ping` and `exchange`

Every sample is kept in nanoseconds, and the report gives min, avg, p50, p90,
p99, p99.9 and max. With 1,000 samples or more, the first 100 are excluded as
warm-up.

Other tooling added:

- `bench/scripts/verbs-latency.sh` sweeps sizes × gaps.
- `run-verbs-smoke.sh` takes `SMOKE_PREFIX` (e.g. `taskset -c 6`).
- `tools/verbs/strix-gpu-sync-bench.hip` times the GPU-side hand-offs on one
  host.

All figures are from 2026-10-16/17, BIOS 3.06 on both hosts, 10,000-20,000
iterations unless stated.

### 1. The frame CRC cost ~25 µs per 4 KiB frame

At TP sizes the copy-path exchange looked stop-and-wait: 92 µs at 4 KiB, 167 at
10 KiB, 678 at 40 KiB. An ftrace of `sn_ring_send` and the ring callbacks showed
the sender queueing one frame every ~27 µs. Each `sn_ring_send()` call took that
long to return because `sn_crc` was a bit-serial CRC-32C, with eight dependent
shift/xor steps per byte. It ran in `sn_encode()` on every send and in
`sn_decode()` on every receive.

The CRC is now the kernel's arch-accelerated `crc32c()`, computing the same
value. The wire format is unchanged, so there is no version bump. The
bit-serial loop stays as `sn_crc_reference`: the offline tests use it, pinned
to the standard CRC-32C check value. `sn_init()` compares the two at every
length class the wire uses, with the CRC field both clear and set, and refuses
to load if they differ.

| p50 (µs) | Before | After |
|---|---|---|
| exchange 256 B | 26.6 | 19.6 |
| exchange 10 KiB | 167.2 | 26.1 |
| exchange 40 KiB | 677.5 | 51.1 |
| ping round trip 256 B | 35.1 | 19.2 |

### 2. Control RX ring polling (`ctl_rx_poll`, default on)

A received control frame used to reach the poller through the NHI interrupt,
then the core's `ring_work` workqueue, then `sn_ring_callback()`. With
`ctl_rx_poll=1` (0444) the control RX ring is allocated in the core's polling
mode:

- The core masks the ring interrupt and calls `sn_rx_start_poll()` instead.
- The spinning poller reaps completed descriptors itself with `tb_ring_poll()`,
  marking slots exactly as the callback did.
- Before sleeping, the poller unmasks the interrupt and polls once more, so a
  frame that completed during the unmask still gets reaped.
- Cancellation at ring stop still runs through the callbacks.

The 256 B round trip falls from ~17 to ~12 µs.

**On its own it hurt bulk throughput and READ.** It cost 15-35% of bulk under
the default scheduler, and zero-copy READ fell back 40-87 times per `read 2000`
instead of almost never. Varying one runtime factor at a time under polling
(transfer-only MiB/s):

| Factor | SEND 2000 | READ 2000 | READ fallbacks |
|---|---|---|---|
| defaults | 822 | 632 | 40 |
| 2 ms spin | 827 | 589 | 42 |
| FIFO poller, unpinned | **428** | 560 | 26 |
| pinned poller | 787 | 649 | 39 |
| IRQ steering | 982 | 505 | 87 |
| pinned FIFO poller, steered IRQs, 2 ms spin | 989 | 513 | 85 |
| the same + keepalive | 1,106 | 882 | 1 |
| **defaults + keepalive** | **1,091** | **870** | **1** |

**The keepalive (section 4) is what fixes it.** Zero-copy READ's natural stalls
are round twelve's: the NHI holding a burst's final frame, posted but not
transmitted, past a 67 ms retry window. They appear to be the same cold
transmit path. A periodic DMA on the control ring makes them practically
vanish. Polling takes interrupts away, and so the activity they caused, so
polling and the keepalive belong together. Both are on by default.

Two settings to avoid:

- A FIFO poller without pinning starves the NHI's interrupt work: SEND fell to
  428.
- An earlier run with the `latency-performance` tuned profile also showed
  zero-copy READ at ~320 MiB/s. The profile script does not touch tuned.

### 3. Smaller cuts

Neither of these moved the median measurably. Both are kept because they are
sound and remove work.

- **The CQ has its own spinlock**, and `poll_cq` answers an empty CQ without
  any lock. The app no longer waits for the poller's pass, which holds
  `d->lock`, just to learn that nothing has arrived. `test-native-objects`
  covers the lock discipline.
- **`SN_CREDIT` is sent once per binding**, not on every RQ change. Every
  receiver ignores it, so a ping no longer has a CREDIT frame queued ahead of
  its data.

### 4. The transmit path goes cold within ~50 µs: the keepalive

Back-to-back numbers hid this. After a 200 µs gap, a 256 B round trip took
~40 µs, against ~12 hot. A trace with a 200 µs gap showed the first frame
queued at 2 µs but its TX completion at 24 µs, against ~4 µs hot. Ruled out:

- **The app's CPU idling:** a busy-wait gap costs the same.
- **The poller sleeping:** a 2 ms spin costs the same.
- **USB4 CLx:** `thunderbolt clx=0` tightens the tail but leaves the median.
- **Control-ring E2E:** `ctl_e2e=0` gives 36.5 against 40.0 µs.

What goes cold is hardware below the driver: the NHI's DMA engine, or the
SoC's I/O-clock or data-fabric power management. Neither is visible or
controllable from Linux here. The path cools between 20 and 100 µs:

| ping 256 B p50 / p99 (µs), keepalive interval | gap 200 µs | gap 1 ms |
|---|---|---|
| off | 39.2 / 41.7 | 48.4 / 52.2 |
| 20 µs | 12.8 / 14.4 | 12.9 / 14.7 |
| 50 µs | 16.8 / 24.7 | 12.5 / 26.4 |
| 100 µs | 22.4 / 42.7 | 24.4 / 47.7 |

**`keepalive_us` (0644, default 20)** has the poller send one `SN_CREDIT`,
which every receiver ignores, whenever the control TX ring has been idle that
long. It only does so while the session has carried real traffic within
**`keepalive_window_us` (0644, default 50,000)**:

- Real traffic means any frame other than `SN_CREDIT`, in either direction, or
  work in flight. So two idle hosts cannot keep each other warm, and a stranded
  burst keeps getting keepalives for as long as it waits. ok 40 covers the
  first part, and a mutation that counts `SN_CREDIT` as activity fails it.
- An idle host sends nothing and its poller sleeps on the usual 1 ms tick:
  0 frames over 2 s, measured.
- A 10 ms window was too short. An application's CPU work between bursts, here
  the smoke tool checking 8 MiB, let it lapse, and the next zero-copy burst
  started cold: READ fell back 27-41 times per run. 30 ms was enough (1-3), and
  50 ms leaves margin.

With back-to-back traffic the keepalive never fires, and it costs about 1 µs
or less.

### 5. Scheduling

Under defaults the poller is an unpinned SCHED_OTHER thread, and the scheduler
leaves occasional maxima of 0.1-2.6 ms. `tools/scripts/strix-verbs-latency-profile.sh`
pins the poller at SCHED_FIFO 50 and steers the NHI's interrupts to another
core. With the defaults above it adds only about 1 µs at the median, but it
removes those outliers. The `latency-performance` tuned profile on its own did
nothing measurable.

### 6. Exchange tails after a sleep were skew, not transport

An `exchange` with a sleeping gap showed p99 ~55-60 µs after 200 µs. That was
the two hosts starting their step at different times. `nanosleep` overshoots by
up to the default 50 µs timer slack, and an exchange waits for the later
host's message. No protocol counter moved, and a trace showed late frames,
not lost ones. A busy-wait gap removes it: 10 KiB p99 23.1 instead of 59.4 µs.
`ping` was never affected, since only one side sleeps. The tool now asks for
1 ns of timer slack on sleeping gaps.

### Results

On the defaults (polling, keepalive, CLx on, unpinned SCHED_OTHER poller),
p50 / p99 in µs, with busy-wait gaps:

| | ping 256 B | exchange 256 B | exchange 10 KiB | exchange 40 KiB |
|---|---|---|---|---|
| back-to-back | 11.9 / 13.8 | - | 20.2 / 23.4 | - |
| gap 200 µs | 12.6 / 15.0 | 11.6 / 15.9 | 21.6 / 24.0 | 49.0 / 52.2 |
| gap 1 ms | 12.3 / 14.6 | - | - | - |

Before this round, the same 10 KiB exchange took 167 µs back-to-back, and a
256 B round trip 35 µs. With the profile's scheduling on top, 10 KiB after a
200 µs gap is 20.9 / 23.3.

Bulk on the defaults, transfer-only MiB/s, all byte-for-byte, with no
`bad_frames`, no QP errors and no kernel warnings:

| SEND 2000 ×5 | WRITE 2000 ×3 | READ 2000 ×3 | GPU WRITE / SEND / READ 2000 |
|---|---|---|---|
| 1,093-1,104 | 1,071-1,095 | 859-887 (0-4 fallbacks) | 1,314 / 1,317 / 880 |

These are the highest measured on this pair. The other gates also passed:
`write 200`, `read 500`, the SEND smoke, staged 3,000 B at offset 64 (SEND and
READ), and SEND into receive buffers at +16 and +4097, on CPU and GPU memory,
each with 800 refusals and 800 staged resends.

### GPU memory

**Transport.** GPU-direct MRs (`hipMalloc`, DMA-BUF) keep all of this. At TP
sizes the staged path copies through the buffer's `dma_buf_vmap` mapping, and
that copy is no slower than for CPU memory. Measured under the callback-mode
build, GPU buffers were faster than CPU buffers on every row:

- 10 KiB exchange: 22.0 against 26.5 µs by default, and 15.8 against 17.9 with
  the profile's settings of the time
- GPU zero-copy WRITE/SEND: 1.31-1.34 GB/s

**The GPU's own hand-offs** (`strix-gpu-sync-bench`, one host, 10 KiB with a
system-scope release, p50 / p99 µs; max2 within 0.1):

| Hand-off | p50 | p99 |
|---|---|---|
| launch + `hipStreamSynchronize` | 7.65 | 8.04 |
| launch an empty kernel + sync (the runtime's floor) | 7.15 | 7.53 |
| launch + `hipEventSynchronize` | 7.36 | 9.34 |
| launch, CPU spins on a `hipStreamWriteValue32` flag | 5.93 | 6.27 |
| launch, CPU spins on a flag stored by the kernel | 3.98 | 4.27 |
| kernel pre-queued behind `hipStreamWaitValue32`: CPU flag → done flag | 3.05 | 3.32 |
| **resident kernel polling host memory: go → produce → done** | **1.37** | **1.63** |
| for comparison, `hipMemcpyAsync` 10 KiB D2H / H2D + sync | 7.45 / 7.40 | 7.84 / 7.80 |

`hipDeviceScheduleSpin` made no difference.

**The whole TP step, end to end** (`exchange --tp`, 10,000 steps, every word
checked by the consuming kernel on both hosts, defaults, 200 µs gaps, p50 / p99
µs):

| 10 KiB step | produce | transport | consume | total |
|---|---|---|---|---|
| resident kernel, `--gpu-host` | 1.45 | ~17 | 3.67 | **22.9 / 25.1** |
| launch-and-sync, GPU busy in the gap | 7.6 | ~17 | 10.7 | 35.4 / 93.3 (profile) |

A 40 KiB resident step takes 53.9 / 56.5. At ~96 exchanges per decode step,
a resident kernel costs ~2.2 ms of communication per step, against ~3.4 ms
with launch-and-sync.

**Buffer type matters for a resident kernel.** With `hipMalloc` (DMA-BUF) MRs,
the staged send's CPU copy never saw a still-running kernel's writes: every
received word was zero. That held with the system-scope release and with
fine-grained `hipExtMallocWithFlags` memory alike. Launched kernels are fine
with DMA-BUF MRs, since the end of the kernel writes back. On this APU,
host-coherent memory (`hipHostMalloc`, registered as an ordinary MR) is the
same DRAM and stays coherent both ways while the kernel runs. That is what a
persistent TP kernel should use.

Two gfx1151 pitfalls found on the way:

- **A barrier after a loop that only some threads run deadlocks.** Thread 0
  polled while the rest waited at `__syncthreads()`, and the kernel stopped
  after the first step. Every thread now polls.
- **A cache-bypassing `glc slc dlc` load reads zeros** from a receive slot the
  staged path wrote through the CPU, whereas system-scope atomic loads and
  plain loads see it.

### Open

- **What exactly goes cold in the transmit path.** A cheaper warm-up than a
  20 µs frame may exist.
- **The 40 KiB TP step's consume hand-off (10.8 µs).** That is the GPU reading
  host-coherent memory. The step could read device memory once a resident
  kernel can write DMA-BUF MRs visibly.

## Round twenty (2026-10-19): gufo's TP2 on this stack (wire version 3)

`gufo`'s two-host tensor parallelism (the `neuhaus/gufo` fork at `3eb33a5`,
`src/models/qwen38_flash_next/kernels/rocm/verbs.cpp`) uses a deliberately
small part of verbs:

- one RC QP from PSN 0, with `retry_cnt` and `rnr_retry` of 7
- a 16-entry CQ on a completion channel, and 16-deep queues
- four receives posted with **no scatter entry**
- two 144 MiB MRs of pinned host memory (`mmap` + `hipHostRegister`), each
  three 48 MiB windows
- every exchange one `IBV_WR_RDMA_WRITE_WITH_IMM` of a 64-byte header plus
  the partial, from a window's start into the same window of the peer, with
  the operation number as the immediate

All figures are from 2026-10-19 on the lab pair (BIOS 3.06, default module
settings), unless stated.

### What changed (wire version 3)

- **RDMA WRITE with immediate.** New opcodes `SN_WRITE_IMM` (staged) and
  `SN_ZC_WRITE_IMM` (zero-copy descriptor), and the immediate at header bytes
  100..103. Every other opcode must leave it zero. It places like a WRITE and
  consumes the responder's next receive, completing it as
  `IB_WC_RECV_RDMA_WITH_IMM` with `IB_WC_WITH_IMM`, the immediate and the
  written length. With no receive posted it is RNR, like a SEND: staged at
  the first fragment, zero-copy at the descriptor.
- **Receives with no scatter entry**, in the kernel and in the provider.
- **Queues of 16** (the `SN_CREDIT` bound is part of the wire, hence v3).
- **Messages up to 64 MiB, zero-copy only.** Staged frames stay at 2 MiB, the
  staging buffers' size, and the wire now enforces that per opcode. A READ
  stays at 2 MiB, because its zero-copy form can fall back to staged. Above
  2 MiB, `post_send` requires frame-aligned buffers and `post_recv` a
  frame-aligned receive, so a refused SEND never needs a staged resend it
  could not make. If the data plane is absent, the WR fails `LOC_LEN_ERR`
  instead of overrunning anything.
- **MRs up to 256 MiB, 512 MiB pinned in total** (8 and 32 before).
- **`retry_cnt` and `rnr_retry` up to 7.** An `rnr_retry` of 7 is the IB
  spec's unlimited; the 30-second progress watchdog still bounds it.
- **Sequence 0 on zero-copy descriptors and READ probes.** gufo's SQ PSN is 0,
  so its first zero-copy operation would have been rejected as malformed.

Offline: 76 tests, 8 of them new. Each of eight source mutations is caught by
an assertion: the RNR check, the immediate in the descriptor, sequence 0, the
length guard, unlimited RNR, the immediate completion, and below, the path
latch and READ's own threshold.
The provider passes its pinned rdma-core v62 build check with the new receive
rule.

### The staged copy walked the scatterlist page by page

A small exchange copies through `sn_mr_copy()`, which used `sg_pcopy_*()`.
Those skip to the offset with `sg_miter_skip()`, one page per iteration however
contiguous the memory is. Measured on the v2 build, a 10 KiB exchange at
offsets into its MR:

| Offset | 0 | 1 MiB | 2 MiB | 4 MiB | 6 MiB |
|---|---|---|---|---|---|
| p50 (µs) | 20.96 | 22.27 | 23.31 | 25.45 | 27.55 |

That is ~1.1 µs per MiB, or ~50 and ~105 µs at gufo's second and third
windows. A CPU MR's pinned pages are now mapped into the kernel at
registration (`vmap`), and a staged copy is one `memcpy`: 21.02 against 21.00
µs at offsets 0 and 6 MiB.

### Tooling

- `tools/verbs/strix-verbs-tp2.c` reproduces gufo's verbs setup and exchange
  value for value, and checks every received byte, every immediate and every
  `byte_len`. Options: `--len`, `--gap-us`, `--events` (always sleep on the
  completion channel), `--offset` (unaligned keeps up to 2 MiB staged),
  `--slow-us` (print each slow exchange, and which side's write was late).
  `run-verbs-smoke.sh` runs it with `SMOKE_BIN=strix-verbs-tp2`.
- `strix-verbs-smoke exchange` takes `--off` anywhere in its buffers.
- `zc_burst_stalls` counts zero-copy bursts that made no progress for 10 ms:
  sender ring full, receiver with nothing landing, or sender queued but not
  drained. The `burst` snapshot in `stall_snap` freezes both data rings'
  hardware state the first time each stall is seen.

### Zero-copy in both directions at once: round twelve's stall, often

Both hosts exchanging bursts at the same time, as gufo does, 0.3–0.6% of
zero-copy bursts took 100–200 ms. The ring snapshots:

- The receiver had the whole burst **except its final frame** (131,072 of
  131,136 bytes), with that descriptor posted and not completed
  (`hw_posted=14 hw_completed=13`).
- The sender's data TX ring still held the frame. The ACK window's drain
  deferral extended the deadline silently (it is now counted). Frame counts
  matched across hosts exactly, so nothing was lost.

That is round twelve's withheld final frame, which round nineteen's keepalive
made rare for one-way READ. In this pattern the keepalive does not prevent it.
The control ring has never shown it.

### Staged beats zero-copy up to 1 MiB: `zc_threshold`

With the CRC fix and the `vmap` copy, the staged path runs at the ring's
ceiling (2 MiB each way in 1.7 ms, ~1.24 GB/s), so zero-copy's handshake
(descriptor, READY, burst, ACK) costs more than the copy it saves. gufo's
exchange with 200 µs gaps, the same boot, arms alternating (p50 / average /
max, µs):

| Exchange | Zero-copy above 64 KiB | Staged |
|---|---|---|
| 80 KiB | 162–167 / 1,774–3,256 / 198,264 | **76–84 / 77–84 / 138** |
| 128 KiB | 176–178 / 1,627–1,740 / 196,398 | **127 / 127 / 210** |
| 512 KiB | 572–573 / 1,190–2,006 / 194,478 | **450 / 450 / 491** |
| 2 MiB | **1,645** / 2,555–2,689 / 198,545 | 1,694–1,695 / 1,694–1,695 / 1,772 |

A one-way ping-pong favours zero-copy from 1 MiB (round trip, µs):

| | 128 KiB | 512 KiB | 1 MiB | 2 MiB |
|---|---|---|---|---|
| Zero-copy | 332 | 1,129 | **1,914** | **3,475** |
| Staged | **287** | **1,055** | 2,102 | 4,196 |

Bulk at 2 MiB chunks, transfer-only MiB/s, three runs per arm: staged gives
SEND 1,073–1,074 against 1,104, WRITE 1,063–1,065 against 1,082–1,093, and
READ 647–652 against 870–888.

So `zc_threshold` (0644, default 1 MiB) sends SENDs and WRITEs larger than it
zero-copy, and smaller ones staged. Values above 2 MiB act as 2 MiB. Each
operation latches its path when it starts. READ keeps the 64 KiB threshold:
its staged form snapshots the whole source. With 1 MiB, everything TP decode
sends stays staged, and 2 MiB bulk keeps its throughput. 65536 restores the
old policy.

### gufo's exchange on the defaults

`strix-verbs-tp2`, 200 µs gaps, every byte checked on both hosts:

| Exchange (header + partial) | p50 | p99 | max |
|---|---|---|---|
| 10 KiB (one token, fp32) | 21.2 µs | 23.2 µs | 42 µs |
| 40 KiB | 48.5 µs | 52.9 µs | 64 µs |
| 80 KiB (MTP verify, 8 tokens) | 85.5 µs | 92.0 µs | 95 µs |
| 160 KiB | 155 µs | 165 µs | 180 µs |
| 512 KiB | 450 µs | 470 µs | 474 µs |
| 20 MiB (prefill, 2,048 tokens) | 15.6 ms | | 21.8 ms |
| 48 MiB (the window) | 39.5 ms | | 47.8 ms |

Sleeping on the completion channel for every exchange (`--events`) costs 3–7 µs
at 10 KiB against spinning (22.6 and 26.7 µs on two boots, against 19.7
back-to-back); gufo sleeps only after spinning for 5 ms. gufo's own FDR
InfiniBand figure for the same one-row exchange is 24 µs.

### gufo TP2 end to end

Qwen3.8 Flash-Next Q4 with MTP, greedy, `--context 65536 --sessions 2`, rank 0
on max and rank 1 on max2 over `strix_nhi0`. The fork is built natively
against TheRock HIP 7.13 (`-DCMAKE_EXE_LINKER_FLAGS=-no-pie`: Fedora's GCC
objects are not PIE). Both ranks logged `rdma_ready rdma_device=strix_nhi0`.
Against the same binary on one host:

| | One host | TP2 over strix-rdma |
|---|---|---|
| Decode, 256 tokens | 44.0–44.1 tok/s | **54.5–54.8 tok/s (+24%)** |
| 2 concurrent decodes, aggregate | 59.3–62.7 tok/s | **70.8–75.3 tok/s (+20%)** |
| Prefill, 15.4k-token prompt | 1,718–1,722 tok/s | 996–1,003 tok/s (−42%) |

- The text is identical for 735 characters, then words one clause differently,
  and the prefill answer is identical and correct. That is the near-tie
  divergence gufo documents for TP2 (reduction order). TP2's output was
  identical across runs.
- 47.9 GB were placed each way, with no `bad_frames`, retries, probes or QP
  errors. `zc_burst_stalls` was 7 per host in 2,880 zero-copy bursts. Under
  the 64 KiB threshold it was 20 in 3,648, and decode was 52.3–53.1 tok/s.
- **Prefill is bandwidth-bound.** A 512-token chunk exchanges 5 MiB, ~4 ms
  at ~1.3 GB/s each way, so ~0.38 s per chunk across ~96 exchanges, plus the
  halved compute: ~970 tok/s, as measured.
- **gufo needs one change.** For an Ethernet link layer it requires a RoCE v2
  GID, even when `--tp-gid-index` names one. Our GID is honestly IB-typed: we
  do not speak RoCE v2. Patched for the test, an explicit index accepts any
  type but RoCE v1 (4 lines in `SelectGid`,
  `tools/gufo/0001-tp2-accept-an-explicit-non-RoCE-v2-GID.patch`).

### No latency regression

Consecutive boots, the same tool binary, three runs each (p50 µs):

| | Round-nineteen build | Wire-v3 build |
|---|---|---|
| ping 256 B | 11.71–11.88 | 11.65–11.81 |
| ping 256 B, 200 µs gaps | 12.17–12.93 | 12.15–12.53 |
| exchange 10 KiB, 200 µs gaps | 18.93–21.62 | 18.46–21.01 |

An earlier v3 boot measured ping at 13.3 µs. That was the boot.

All gates passed on the final build, byte-for-byte, with no `bad_frames`, QP
errors or kernel warnings:

- `write 200` (1,089 MiB/s), `read 500` (884), and the SEND smoke, ×2
- staged 3,000 B at offset 64, SEND (213) and READ (111)
- SEND into receive buffers at +16, CPU and GPU, with 800 refusals each
- bulk at 2 MiB, transfer-only MiB/s:

| SEND 2000 ×5 | WRITE 2000 ×3 | READ 2000 ×3 | GPU WRITE / SEND / READ |
|---|---|---|---|
| 1,099.9–1,102.7 | 1,092.7–1,094.8 | 849.6–868.0 (2–5 fallbacks) | 1,307 / 1,320 / 879 |

The SEND smoke's oversized-SEND check now tests v3's two rules: above
`max_msg_sz`, and unaligned above 2 MiB.

### Open

- **The withheld final frame**, now that it is frequent: about 6% of a gufo
  prefill in round twenty's first run. A software credit scheme on the data
  ring (TODO) is the known way around hardware E2E.
- **Prefill bandwidth.** Both NHI ring pairs, or a second cable, would be
  needed to approach one host's prefill.
- **gufo's GID check.** Either gufo accepts an explicit non-RoCE GID, or this
  port stops reporting an Ethernet link layer.

## Round twenty-one (2026-10-19): bulk on both ring pairs

Round eighteen found the ceiling is per NHI DMA ring, about 10 Gbit/s per
direction. The NHI has exactly two usable ring pairs, and verbs had one for
control frames and one for zero-copy bursts. Round twenty made the framed
(control-ring) path run at the ring's ceiling, with the CRC fix and the `vmap`
copy. So a large message can now use both rings at once.

### Design: striping

The control ring can only carry framed data: its receive buffers are driver
slots, not MR pages. So a striped operation is split in two:

- **Split point.** A zero-copy SEND, WRITE or WRITE with immediate gets a
  frame-aligned split point P (`stripe_percent` of it, counted from the end).
  The descriptor carries P in its `offset` field, which zero-copy descriptors
  left unused. Still wire version 3.
- **Two parts in flight at once.** After the receiver's READY, bytes [0, P)
  burst header-less on the data ring as before. Bytes [P, total) go as
  `SN_STRIPE` frames on the control ring, read straight from the MR's kernel
  mapping (CPU memory or a GPU DMA-BUF's CPU mapping) and placed straight into
  the target at their offsets, so no staging buffer limits their size.
- **One completion.** The receiver completes, commits and ACKs only when both
  parts have arrived, whichever finishes last.
- **Strict ordering.** The control ring is lossless and in order, and a sender
  frames each operation once, after READY. A stripe that is not the next
  expected fragment of the active operation fails the QP. A message is never
  completed with a hole in it.
- **Bounded control latency.** `stripe_inflight` (default 16) bounds stripe
  frames queued on the control TX ring, so ACKs and READYs wait behind at most
  ~50 µs of data.
- **Not striped:** READs, which their staged fallback bounds. Messages at or
  below `zc_threshold`, 1 MiB by default, which go staged.

Offline: 81 tests, 5 of them new. Each of six mutations is caught: completion
not waiting for the framed part, no in-order check, the descriptor not carrying
the split, the completion length being the burst part, stripes before READY,
and the duplicate-descriptor rule below.

**A bug the mutations found.** The sender's ACK probe is a descriptor
retransmit after 67 ms. If one reached a receiver whose burst had landed while
its framed part was still arriving, the old duplicate rule treated "not
expecting a burst" as a violation and failed the QP. It is now a counted
duplicate, and the ACK follows the stripes.

### Measurements

The same boot, with `stripe_percent` switched at runtime. gufo's exchange both
ways at once (`strix-verbs-tp2`, 200 µs gaps), GB/s each way at p50:

| Share framed | 0% | 30% | 40% | **50%** | 55% | 60% | 65% |
|---|---|---|---|---|---|---|---|
| 5 MiB | 1.20 | 1.65 | 1.93 | **2.31–2.49** | 2.28 | 2.09 | 1.93 |
| 20 MiB | 1.35 | 1.84 | 2.16 | **2.44–2.49** | 2.27 | 2.06 | 1.92 |
| 48 MiB | 1.27 | 1.74 | 2.01 | **2.33** | | | |

One-way bulk, window 4 × 2 MiB, transfer-only MiB/s, two runs per arm:

| Share framed | 0% | 30% | 40% | **50%** | 55% | 60% | 65% |
|---|---|---|---|---|---|---|---|
| SEND 2000 | 1,094–1,104 | 1,537–1,539 | 1,712 | **1,926–1,942** | 1,927–1,929 | 1,774–1,776 | 1,646–1,650 |
| WRITE 2000 | 1,092 | 1,458–1,481 | 1,659–1,678 | **1,872–1,908** | 1,894–1,895 | 1,616–1,714 | 1,448–1,475 |
| GPU WRITE 2000 | 1,307–1,311 | | | 1,646–1,789 | | | |
| GPU SEND 2000 | 1,306–1,308 | | | 1,904–1,963 | | | |

- **50% balances the two rings**, each near its ~1.2 GB/s ceiling, matching
  round eighteen's two-ring maximum of 2.38–2.42 GB/s one way. The two
  directions barely interfere, so the exchange gets that much each way. It is
  the default.
- **GPU memory stripes too:** the CPU reads a DMA-BUF's mapping fast enough on
  this APU.

**Staged against striped zero-copy below 1 MiB** (gufo's exchange, p50 /
average, µs):

| | 128 KiB | 256 KiB | 512 KiB | 768 KiB |
|---|---|---|---|---|
| Staged | **127 / 127** | 230–233 / **232–234** | 450–451 / **451** | 640 / **647** |
| Striped zero-copy | 165 / 2,924–3,875 | **175** / 2,966 | **305–306** / 322–489 | **439–440** / 1,400–1,872 |

From 256 KiB, striping wins at the median, by up to a third. But the
withheld-frame stall strikes per burst: at 128–256 KiB about 1.5–2% of
exchanges took ~190 ms. So `zc_threshold` stays at 1 MiB, and decode-sized TP
traffic stays stall-free.

### On the defaults

All gates passed on the default build byte-for-byte, with 82,418 striped
operations per host, no `bad_frames`, QP errors or kernel warnings:

- `write 200` (2,141 MiB/s) and `read 500` (852)
- the SEND smoke ×2
- staged 3,000 B at offset 64: SEND 212, READ 105
- SEND into receive buffers at +16, CPU and GPU, with 800 refusals each

| SEND 2000 ×5 | WRITE 2000 ×3 | READ 2000 ×3 (not striped) | GPU WRITE / SEND / READ |
|---|---|---|---|
| 1,857–1,935 | 1,900–1,905 | 880.6–888.1 | 1,822 / 1,878 / 882 |

Small messages are unchanged, since they never stripe: the 10 KiB exchange
takes 19.4 µs back-to-back and 21.1 µs after 200 µs gaps.

gufo's exchange on the defaults (p50, every byte checked):

| | 10 KiB | 80 KiB | 512 KiB | 2 MiB | 5 MiB | 20 MiB | 48 MiB |
|---|---|---|---|---|---|---|---|
| Before (round twenty) | 21.2 µs | 85.5 µs | 450 µs | 1.65 ms | 4.38 ms | 15.5 ms | 39.5 ms |
| Striped | 21.1 µs | 85.3 µs | 450 µs | **0.92 ms** | **2.14 ms** | **8.5 ms** | **21.7 ms** |

### gufo TP2

Same model, settings and binary as round twenty:

| | One host | TP2, one ring pair | **TP2, both ring pairs** |
|---|---|---|---|
| Prefill, 15.4k tokens | 1,718–1,722 tok/s | 996–1,003 | **1,649–1,697** |
| Decode, 256 tokens | 44.0–44.1 | 54.5–54.8 | **54.7–54.8** |
| 2 concurrent decodes | 59.3–62.7 | 70.8–75.3 | 68.0–74.3 |

- **Prefill rose 66%** and is now within 1–4% of one host. Decode is
  unchanged, because it never stripes.
- The output is identical to the unstriped TP2 run.
- All 2,880 prefill bursts striped, with 22.8 GB framed each way.
  `zc_burst_stalls` was 3 per host, against 7, with no retries, probes or
  errors.

### Open

- **The withheld final frame** is what keeps zero-copy, and so striping, off
  256 KiB–1 MiB exchanges, worth up to a third there.
- **Prefill past one host** needs more than two rings: a second cable, or
  fewer bytes per exchange (bf16 partials are gufo's choice).

### Against Donnerkeule (2026-10-19)

Donnerkeule's figures are its own (`neuhaus/donnerkeule` `6a403dc`,
`docs/IMPROVEMENTS.md`, `bench/results/strix-2p-noiommu-2x40g`), and the gufo
fork's (`TP2.md`). They come from **two cables** (both USB4 controllers, four
DMA rings) with `amd_iommu=off`. Ours are from one cable (one controller, two
rings) with the IOMMU on. perftest 25.04 runs with default flags plus `-x 0`
(and `-I 0` except READ), after three fixes made on 2026-10-23: any RTR hop
limit, optional MR access bits ignored, and a QP in RTR responding. Our figures
are typical (perftest's `t_typical`) over three boots.

| | strix-rdma, 1 cable | Donnerkeule, 2 cables |
|---|---|---|
| `ib_write_lat` 64 B | **5.52–7.33 µs** | 7.41 µs (8.5 with its kernel patches) |
| `ib_write_lat` 16 KiB | **20.4–22.5 µs** | 28 µs |
| `ib_send_lat` 64 B | **6.32–6.35 µs** | 8.34 µs |
| `ib_read_lat` 64 B | **10.72–10.82 µs** | 15.37 µs |
| `ib_write_bw` 4 MiB, one way | 2,099–2,230 MB/s (16.8–17.8 Gbit/s) | 44 Gbit/s (1 MiB) |
| `ib_write_bw` 4 MiB, both ways, combined | 36.4–38.4 Gbit/s | 85 Gbit/s (~42.5 per cable) |
| `ib_read_bw` 2 MiB, one way | 900 MB/s | |

gufo TP2, Qwen3.8 Flash-Next Q4, a ~26k-token prompt (theirs 25.8k) and 128
tokens, greedy, the fork at `3eb33a5`:

| | Prefill (tok/s) | Decode, no MTP (tok/s) | Decode with MTP (tok/s) |
|---|---|---|---|
| One host, same binary | 1,734–1,745 | 28.5–28.6 | 41.1–47.8 |
| **TP2 over strix-rdma** | 1,733–1,774 | **37.9–38.0** | **60.3–67.3** |
| TP2 over Donnerkeule (published) | **1,824** | 32.6 | |
| TP2 over FDR InfiniBand (published) | 1,892 | 34.5 | |

- **Decode is latency-bound, and already ahead:** 17% above Donnerkeule's
  published figure and 10% above FDR InfiniBand, on half the cables.
- **Prefill is bandwidth-bound and 3–5% behind,** with half the rings. Per
  cable, we are at ~87% of their bidirectional bandwidth (IOMMU on here, off
  there).
- **Different host pairs, prompt lengths and setups.** Donnerkeule's decode
  figure may also predate its interrupt-throttling fix.

## Round twenty-two (2026-10-24): bounded data-ring batching, not rail grouping

**Scope:** the data TX and RX posting paths use the existing core batch API
(series patch 0016), with at most 16 frames per IRQ-disabled lock/doorbell
section. DMA lookup, synchronization and slot preparation stay outside that
section. Only a committed batch advances the ownership heads and byte cursors;
a later failure retains its committed prefix. Control-ring submission,
framing, MR registration and wire version 3 are unchanged.

This is a prerequisite for servicing more rings efficiently, **not** a
second-cable aggregation feature. Each device/QP still uses one cable. The
proposed rail-group design and adversarial findings are in `RAIL_GROUP.md`;
no four-ring single-QP throughput or gufo improvement is claimed here.

### Verification and experiment controls

- 88 offline checks pass, including six new tests extracting the production
  data-posting functions. New tests pass ASan/UBSan. Nine compiled mutations
  fail assertions; compilation failures were not counted as catches.
- Two code reviewers found no production batching defect. A test completion
  helper was repaired and repeated partial refill, unsigned rollover, larger
  DMA extent and CPU-sync assertions added. These are adapter/accounting
  tests, not real kernel lockdep/KASAN lifetime proof.
- Modules built on both lab hosts against kernel `7.2.8-100.fc43.x86_64`.
  Every change of module used a reboot, not a live verbs reload. Loaded ELF
  build IDs, changed boot IDs, original module parameters and unchanged kernel
  command lines were checked. **IOMMU stayed unchanged.**
- Initial quiet default-path A/B suites pass SEND smoke and `write 200` on
  both cables, CPU READ, GPU SEND/WRITE/READ and all six perftest tools. Forced
  READ fallback, lost/late READY and ACK loss pass on batching, with increased
  injection counters on both hosts, faults cleared, and subsequent SEND smoke
  and WRITE passing.
- **The initial B CPU profile is discarded:** reboot reordered the devices,
  but the profiler followed the old service while traffic used `strix_nhi0`.
  It sampled an idle controller. No CPU-saving claim uses that result.
- The controlled A2/B2 arms below each use a fresh boot and physical service
  `1-2.0` on both hosts, resolving device names per host. The selected poller
  stays SCHED_OTHER/CFS on CPU2; applications use CPU6; no FIFO/IRQ tuning.
  Both services were stopped for measurement. Every timed exchange checks
  payload bytes; no new kernel log entries appeared during either arm.

### Controlled one-cable results

Bulk is the smoke tool's transfer-only **per-direction** rate with simultaneous
traffic both ways (not one-way link bandwidth). Pattern generation and checking
are outside that timed interval. Each arm has five SEND 2000 and five WRITE
2000 runs, using four 2 MiB slots:

| | Baseline A2 | Batching B2 |
|---|---|---|
| SEND, n=5 range (mean), MiB/s/direction | 1,886–1,985 (1,927) | 1,937–1,942 (1,940) |
| WRITE, n=5 range (mean), MiB/s/direction | 1,726–1,986 (1,884) | 1,898–1,907 (1,905) |
| 256 B ping RTT, p50 / p99, no gap | 12.29 / 14.02 µs | 12.40 / 13.87 µs |
| 10 KiB WRITE_IMM exchange, p50 / p99, 200 µs gap | 20.76 / 22.85 µs | 20.13 / 22.40 µs |

The small throughput differences overlap the baseline spread; **no material
bulk-bandwidth improvement is established**. The default-path checks and the
controlled small-operation measurements do not indicate a steady-state latency
regression. Isolated scheduler outliers still occur (1 ms-gap ping maxima
5.17 ms in A2 and 1.24 ms in B2), so the percentile comparison is not a promise
of bounded latency.

`strix-verbs-tp2`, 200 µs compute gaps, both directions simultaneously. The
5 MiB run has 5,000 exchanges (4,900 reported after warmup); 20 MiB has 800:

| | A2 mean / p50 / p99 / max | B2 mean / p50 / p99 / max |
|---|---|---|
| 5 MiB | 2.233 / 2.180 / 2.262 / 165.547 ms | 2.120 / 2.066 / 2.308 / 7.885 ms |
| 20 MiB | 8.722 / 8.467 / 9.177 / 131.350 ms | 8.672 / 8.525 / 9.260 / 12.905 ms |

B2 recorded no burst stalls during its whole arm, versus 11 per host in A2.
**This does not prove the withheld-frame stall fixed:** the initial batching
B run itself recorded a 111 ms maximum at 5 MiB. The earlier E2E limitation
remains; medians alone are not the acceptance gate.

### Active-poller profiling

Separate 20 MiB exchange runs were profiled. Each six-second perf-stat window
placed about 10.4 GB per host and recorded over 2.66 million TX and RX frames
apiece. The selected device, service and thread were recorded, so the idle
controller mistake above cannot explain these samples. One window per host
per arm, at automatic CPU frequency:

| Metric | max A2 → B2 | max2 A2 → B2 |
|---|---|---|
| Cycles per TX+RX frame event | 3,994 → 3,416 | 3,716 → 3,450 |
| Instructions per frame event | 1,378 → 1,562 | 1,466 → 1,556 |
| Poller CPU ms/GiB placed, **including spinning** | 616 → 619 | 616 → 619 |
| `ring_write_descriptors` cycle-sample share | 10.11% → 2.59% | 8.49% → 2.31% |
| `delay_halt_mwaitx` cycle-sample share | 17.58% → 27.46% | 22.50% → 27.15% |

The batches reduce descriptor/doorbell work in the profile. Cycles/frame fell
7–14% in these windows, **but instructions/frame increased**, automatic
frequency was not locked, and the busy-spinning poller still accounts for
roughly a full core. This is not a measured 7–14% reduction in application CPU
use, nor proof that one poller can sustain four rings. Timestamp and completion
bookkeeping remain substantial costs. The single-poller feasibility gate in
`RAIL_GROUP.md` remains open.

Both standalone gufo servers were restored and pass ready/model APIs with zero
restarts; poller scheduling is back to defaults, both verbs links are ACTIVE,
and accel0 is enumerated on both machines. NPU inference was not benchmarked.

Raw logs, text profiles, review reports and local orchestration scripts are
retained outside the repository under
`~/.cache/strix-rdma-lab/rail-batch-a1847691ba7b/` on the Mac; per-host raw perf
data and build/rollback artifacts are in
`~/.cache/strix-rdma/rail-batch-a1847691ba7b/`. No results tree is committed.
